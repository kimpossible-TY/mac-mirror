import csv
import json
import math
import statistics
import sys
from pathlib import Path

root = Path(sys.argv[1])
rows = list(csv.DictReader((root/'stats.csv').read_text().splitlines()))
if len(rows)!=30 or len((root/'events.log').read_text().splitlines())!=31:
    raise SystemExit('Incomplete run')
for i,r in enumerate(rows,1):
    if int(r['step'])!=i or r['action']!=('switch' if i%5==0 else 'scroll'):
        raise SystemExit('Unexpected sequence')
    if not all(0 < float(r[k]) < math.inf for k in ('rfb_ms','neural_gpu_ms')):
        raise SystemExit('Invalid timings')
def summary(group,key):
    values=sorted(float(r[key]) for r in group)
    return dict(n=len(group),median=statistics.median(values),p95=values[math.ceil(len(group)*.95)-1])
report = {'gpu':(root/'gpu.txt').read_text().strip(),
          'neural_first_ms':float(rows[0]['neural_gpu_ms']),
          'neural_warm_ms':summary(rows[1:],'neural_gpu_ms')}
for action in ['switch','scroll']:
    group=[r for r in rows if r['action']==action]
    report[action+'_rfb_ms']=summary(group,'rfb_ms')
report['detected_48px']=sum(int(r['scroll_px'])==48 for r in rows if r['action']=='scroll')
print(json.dumps(report,indent=2))
if report['detected_48px']!=24:
    raise SystemExit('Scroll detection mismatch')
