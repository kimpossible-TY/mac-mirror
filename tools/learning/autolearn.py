"""Local, offline next-app training for the mac-mirror login helper."""
import fcntl
import hashlib
import hmac
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

HOME = Path.home() / 'Library/Application Support/mac-mirror'
FIRST, STEP, LIMIT = 200, 500, 8192
DAY = 86400
REJECTED = '온라인 · 후보 제외'


def read(path, limit=2_000_000):
    if path.is_symlink() or not path.is_file() or path.stat().st_size > limit:
        raise ValueError('invalid file')
    return path.read_bytes()


def put(path, data):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    try:
        os.replace(f.name, path)
    finally:
        Path(f.name).unlink(missing_ok=True)


def save(path, data):
    put(path, json.dumps(data, ensure_ascii=False, sort_keys=True).encode())


def check_store(folder, key):
    marker = hmac.digest(key, ('store/' + folder.name).encode(), 'sha256')
    if not hmac.compare_digest(read(folder/'store.id', 32), marker):
        raise ValueError('wrong store')


def decrypt(data, key, domain):
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    return json.loads(AESGCM(key).decrypt(data[:12], data[12:], domain))


def snapshot(folder, key, after, oldest):
    check_store(folder, key)
    rows, added, latest = [], 0, ''
    for path in sorted(folder.glob('*.mmlearn'), reverse=True):
        if not re.fullmatch(r'\d{8}-\d{8}\.mmlearn', path.name):
            raise ValueError('batch name')
        if int(path.name[:8]) <= oldest:
            break
        latest = latest or path.name
        batch = decrypt(read(path), key, b'mac-mirror/learning/v1')
        if (batch['version'] != 1 or len(batch['events']) > 256 or
                path.name != f"{batch['day']:08d}-{batch['sequence']:08d}.mmlearn"):
            raise ValueError('batch')
        for event in reversed(batch['events']):
            if 'next' not in event:
                continue
            h, target = tuple(event['history']), event['next']
            if not 1 <= len(h) <= 8 or h[-1] == target or not all(
                    re.fullmatch('[0-9a-f]{16}', x) for x in (*h, target)):
                raise ValueError('transition')
            added += path.name > after
            rows.append((h, target))
            if len(rows) == LIMIT:
                return rows[::-1], added, latest
    return rows[::-1], added, latest


def ready(waited):
    power = subprocess.check_output(['/usr/bin/pmset', '-g', 'batt'], text=True)
    if 'AC Power' not in power:
        charge = re.search(r'(\d+)%', power)
        if waited < DAY or not charge or int(charge[1]) < 50:
            return False
    idle = subprocess.check_output(['/usr/sbin/ioreg', '-c', 'IOHIDSystem', '-r', '-d', '1'], text=True)
    match = re.search(r'"HIDIdleTime" = (\d+)', idle)
    return waited >= DAY or bool(match and int(match[1]) >= 120_000_000_000)


