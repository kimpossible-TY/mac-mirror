"""Train a personal next-app predictor using only authenticated, pseudonymous events."""
from collections import Counter, defaultdict, deque
import hashlib
import hmac
import json
import os
from pathlib import Path
import re
import tempfile

from cryptography.hazmat.primitives.ciphers.aead import AESGCM
import torch
from torch import nn

DOMAIN = b"mac-mirror/learning/v1"
MODEL_DOMAIN = b"mac-mirror/model/v1"
TOKEN = re.compile(r"[0-9a-f]{16}")
LENGTH = 8


def load_events(folder, key, max_events=50000):
    folder = Path(folder)
    marker = hmac.digest(key, b"store/Datasets-v1", "sha256")
    if len(key) != 32 or not hmac.compare_digest((folder / "store.id").read_bytes(), marker):
        raise ValueError("학습 키와 백업 폴더가 일치하지 않습니다.")
    aes = AESGCM(key)
    events = deque(maxlen=max_events)
    names = sorted(folder.glob("*.mmlearn"), reverse=True)
    for path in names:
        if path.is_symlink() or not 28 <= path.stat().st_size <= 2_000_000:
            raise ValueError("Invalid chunk")
        sealed = path.read_bytes()
        data = json.loads(aes.decrypt(sealed[:12], sealed[12:], DOMAIN))
        if (data["version"] != 1 or path.name != f"{data['day']:08d}-{data['sequence']:08d}.mmlearn"
                or len(data["events"]) > 256):
            raise ValueError("Unexpected chunk metadata")
        for item in reversed(data["events"]):
            history = tuple(item["history"])
            if not 1 <= len(history) <= LENGTH or not all(TOKEN.fullmatch(t) for t in history):
                raise ValueError("Unexpected context")
            if "next" in item:
                target = item["next"]
                if not TOKEN.fullmatch(target) or target == history[-1]:
                    raise ValueError("Unexpected target")
                events.appendleft((history, target))
            # Per-source scroll calibration is performed online on the Mac.
            if len(events) == max_events:
                break
        if len(events) == max_events:
            break
    return list(events)


class NextApp(nn.Module):
    def __init__(self, size, kind):
        super().__init__()
        self.embed = nn.Embedding(size, 32, padding_idx=0)
        self.readout = nn.Linear(32, size)
        self.kind = kind
        if kind == "gru":
            self.encoder = nn.GRU(32, 32, batch_first=True)
        else:
            self.positions = nn.Parameter(torch.randn(1, LENGTH, 32) * 0.1)
            self.encoder = nn.TransformerEncoder(
                nn.TransformerEncoderLayer(32, 4, 64, dropout=0.05, batch_first=True),
                1, enable_nested_tensor=False)

    def forward(self, x):
        vectors = self.embed(x)
        if self.kind == "gru":
            states, _ = self.encoder(vectors)
        else:
            states = self.encoder(vectors + self.positions, src_key_padding_mask=x.eq(0))
        return self.readout(states[:, -1])


def online_guesses(training, rows):
    """Make each reference prediction before revealing that row's label."""
    votes = defaultdict(lambda: deque(maxlen=32))

    def learn(history, target):
        for n in range(1, min(4, len(history)) + 1):
            votes[history[-n:]].append(target)

    def predict(history):
        for n in range(min(4, len(history)), 0, -1):
            sample = votes.get(history[-n:], ())
            if len(sample) >= 3:
                label, support = Counter(sample).most_common(1)[0]
                return label if support * 4 >= len(sample) * 3 else None
        return None
    for history, target in training:
        learn(history, target)
    guesses = []
    for history, target in rows:
        guesses.append(predict(history))
        learn(history, target)
    return guesses


def evaluate(rows, rules, fallback):
    if len(rows) != len(fallback):
        raise ValueError("Mismatched online feedback")
    score = 0
    recent = deque(maxlen=32)
    rejected = False
    uses = 0
    for (history, target), online in zip(rows, fallback):
        guess = next((rules[history[-n:]]["next"] for n in range(len(history), 0, -1)
                      if history[-n:] in rules), None) if not rejected else None
        score += (guess or online) == target
        if guess is not None:
            uses += 1
            recent.append(guess == target)
            rejected = len(recent) >= 12 and sum(recent) * 4 < len(recent) * 3
    return score, uses, rejected


