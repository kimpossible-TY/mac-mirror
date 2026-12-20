"""Check real Mac window events against both Windows L4 readback series."""
import csv
import json
import math
import statistics
import sys
from pathlib import Path


def check(ok, error):
    if not ok:
        raise ValueError(error)


def stats(values):
    a=sorted(values)
    if not a:
        return None
    return dict(n=len(a),median=round(statistics.median(a),3),p95=a[math.ceil(.95*len(a))-1])


def paired(rows, left, right):
    valid=[r for r in rows if r[left]>0 and r[right]>0]
    return dict(off=stats(r[left] for r in valid),auto=stats(r[right] for r in valid),
                paired_saved=stats(round(r[left]-r[right],3) for r in valid),missing=len(rows)-len(valid))


def read(lines):
    rows=[]
    for row in csv.DictReader(lines):
        item={k:v if k=='action' else float(v) if '.' in v else int(v) for k,v in row.items()}
        check(all(math.isfinite(v) for k,v in item.items() if k!='action'),'Nonfinite measurement')
        rows.append(item)
    return rows


def scroll_summary(rows):
    return dict(n=len(rows),first_ms=paired(rows,'off_first_ms','auto_first_ms'),
                settle_ms=paired(rows,'off_settle_ms','auto_settle_ms'),
                learned=sum(bool(r['estimate']) for r in rows),
                early=sum(0<r['auto_first_ms']<r['rfb_ms'] for r in rows),
                verified48=sum(abs(r['dy'])==48 for r in rows),
                unchanged=sum(not r['changed'] for r in rows),
                rfb_ms=stats(r['rfb_ms'] for r in rows))


