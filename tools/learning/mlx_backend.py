"""M2 GPU implementation of the two next-app networks. No PyTorch import."""
import math

import mlx.core as mx
import mlx.nn as nn
import mlx.optimizers as optim


def seed(value):
    if not mx.metal.is_available():
        raise RuntimeError("MLX Metal is unavailable")
    mx.set_default_device(mx.gpu)
    mx.random.seed(value)


class NextApp(nn.Module):
    """Match PyTorch's reset-after GRU and post-norm encoder, including padding."""
    def __init__(self, size, kind):
        super().__init__()
        self.kind = kind
        self.embed = mx.random.normal((size, 32))
        self.readout = nn.Linear(32, size)
        if kind == "gru":
            self.input = nn.Linear(32, 96)
            self.recurrent = nn.Linear(32, 96)
        else:
            self.positions = mx.random.normal((1, 8, 32)) * .1
            self.qkv = nn.Linear(32, 96)
            bound = math.sqrt(6 / (32 + 96))
            self.qkv.weight = mx.random.uniform(-bound, bound, (96, 32))
            self.qkv.bias = mx.zeros((96,))
            self.out = nn.Linear(32, 32)
            self.out.bias = mx.zeros((32,))
            self.ff1 = nn.Linear(32, 64)
            self.ff2 = nn.Linear(64, 32)
            self.ln1 = nn.LayerNorm(32)
            self.ln2 = nn.LayerNorm(32)
            self.dropout = nn.Dropout(.05)

    def __call__(self, x):
        v = self.embed[x] * (x != 0)[..., None]
        if self.kind == 'gru':
            inputs = self.input(v)
            h = mx.zeros((x.shape[0], 32))
            for t in range(x.shape[1]):
                ir, iz, inn = mx.split(inputs[:, t], 3, axis=-1)
                hr, hz, hn = mx.split(self.recurrent(h), 3, axis=-1)
                r, z = mx.sigmoid(ir + hr), mx.sigmoid(iz + hz)
                h = (1 - z) * mx.tanh(inn + r * hn) + z * h
            return self.readout(h)

        v = v + self.positions
        batch, length, _ = v.shape
        q, k, val = [a.reshape(batch, length, 4, 8).transpose(0, 2, 1, 3)
                     for a in mx.split(self.qkv(v), 3, axis=-1)]
        logits = (q / math.sqrt(8)) @ k.swapaxes(-1, -2)
        weights = mx.softmax(mx.where((x != 0)[:, None, None, :], logits, -mx.inf), axis=-1)
        attended = (self.dropout(weights) @ val).transpose(0, 2, 1, 3).reshape(v.shape)
        v = self.ln1(v + self.dropout(self.out(attended)))
        ff = self.ff2(self.dropout(nn.relu(self.ff1(v))))
        return self.readout(self.ln2(v + self.dropout(ff))[:, -1])


def steps(x, y, query, size, kind, device, epochs):
    x, y, query = [mx.array(data, dtype=mx.int32) for data in (x, y, query)]
    model = NextApp(size, kind)
    opt = optim.AdamW(learning_rate=.008, weight_decay=.01, bias_correction=True)
    opt.init(model.trainable_parameters())

    def loss(net, batch, targets):
        return nn.losses.cross_entropy(net(batch), targets, reduction='mean')

    grad = nn.value_and_grad(model, loss)
    state = [model.state, opt.state, mx.random.state]

    def step(batch, targets):
        value, gradients = grad(model, batch, targets)
        gradients, _ = optim.clip_grad_norm(gradients, 1.0)
        opt.update(model, gradients)
        return value

    for epoch in range(epochs):
        model.train()
        order = mx.random.permutation(x.shape[0])
        for i in range(0, x.shape[0], 128):
            idx = order[i:i+128]
            value = step(x[idx], y[idx])
            mx.eval(state, value)
        if (epoch + 1) % 4 == 0:
            model.eval()
            probs = mx.softmax(model(query), axis=-1)
            top, labels = mx.max(probs, axis=-1), mx.argmax(probs, axis=-1)
            mx.eval(top, labels)
            yield epoch + 1, top.tolist(), labels.tolist()
