"""Compare MLX logits and gradients to PyTorch with the same parameters and padding."""
from pathlib import Path
import sys

import numpy as np
import torch
import mlx.core as mx
import mlx.nn as nn

sys.path.insert(0,str(Path(__file__).resolve().parents[2]/'tools/learning'))
import mlx_backend
import train

torch.set_num_threads(2)
torch.manual_seed(2026)
mlx_backend.seed(2026)


def mapping(kind):
    names = {'embed':'embed.weight'}
    for suffix in ('weight','bias'):
        names['readout.'+suffix]='readout.'+suffix
        if kind=='gru':
            names['input.'+suffix]='encoder.'+suffix+'_ih_l0'
            names['recurrent.'+suffix]='encoder.'+suffix+'_hh_l0'
        else:
            for local,ref in [('ff1','linear1.'),('ff2','linear2.'),('ln1','norm1.'),
                              ('ln2','norm2.'),('qkv','self_attn.in_proj_'),('out','self_attn.out_proj.')]:
                names[local+'.'+suffix]='encoder.layers.0.'+ref+suffix
            names['positions']='positions'
    return names


def check(kind):
    net = train.NextApp(9,kind).eval()
    other = mlx_backend.NextApp(9,kind)
    names = mapping(kind)
    assert set(names.values())==set(dict(net.named_parameters()))
    other.load_weights([(key,mx.array(net.state_dict()[name].numpy())) for key,name in names.items()],
                       strict=True)
    # Dropout is disabled for both backends so that gradient comparisons are meaningful.
    other.eval()
    inputs = [[0,0,0,0,0,0,0,2],[0,0,0,1,2,3,4,2],[5,2,3,2,8,7,6,3]]
    labels = [1,5,4]
    logits = net(torch.tensor(inputs))
    loss = torch.nn.functional.cross_entropy(logits,torch.tensor(labels))
    loss.backward()
    x = mx.array(inputs)
    y = mx.array(labels)
    output = other(x)
    np.testing.assert_allclose(np.array(output),logits.detach().numpy(),rtol=1e-4,atol=3e-6)
    value,grads = nn.value_and_grad(other,lambda m:nn.losses.cross_entropy(
            m(x),y,reduction='mean'))(other)
    np.testing.assert_allclose(value.item(),loss.item(),rtol=1e-5,atol=1e-6)
    worst = 0
    for path,name in names.items():
        g = grads
        for entry in path.split('.'):
            g=g[entry]
        a,b=np.array(g),net.get_parameter(name).grad.numpy()
        np.testing.assert_allclose(a,b,rtol=2e-4,atol=4e-6,err_msg=path)
        worst=max(worst,float(np.max(np.abs(a-b))))
    print('PASS',kind,'logits, loss and',len(names),'gradient tensors. Maximum absolute gradient error',worst)


if __name__=='__main__':
    for kind in ('gru','transformer'):
        check(kind)