def fit(training, tuning, fallback, kind, device, epochs):
    vocab = [None] + sorted({token for h, y in training for token in (*h, y)})
    if len(vocab) > 1025:
        raise ValueError("Too many distinct apps in the training window")
    index = {t: i for i, t in enumerate(vocab)}

    def encode(histories):
        return torch.tensor([[0] * (LENGTH - len(h)) + [index[t] for t in h] for h in histories],
                            dtype=torch.long, device=device)

    x = encode([h for h, _ in training])
    y = torch.tensor([index[y] for _, y in training], device=device)
    freq = Counter(h for h, _ in training)
    contexts = [h for h, count in freq.most_common(2048) if count >= 3]
    if not contexts:
        return {}, 0
    query = encode(contexts)
    model = NextApp(len(vocab), kind).to(device)
    opt = torch.optim.AdamW(model.parameters(), lr=0.008)
    best = (-1, {})
    last_gain = 0
    for epoch in range(epochs):
        model.train()
        for group in torch.randperm(len(x), device=device).split(128):
            opt.zero_grad(set_to_none=True)
            loss = nn.functional.cross_entropy(model(x[group]), y[group])
            loss.backward()
            torch.nn.utils.clip_grad_norm_(model.parameters(), 1.0)
            opt.step()
        if (epoch + 1) % 4:
            continue
        model.eval()
        with torch.inference_mode():
            probabilities, labels = model(query).softmax(dim=1).max(dim=1)
            rules = {}
            for h, prob, label in zip(contexts, probabilities.tolist(), labels.tolist()):
                if label and prob >= 0.8 and vocab[label] != h[-1]:
                    rules[h] = dict(history=list(h), next=vocab[label], confidence=int(prob*1000),
                                    support=freq[h])
        score, _, rejected = evaluate(tuning, rules, fallback)
        if rejected:
            continue
        if score > best[0]:
            best = (score, rules)
            last_gain = epoch
        if score == len(tuning) or epoch - last_gain >= 16:
            break
    return best[1], best[0]


def train(events, key, output, epochs=48, device=None):
    if len(events) < 200:
        return {"status": "collecting", "transitions": len(events), "required": 200}
    torch.manual_seed(2026)
    device = device or ("cuda" if torch.cuda.is_available() else "cpu")
    if device == "cpu":
        torch.set_num_threads(min(4, torch.get_num_threads()))
    # Do not feed future transitions or the final test period to the optimiser.
    t1, t2 = len(events)*7//10, len(events)*8//10
    training, tuning, test = events[:t1], events[t1:t2], events[t2:]
    tuning_online = online_guesses(training, tuning)
    candidates = {}
    for name in ("gru", "transformer"):
        candidates[name] = fit(training, tuning, tuning_online, name, device, epochs)
    winner = max(candidates, key=lambda k: candidates[k][1])
    rules = candidates[winner][0]
    test_online = online_guesses(events[:t2], test)
    correct, uses, rejected = evaluate(test, rules, test_online)
    report = dict(status="keep_online", training=len(training), tuning=len(tuning), validation=len(test),
                  baseline=evaluate(test, {}, test_online)[0], architecture=winner, device=device,
                  tuning_correct={k: v[1] for k, v in candidates.items()},
                  correct=correct, rule_count=len(rules), candidate_uses=uses, rollback=rejected)
    if (not rules or rejected or uses < 12 or report["correct"] <= report["baseline"] or
            report["correct"] * 4 < len(test) * 3):
        return report
    payload = {k: report[k] for k in ("architecture", "training", "validation", "correct", "baseline")}
    payload.update(version=1, candidateUses=uses, rules=list(rules.values()))
    nonce = os.urandom(12)
    sealed = nonce + AESGCM(key).encrypt(nonce, json.dumps(payload, separators=(",", ":")).encode(), MODEL_DOMAIN)
    output = Path(output)
    with tempfile.NamedTemporaryFile(dir=output.parent, delete=False) as tmp:
        tmp.write(sealed)
    os.replace(tmp.name, output)
    report["status"] = "candidate_saved"
    report["sha256"] = hashlib.sha256(sealed).hexdigest()
    return report


def run_training(folder, key):
    folder = Path(folder)
    return train(load_events(folder, key), key, folder / "candidate.mmmodel")


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dataset", type=Path)
    parser.add_argument("--key", required=True, type=Path)
    args = parser.parse_args()
    print(json.dumps(run_training(args.dataset, args.key.read_bytes()), indent=2))
