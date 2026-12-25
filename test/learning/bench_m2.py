"""Fresh-process comparison on macOS. Synthetic switches only, no user data."""
import argparse
from datetime import datetime
import hashlib
import json
import os
from pathlib import Path
import random
import re
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[2]
ENGINES = ('cpu','mps','mlx')
POWER = ('cpu_power','gpu_power','chip_power','sys_power')


def trace(count, mixed):
    # These branches can only be resolved with a longer-than-online history.
    rng = random.Random(2026)
    tokens = [f'{i:016x}' for i in range(1,9)]
    pattern = [0,1,0,1,0,2,0,1,0,1,0,3]
    h = (tokens[0],)
    rows = []
    for i in range(1,count+1):
        label = pattern[i % len(pattern)]
        if mixed and rng.random()<.04:
            label = rng.randrange(4,8)
        if tokens[label]==h[-1]:
            label = (label+1)%8
        target = tokens[label]
        rows.append((h,target))
        h = (*h,target)[-8:]
    return rows


def worker(engine, count, mixed, epochs):
    sys.path.insert(0,str(ROOT/'tools/learning'))
    rows = trace(count,mixed)
    digest = hashlib.sha256(json.dumps(rows).encode()).hexdigest()
    with tempfile.TemporaryDirectory(dir=ROOT/'build/learning') as d:
        import train
        backend = None
        if engine=='mlx':
            import mlx_backend as backend
            version = backend.mx.__version__
            assert 'torch' not in sys.modules
        else:
            import torch
            torch.set_num_threads(2)
            version = torch.__version__
            if engine=='mps':
                assert torch.backends.mps.is_available()
        start = time.time()
        report = train.train(rows,os.urandom(32),Path(d)/'test.mmmodel',device=engine,
                             epochs=epochs,mlx_backend=backend)
        if engine=='mlx':
            backend.mx.synchronize()
        if engine=='mps':
            torch.mps.synchronize()
        end = time.time()
        report.pop('sha256',None)
        print(json.dumps(dict(start=start,end=end,fit_s=end-start,version=version,rows=digest,**report)))


def monitor(proc, data):
    for line in proc.stdout:
        item = json.loads(line)
        t = datetime.fromisoformat(item['timestamp']).timestamp()
        data.append(dict(t=t,ac=item['battery_plugged'],**{k:item[k] for k in POWER}))


def average(samples,start,end,field):
    # Weight intervals by overlap with the timed process.
    points = [(max(0,min(b['t'],end)-max(a['t'],start)),b[field])
              for a,b in zip(samples,samples[1:])]
    duration = sum(w for w,_ in points)
    if abs(duration-(end-start))>.01:
        raise RuntimeError('incomplete power samples')
    return sum(w*p for w,p in points)/duration


def measure(engine,count,mixed,epochs,raw,counter=None):
    data=[]
    timer = [str(counter)] if counter else ['/usr/bin/time','-l']
    proc = subprocess.Popen(['macmon','pipe','-i','100'],text=True,stdout=subprocess.PIPE)
    reader = threading.Thread(target=monitor,args=(proc,data))
    reader.start()
    try:
        deadline = time.monotonic()+12
        while len(data)<3:
            if not reader.is_alive() or time.monotonic()>deadline:
                raise RuntimeError('macmon unavailable')
            time.sleep(.05)
        time.sleep(2)
        start = time.time()
        child = subprocess.run(timer+['/usr/bin/nice','-n','15',sys.executable,
                                '-I','-B',__file__,'--worker',engine,'--sizes',str(count),
                                '--epochs',str(epochs)]+(['--mixed'] if mixed else []),
                               env=dict(os.environ,PYTORCH_ENABLE_MPS_FALLBACK='0',LC_ALL='C'),
                               text=True,capture_output=True,timeout=480)
        end = time.time()
        if child.returncode:
            raise RuntimeError(child.stderr[-2300:])
        # The sampler sometimes falls behind when macOS pages in a framework.
        # Wait for actual timestamp coverage before closing the pipe.
        deadline = time.monotonic()+20
        while data[-1]['t'] < end+2.35:
            if not reader.is_alive() or time.monotonic()>deadline:
                raise RuntimeError('macmon stopped before the post-run baseline')
            time.sleep(.05)
    finally:
        proc.terminate()
        proc.wait(timeout=5)
        reader.join(timeout=5)
    raw.write_text(json.dumps(data))
    r = json.loads(child.stdout)
    r.update(seconds=end-start,begin=start,finish=end,engine=engine,n=count,mixed=mixed,
             budget=epochs,samples=sum(start<=s['t']<=end for s in data),
             max_gap=max(b['t']-a['t'] for a,b in zip(data,data[1:]) if start<=b['t']<=end),
             plugged=all(s['ac'] for s in data))
    for k,field in [('footprint','peak memory footprint'),('rss','maximum resident set size')]:
        r[k]=int(re.search(r'(\d+)\s+'+field,child.stderr)[1])/2**20
    if counter:
        r['ri_energy_nj'] = int(re.search(r'(\d+)\s+ri_energy_nj',child.stderr)[1])
        r['accounted_j'] = r['ri_energy_nj']/1e9
    for field in POWER:
        r[field]=average(data,start,end,field)
        r['base_'+field]=(average(data,start-2,start,field)+average(data,end+.35,end+2.35,field))/2
    r['chip_j']=r['seconds']*r['chip_power']
    r['system_j']=r['seconds']*r['sys_power']
    r['extra_j']=r['seconds']*(r['chip_power']-r['base_chip_power'])
    return r


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--worker',choices=ENGINES)
    parser.add_argument('--sizes',type=int,nargs='+',default=[200,1000,5000])
    parser.add_argument('--rounds',type=int,default=3)
    parser.add_argument('--epochs',type=int,default=48)
    parser.add_argument('--mixed',action='store_true')
    parser.add_argument('--process-energy',action='store_true',
                        help='also read macOS process counters (requires the macOS SDK)')
    parser.add_argument('--out',type=Path)
    args=parser.parse_args()
    if args.worker:
        worker(args.worker,args.sizes[0],args.mixed,args.epochs)
        return
    if (not args.out or args.epochs<4 or args.epochs%4 or args.rounds < 1 or
            len(set(args.sizes)) != len(args.sizes) or min(args.sizes)<200 or max(args.sizes)>8192):
        parser.error('Specify a new output folder, 200–8192 rows and epochs in multiples of 4')
    args.out.mkdir(parents=True,exist_ok=False)
    counter = None
    if args.process_energy:
        counter = args.out.resolve()/'rusage_macos'
        subprocess.run(['xcrun','clang','-O2',Path(__file__).with_name('rusage_macos.c'),
                        '-o',counter],check=True)
    with (args.out/'runs.jsonl').open('w') as f:
        for i in range(args.rounds):
            sizes=args.sizes[i%len(args.sizes):]+args.sizes[:i%len(args.sizes)]
            for count in sizes:
                offset=(i+args.sizes.index(count))%3
                for engine in ENGINES[offset:]+ENGINES[:offset]:
                    print('start',i,count,engine,flush=True)
                    raw=args.out/f'{i}-{count}-{engine}.json'
                    r=measure(engine,count,args.mixed,args.epochs,raw,counter)
                    r['round']=i
                    f.write(json.dumps(r)+'\n')
                    f.flush()
                    print({k:round(r[k],3) if type(r[k]) is float else r[k] for k in
                           ('seconds','fit_s','footprint','chip_power','chip_j','extra_j',
                            'correct','baseline','epochs','status','max_gap')},flush=True)


if __name__=='__main__':
    main()