def load_module(name):
    # Callers supply a fixed sibling name, never code from a dataset or backup.
    spec = importlib.util.spec_from_file_location(name, Path(__file__).with_name(name+'.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def preferred_backend(home):
    path = home/'trainer'/'backend'
    if not path.exists():
        return 'cpu'
    name = read(path,32).strip()
    return name.decode('ascii') if name in (b'mps',b'mlx') else 'cpu'


def fit_challenger(module, rows, key, path, home, state):
    preferred = preferred_backend(home)
    failed = None
    if preferred != 'cpu':
        # A native GPU driver failure may terminate Python without an exception.
        # A marker lets the next scheduled pass recover on CPU in that case.
        if state.get('attempt') == preferred:
            failed = 'interrupted'
        else:
            state['attempt'] = preferred
            save(home/'autolearn.json', state)
            try:
                if preferred == 'mlx':
                    report = module.train(rows,key,path,device='mlx',mlx_backend=load_module('mlx_backend'))
                else:
                    import torch
                    torch.set_num_threads(2)
                    if not torch.backends.mps.is_available():
                        raise RuntimeError('MPS unavailable')
                    report = module.train(rows,key,path,device='mps')
            except (ImportError, OSError, RuntimeError, MemoryError, ValueError, AttributeError) as exc:
                failed = type(exc).__name__
            else:
                state.pop('attempt')
                return report
    import torch
    torch.set_num_threads(2)
    if failed:
        path.unlink(missing_ok=True)
    report = module.train(rows,key,path,device='cpu')
    state.pop('attempt',None)
    if failed:
        report.update(fallback_from=preferred, fallback_reason=failed)
    return report


def score(module, data, key, rows):
    model = decrypt(data, key, b'mac-mirror/model/v1')
    rules = {tuple(r['history']): r for r in model['rules']}
    split = len(rows)*8//10
    test = rows[split:]
    fallback = module.online_guesses(rows[:split], test)
    return module.evaluate(test, rules, fallback)


def policy_id(data, key):
    # Different AES nonces or confidence scores can describe identical predictions.
    model = decrypt(data, key, b'mac-mirror/model/v1')
    mapping = sorted((r['history'],r['next']) for r in model['rules'])
    return hashlib.sha256(json.dumps(mapping).encode()).hexdigest()


def eligible_previous(path, key, rows):
    if not path.exists() or len(rows) < FIRST:
        return None
    from cryptography.exceptions import InvalidTag
    try:
        old = read(path)
        m = load_module('train')
        hits, uses, rejected = score(m, old, key, rows)
    except (InvalidTag, ValueError, KeyError, OSError):
        # A damaged backup must not prevent a rollback to the online predictor.
        return None
    split = len(rows)*8//10
    test = rows[split:]
    online = m.evaluate(test, {}, m.online_guesses(rows[:split],test))[0]
    if not rejected and uses >= 12 and hits > online and hits*4 >= len(test)*3:
        return old
    return None


def reason(state, total, added, now):
    if total < FIRST:
        return None
    if not state.get('trained'):
        return 'initial'
    if state.get('degraded') and added >= 12:
        return 'regression'
    if added >= STEP:
        return 'new_samples'
    if added and now - state['trained'] >= 7*DAY:
        return 'weekly'
    return None


def cycle(home, now, available=ready):
    cfg = json.loads(read(home/'settings.json'))
    if not cfg['enabled']:
        return {'status':'disabled'}
    key = read(home/'learning.key', 32)
    if len(key) != 32:
        raise ValueError('key')
    folder = Path(cfg['root'])/'Learning-v1'
    status = json.loads(read(home/'status.json'))
    state_file = home/'autolearn.json'
    state = json.loads(read(state_file)) if state_file.exists() else {}
    # Batches are immutable. Only reuse counts while no training or rollback
    # is due. Never evaluate or deploy rules from cached samples.
    oldest = now//DAY-cfg['days']
    stamp = folder.stat()
    scan = [stamp.st_dev, stamp.st_ino, stamp.st_mtime_ns, oldest]
    if (state.get('scan') == scan and state.get('status') == 'collecting'
            and status['model'] != REJECTED and cfg['autoBackup']
            and not reason(state, state['total'], state['new'], now)):
        check_store(folder,key)
        return state
    rows, added, last = snapshot(folder, key, state.get('cursor',''), oldest)
    state['scan'] = scan
    state.update(total=len(rows), new=added, checked=now)
    active = home/'current.mmmodel'
    previous = home/'previous.mmmodel'
    current = read(active) if active.exists() else None
    def finish(stage):
        state['status'] = stage
        save(state_file, state)
        return state

    def lock():
        f = (home/'.lock').open('a')
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            if (json.loads(read(home/'settings.json')) != cfg or read(home/'learning.key') != key
                    or (read(active) if active.exists() else None) != current):
                raise RuntimeError('changed during training')
            check_store(folder, key)
            check_store(remote, key)
            return f
        except Exception:
            f.close()
            raise

    if not cfg['autoBackup']:
        return finish('paused_backup_disabled')
    remote = Path(cfg['backup'])/'Datasets-v1'
    candidate = remote/'candidate.mmmodel'
    check_store(remote, key)
    pending = read(candidate) if candidate.exists() else None
    # The existing helper hot-loads this encrypted file during its backup pass.
    if pending and pending != current:
        return finish('awaiting_helper')
    if status['model'] == REJECTED and current:
        # The running helper has already fallen back to online. Persist that
        # decision across restarts, or restore a separately revalidated model.
        restore = eligible_previous(previous, key, rows)
        state['rejected_policy'] = policy_id(current,key)
        if restore and policy_id(restore,key) == state['rejected_policy']:
            restore = None
        with lock():
            if ((read(candidate) if candidate.exists() else None) != pending or
                    json.loads(read(home/'status.json'))['model'] != REJECTED):
                raise RuntimeError('changed candidate')
            if restore:
                put(candidate, restore)
            else:
                candidate.unlink(missing_ok=True)
                active.unlink(missing_ok=True)
            previous.unlink(missing_ok=True)
            state.update(degraded=True, rollback=now, fallback='previous' if restore else 'online')
            return finish('rolled_back')

    trigger = reason(state,len(rows),added,now)
    if not trigger:
        state.pop('waiting',None)
        return finish('collecting')
    state['reason'] = trigger
    waited = now-state.setdefault('waiting',now)
    if (status.get('connected') and waited < DAY) or not available(waited):
        return finish('waiting_idle')
    m = load_module('train')
    with tempfile.TemporaryDirectory(dir=folder.parent) as tmp:
        path = Path(tmp)/'challenger.mmmodel'
        report = fit_challenger(m,rows,key,path,home,state)
        incumbent = score(m,current,key,rows)[0] if current else report['baseline']
        report['incumbent'] = incumbent
        improve = report['status']=='candidate_saved' and report['correct'] > incumbent
        if improve and policy_id(read(path),key) == state.get('rejected_policy'):
            improve = False
            report['status'] = 'previously_rejected'
        if not improve and report['status']=='candidate_saved':
            report['status']='keep_current'
        with lock():
            if ((read(candidate) if candidate.exists() else None) != pending or
                    json.loads(read(home/'status.json'))['model'] != status['model']):
                raise RuntimeError('model changed')
            if improve:
                if current:
                    put(previous,current)
                else:
                    previous.unlink(missing_ok=True)
                put(candidate,read(path))
            state.update(cursor=last,trained=now,report=report,new=0,degraded=False)
            state.pop('waiting',None)
            return finish('awaiting_helper' if improve else 'retained')


def main():
    os.umask(0o077)
    with (HOME/'.trainer.lock').open('a') as f:
        fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
        now = int(time.time())
        try:
            state = cycle(HOME,now)
            result = {k:state[k] for k in ('status','total','new','trained','rollback') if k in state}
            result['backend'] = preferred_backend(HOME)
            if state.get('report'):
                result['last_device'] = state['report'].get('device')
        except Exception as exc:
            save(HOME/'trainer-status.json',dict(checked=now,status='retry',error=type(exc).__name__))
            raise SystemExit(1) from None
        save(HOME/'trainer-status.json',dict(checked=now,**result))


if __name__ == '__main__':
    main()
