"""Validate paired L4 readbacks against independent Mac focus and pixel records."""
import csv
import json
import math
import statistics
import sys
from pathlib import Path


def require(condition, why):
    if not condition:
        raise ValueError(why)


def distribution(values):
    values = sorted(values)
    if not values:
        return None
    return dict(n=len(values), median=round(statistics.median(values), 3),
                p95=round(values[math.ceil(.95*len(values))-1], 3))


def summarize(rows):
    previews = [r for r in rows if r['preview_ms']]
    calls = [r for r in rows if r['predicted']]
    hits = [r for r in calls if r['predicted'] == r['actual']]
    off = [r['off_ms'] for r in rows]
    first = [min(r['auto_ms'],r['preview_ms'] or math.inf) for r in rows]
    # Count an early image as current only if the content agrees with the
    # eventual reply and the preview did not expire during the handover.
    exact = [r['auto_ms'] if r['changed_pixels'] or r['expired'] else early for r,early in zip(rows, first)]
    return dict(n=len(rows), predictions=len(calls), hits=len(hits),
                wrong_suppressed=len(calls)-len(hits), abstain=len(rows)-len(calls),
                previews=len(previews), early=sum(r['preview_ms'] < r['rfb_ms'] for r in previews),
                expired=sum(r['expired'] for r in previews),
                changed=sum(bool(r['changed_pixels']) for r in previews),
                early_exact=sum(a < r['rfb_ms'] for a,r in zip(exact,rows)),
                focus_ms=distribution(r['focus_ms'] for r in rows),
                rfb_ms=distribution(r['rfb_ms'] for r in rows),
                copy_submit_ms=distribution(r['copy_ms'] for r in rows),
                off_ms=distribution(off), auto_first_ms=distribution(first),
                auto_exact_ms=distribution(exact),
                auto_final_ms=distribution(r['auto_ms'] for r in rows),
                paired_first_saved_ms=distribution(b-a for b,a in zip(off, first)),
                paired_exact_saved_ms=distribution(b-a for b,a in zip(off, exact)),
                paired_preview_saved_ms=distribution(r['off_ms']-r['preview_ms'] for r in previews))


def analyze(path):
    events = [line.split() for line in (path/'events.log').read_text().splitlines()]
    with (path/'stats.csv').open(newline='') as f:
        rows = [{k: v if k=='action' else float(v) if k.endswith('_ms') else int(v)
                 for k,v in item.items()} for item in csv.DictReader(f)]
    require(len(events)==len(rows)==45,'Missing steps')
    tokens, previous, hashes = {}, 0, {}
    for i, (event,r) in enumerate(zip(events,rows)):
        num, target, app, window, action, encoding, size, changed, control, checksum = event
        index = int(target)
        expected = (i % 2 if i <= 10 else 0 if i % 2 == 0 else 1 if i%4 == 3 and i!=35 else 2)
        require(i==int(num)==r['step'] and index==expected, f'Wrong order {i}')
        require(action==r['action']==('start' if not i else 'tab' if i<=10 else 'click'),f'Input {i}')
        require(control=={43:'frame-first',44:'expire'}.get(i,'normal'),f'Control {i}')
        require(encoding==('raw' if 9<=i<=42 and i%8 in (1,2) else 'zlib') and
                (int(size)==1024000 if encoding=='raw' else 0<int(size)<1024000),f'Encoding {i}')
        require(r['from_app']==previous and r['actual']==int(app)>0 and r['window']==int(window)>0,
                f'Unconfirmed foreground {i}')
        require(tokens.setdefault(index,(int(app),int(window)))==(int(app),int(window)),f'Window {i}')
        previous = int(app)
        require(r['crc32']==int(checksum),f'RFB RGB differs from Mac {i}')
        require(int(changed)==int(i in (21,29,40)) and
                (hashes.get(index,int(checksum))!=int(checksum))==bool(int(changed)),f'Content {i}')
        hashes[index] = int(checksum)
        require(all(math.isfinite(v) and v>=0 for k,v in r.items() if k!='action'), f'Bad data {i}')
        require(r['off_ms']>=r['rfb_ms']>0 and r['auto_ms']>=r['rfb_ms'] and r['focus_ms']>0,
                f'Timing {i}')
        require(not (r['off_errors'] or r['auto_errors'] or r['preview_errors']),f'GPU RGB {i}')
        require(r['cache_bytes']<=3*640*376*4,f'Unexpected capture {i}')
        if r['preview_ms']:
            require(r['predicted']==r['actual'] and 0 < r['badge_pixels'] <= 92*24 and
                    r['preview_ms']>=r['focus_ms'] and r['expired'] in (0,1),f'Unsafe preview {i}')
            require(bool(r['changed_pixels'])==bool(int(changed)),f'Stale content {i}')
        else:
            require(not (r['expired'] or r['changed_pixels'] or r['badge_pixels']),f'Phantom preview {i}')
        if i<=4 or 11<=i<=14:
            require(not r['predicted'],f'Cold start {i}')
        r['encoding']=encoding
    require(len({v[0] for v in tokens.values()})==len({v[1] for v in tokens.values()})==3,'Missing app')
    require(rows[35]['predicted'] and rows[35]['predicted']!=rows[35]['actual'],'No surprise switch')
    require(rows[43]['rfb_ms']<rows[43]['focus_ms'] and not rows[43]['preview_ms'],'Frame-first rollback')
    require(rows[44]['preview_ms'] and rows[44]['expired'],'Expiry control')
    normal=rows[1:43]
    total=summarize(normal)
    require(total['early'] and total['early_exact'] and total['wrong_suppressed'],'No trained preview evidence')
    return dict(total=total, keyboard=summarize(normal[:10]), pointer=summarize(normal[10:]),
                zlib=summarize([r for r in normal if r['encoding']=='zlib']),
                raw=summarize([r for r in normal if r['encoding']=='raw']),
                regular_steps=len(normal), controls=['frame-first','expire'], verified_switches=44,
                verified_final_readbacks=88, final_rgb_mismatches=0, unconfirmed_previews=0,
                peak_cache_bytes=max(r['cache_bytes'] for r in rows),
                changed_preview_steps=[r['step'] for r in normal if r['changed_pixels']],
                suppressed_steps=[r['step'] for r in normal if r['predicted'] and r['predicted']!=r['actual']])


if __name__=='__main__':
    print(json.dumps(analyze(Path(sys.argv[1])),indent=2))