def analyze(folder):
    check('NVIDIA L4' in (folder/'gpu.txt').read_text(),'L4 required')
    lines=(folder/'stats.csv').read_text().strip().splitlines()
    check(len(lines)==60 and lines[18].startswith('step,action,rfb_ms,'),'Missing series')
    switches,second=read(lines[:18]),read(lines[18:])
    priors_path=folder/'priors.json'
    priors=json.loads(priors_path.read_text()) if priors_path.exists() else None
    if priors:
        check(len(priors)==2 and all(p['next'] in (0,1) and 0<p['gain']<=4096000
                                     for p in priors),'Invalid training input')
    events=[s.split() for s in (folder/'events.log').read_text().splitlines()]
    check(len(events)==58 and len(switches)==17 and len(second)==41,'Missing events')
    identities={}
    wheels=[]
    previous=0
    for i,(row,event) in enumerate(zip(switches+second,events)):
        step,app,key,window,gesture,size,crc,miss,changed,opaque=event
        app=int(app)
        identity=(int(key),int(window))
        row['app']=app
        row['changed']=int(changed)
        check(int(step)==i and int(size)>0 and app==(i%2 if i<=16 else int(i>=37)),f'Mac event {i}')
        check(identities.setdefault(app,identity)==identity and min(identity)>0,f'Window token {i}')
        check(not row['off_errors'] and not row['auto_errors'],f'Final GPU image differs {i}')
        check(row['rfb_ms']>0,f'Bad input timing {i}')
        if i<=16:
            check(row['step']==i and gesture=='focus' and int(crc)==row['crc32'],f'Switch frame {i}')
            check((row['actual'],row['window'])==identity and row['from_app']==previous,f'Focus {i}')
            previous=row['actual']
            check(min(row['off_ms'],row['auto_ms'])>=row['rfb_ms'] and row['focus_ms']>0,f'Timing {i}')
            check(not row['preview_errors'] and (i>(1 if priors else 4) or not row['predicted']),f'Preview {i}')
            if priors and 2 <= i <= 4:
                expected=identities[priors[1-app]['next']][0]
                check(row['predicted']==expected,f'Prior identity {i}')
            if row['preview_ms']:
                check(row['predicted']==row['actual'] and row['preview_ms']>=row['focus_ms']
                      and row['badge_pixels']>0,f'Wrong preview {i}')
            row['first']=min(row['auto_ms'],row['preview_ms'] or math.inf)
            row['exact']=row['auto_ms'] if row['expired'] or row['changed_pixels'] else row['first']
        else:
            k=i-16
            check(row['step']==k and int(opaque)==row['crc32'],f'Scroll frame {i}')
            if i==37:
                check(row['action']=='switch' and gesture=='focus','Crossover')
                continue
            sign=-1 if k%6==4 else 1
            check(gesture==('down' if sign>0 else 'up') and row['action']=='scroll',f'Wheel {i}')
            check(row['lead']*sign>=0 and row['estimate']*sign>=0,f'Reversed preview {i}')
            if priors:
                check(row['prior_gain']==priors[app]['gain'],f'Prior gain {i}')
                check(0<=row['tile_rows']<=48 and (not row['tile_rows'] or row['estimate']),f'Tile {i}')
            check(row['off_first_ms']==0 or row['off_first_ms']>=row['rfb_ms'],f'Unexpected baseline {i}')
            check(min(row['auto_settle_ms'],row['off_settle_ms'])>=row['rfb_ms'],f'Settle {i}')
            row['overlap_errors']=int(miss)
            wheels.append(row)
    check(len(set(identities.values()))==2 and len(wheels)==40,'Workload')
    s=switches[1:]
    result=dict(switch=dict(n=len(s),predictions=sum(bool(r['predicted']) for r in s),
                hits=sum(r['predicted']==r['actual'] for r in s),
                previews=sum(bool(r['preview_ms']) for r in s),expired=sum(r['expired'] for r in s),
                stale=sum(bool(r['changed_pixels']) for r in s),
                early_exact=sum(r['exact']<r['rfb_ms'] for r in s),
                first_ms=paired(s,'off_ms','first'),exact_ms=paired(s,'off_ms','exact'),
                final_ms=paired(s,'off_ms','auto_ms')),
                scroll=scroll_summary(wheels),chrome=scroll_summary(wheels[:20]),textedit=scroll_summary(wheels[20:]),
                exact_overlap=sum(r['overlap_errors']==0 for r in wheels),final_errors=0,
                final_readbacks=2*(len(s)+len(wheels)),crossover_excluded=1)
    calibration=folder/'calibration.json'
    if calibration.exists():
        data=json.loads(calibration.read_text())
        check(data['target_px']==48 and len(data['wheel_units'])==2 and
              all(x in (24,48) for x in data['wheel_units']),'Bad warm-up calibration')
        result['calibration']=data
    if priors:
        result['history']=dict(early_switch_predictions=sum(bool(r['predicted']) for r in s[:4]),
                               cold_scroll_predictions=sum(bool(r['cold_estimate']) for r in wheels),
                               tile_previews=sum(bool(r['tile_rows']) for r in wheels),
                               tile_rows=sum(r['tile_rows'] for r in wheels),
                               incorrect_scroll=sum(abs(r['estimate']-r['dy'])>1 for r in wheels if r['estimate']))
        result['policy']=choose_policy(result)
    return result


def choose_policy(s):
    """Gate each launcher feature independently on the paired, verified run."""
    a,b=s['switch'],s['scroll']
    check(s['final_readbacks']==112 and not s['final_errors'],'Unsafe final framebuffer')
    switch=(a['hits']==a['predictions'] and not a['stale'] and not a['expired']
            and a['early_exact']>=8 and a['exact_ms']['paired_saved']['median']>0)
    scroll=(('calibration' not in s or s['exact_overlap']==b['n'])
            and not s['history']['incorrect_scroll'] and b['early']>=20
            and not b['first_ms']['missing'] and b['first_ms']['paired_saved']['median']>0
            and b['settle_ms']['paired_saved']['median']>=-8)
    return dict(predictive_switch='auto' if switch else 'off',
                predictive_scroll='auto' if scroll else 'off')


if __name__=='__main__':
    print(json.dumps(analyze(Path(sys.argv[1])),indent=2))
