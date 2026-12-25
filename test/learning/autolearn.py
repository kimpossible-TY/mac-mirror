"""Train, deploy to a real isolated helper, reject ties and roll back without touching user data."""
from pathlib import Path
import os
import json
import time
import sys
import socket
import shutil
import tempfile
import subprocess

root = Path(__file__).resolve().parents[2]
sys.path.insert(0,str(root/'tools/learning'))
import autolearn as local

prior = Path((root/'build/learning/last-test').read_text().strip())
binary = Path(sys.argv[1]).resolve()
backend = sys.argv[2] if len(sys.argv)>2 else 'cpu'
assert backend in ('mlx','mps','cpu')
now = int(time.time())
assert not local.reason({},199,199,now)
assert local.reason({},200,200,now) == 'initial'
assert local.reason({'trained':now},1000,500,now) == 'new_samples'
assert not local.reason({'trained':now},1000,499,now)
assert local.reason({'trained':now-7*86400},1000,1,now) == 'weekly'
assert not local.reason({'trained':now-7*86400},1000,0,now)
assert local.reason({'trained':now,'degraded':True},1000,12,now) == 'regression'
print('PASS triggers')

with tempfile.TemporaryDirectory(dir=root/'build/learning') as d:
    folder = Path(d)
    home = folder/'home'
    home.mkdir()
    (home/'trainer').mkdir()
    (home/'trainer/backend').write_text(backend)
    shutil.copyfile(prior/'test-home/learning.key',home/'learning.key')
    shutil.copytree(prior/'cloud',folder/'backup')
    candidate = folder/'backup/Datasets-v1/candidate.mmmodel'
    candidate.unlink(missing_ok=True)
    env = dict(os.environ,MAC_MIRROR_LEARNING_HOME=str(home))
    subprocess.run([binary,'--learning-restore',folder/'disk',folder/'backup'],env=env,check=True,
                   stdout=subprocess.DEVNULL)
    status = home/'status.json'
    state = home/'autolearn.json'
    current = home/'current.mmmodel'
    previous = home/'previous.mmmodel'
    local.save(status,{'model':'온라인'})
    def run(idle=True):
        return local.cycle(home,now,lambda delay: idle)
    local.save(status,{'model':'온라인','connected':True})
    assert run()['status']=='waiting_idle'
    local.save(status,{'model':'온라인'})
    assert run(False)['status']=='waiting_idle' and not candidate.exists()
    result=run()
    assert result['status']=='awaiting_helper' and result['total']==639,result
    assert result['report']['correct']>result['report']['incumbent']
    assert result['report']['device']==backend,result
    if backend=='mlx':
        assert 'torch' not in sys.modules
    print('PASS real backend comparison',result['report'])
    assert run()['status']=='awaiting_helper'
    def restart(expected):
        status.unlink(missing_ok=True)
        with socket.socket() as s:
            s.bind(('127.0.0.1',0))
            port=s.getsockname()[1]
        proc=subprocess.Popen([binary,'--bind','127.0.0.1','--port',str(port)],env=env)
        try:
            for _ in range(150):
                if status.exists():
                    info=json.loads(status.read_text())
                    if info['model']==expected and not info['storageIssue'] and info['transitions']==639:
                        return
                time.sleep(.1)
            raise AssertionError('deployment failed')
        finally:
            proc.terminate()
            proc.wait(timeout=5)
    restart(result['report']['architecture'].upper())
    first=current.read_bytes()
    assert first==candidate.read_bytes() and run()['new']==0
    state.unlink()
    tied=run()
    assert tied['status']=='retained' and tied['report']['correct']==tied['report']['incumbent']
    assert candidate.read_bytes()==first
    print('PASS actual helper loaded candidate and equal retrain retained incumbent')
    local.save(status,{'model':local.REJECTED})
    assert run()['fallback']=='online'
    assert not candidate.exists() and not current.exists()
    restart('온라인')
    assert run()['status']=='collecting'
    from unittest.mock import patch
    with patch.object(local,'snapshot',side_effect=AssertionError('rescanned unchanged batches')):
        assert run()['status']=='collecting'
    # A retrained copy with different ciphertext is still the rejected policy.
    persisted = json.loads(state.read_text())
    persisted['cursor']=''
    persisted.pop('scan', None)
    local.save(state,persisted)
    retry = run()
    assert retry['reason']=='regression' and retry['report']['status']=='previously_rejected'
    assert not candidate.exists()
    print('PASS durable online rollback and rejected-policy quarantine across restart')
    # An eligible prior must also beat the online predictor on the latest holdout.
    local.put(previous, first)
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    key=(home/'learning.key').read_bytes()
    bad=local.decrypt(first,key,b'mac-mirror/model/v1')
    for r in bad['rules']:
        r['next']='f'*16
    nonce=os.urandom(12)
    blob=nonce+AESGCM(key).encrypt(nonce,json.dumps(bad).encode(),b'mac-mirror/model/v1')
    local.put(current,blob)
    local.put(candidate,blob)
    local.save(status,{'model':local.REJECTED})
    assert run()['fallback']=='previous'
    restart(result['report']['architecture'].upper())
    assert current.read_bytes()==first
    print('PASS previous model revalidated and restored')
    settings=home/'settings.json'
    cfg=json.loads(settings.read_text())
    local.save(settings,dict(cfg,enabled=False))
    assert run()['status']=='disabled'
    local.save(settings,cfg)
    chunk=next((folder/'disk/Learning-v1').glob('*.mmlearn'))
    local.put(chunk,chunk.read_bytes()[:-1])
    from cryptography.exceptions import InvalidTag
    try: run()
    except InvalidTag: pass
    else: raise AssertionError('corruption accepted')
    assert current.read_bytes()==first
    print('PASS disabled and corrupt storage did not replace model')
