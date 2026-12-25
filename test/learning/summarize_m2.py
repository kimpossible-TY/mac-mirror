"""Recalculate the energy integrals from macmon samples and tabulate medians."""
from collections import defaultdict
from pathlib import Path
import hashlib
import json
import math
import statistics
import sys

from bench_m2 import average, ENGINES, POWER, trace


def check(ok, message):
    if not ok:
        raise ValueError(message)


def summarize(directory):
    rows = [json.loads(line) for line in (directory/'runs.jsonl').read_text().splitlines()]
    groups = defaultdict(list)
    seen = set()
    check(len({(r['budget'], r['mixed'], 'ri_energy_nj' in r) for r in rows}) == 1,
          'Missing or mixed schedules')
    for r in rows:
        n, engine = r['n'], r['engine']
        name = f"{r['round']}-{n}-{engine}"
        check(engine in ENGINES and r['device']==engine and name not in seen, name)
        seen.add(name)
        check(r['rows']==hashlib.sha256(json.dumps(trace(n, r['mixed'])).encode()).hexdigest(), name)
        check(r['validation']==n-n*8//10 and r['training']==n*7//10, name)
        check(0 < r['fit_s'] <= r['seconds'] and r['footprint']>0 and r['rss']>0, name)
        if 'ri_energy_nj' in r:
            check(r['ri_energy_nj']>0 and math.isclose(r['ri_energy_nj']/1e9, r['accounted_j']),
                  name+' process accounting')
        check(all(0 < r['epochs'][kind] <= r['budget'] for kind in ('gru','transformer')),name)
        check(r['plugged'] and r['samples']>=5, name+' interrupted or insufficient samples')
        data = json.loads((directory/(name+'.json')).read_text())
        check(all(a['t'] < b['t'] for a,b in zip(data,data[1:])), name)
        for k in POWER:
            power = average(data,r['begin'],r['finish'],k)
            check(math.isclose(power,r[k]) and power>=0,name+' '+k)
        for k,w in [('chip_j','chip_power'),('system_j','sys_power')]:
            check(math.isclose(r[k],(r['finish']-r['begin'])*r[w]),name+' '+k)
        groups[n,engine].append(r)
    sizes=sorted({r['n'] for r in rows})
    rounds=max(r['round'] for r in rows)+1
    check(len(seen)==len(sizes)*len(ENGINES)*rounds, 'Incomplete comparison')
    results = []
    for n in sizes:
        for engine in ENGINES:
            g = groups[n,engine]
            item = dict(n=n,engine=engine,runs=len(g),validation=g[0]['validation'],
                        approved=sum(r['status']=='candidate_saved' for r in g),
                        worst_correct=min(r['correct'] for r in g),
                        max_sample_gap=max(r['max_gap'] for r in g))
            for k in ('seconds','fit_s','footprint','rss','chip_j','system_j','extra_j',
                      'correct','baseline','base_chip_power',*POWER):
                item[k]=statistics.median(r[k] for r in g)
            item['range_s']=[min(r['seconds'] for r in g),max(r['seconds'] for r in g)]
            if 'ri_energy_nj' in g[0]:
                item['accounted_j']=statistics.median(r['accounted_j'] for r in g)
            results.append(item)
    return results


if __name__=='__main__':
    print(json.dumps(summarize(Path(sys.argv[1])),indent=2))
