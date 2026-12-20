"""Validate paired Windows GPU measurements against the Mac's independent log."""
import csv
import json
import math
import statistics
import sys
from pathlib import Path


def require(ok, message):
    if not ok:
        raise ValueError(message)


def distribution(values):
    values = sorted(values)
    if not values:
        return None
    return dict(n=len(values), median=round(statistics.median(values), 4),
                p95=round(values[math.ceil(len(values) * .95)-1], 4))


def summarize(rows):
    issued = [r for r in rows if r['estimate']]
    early = [r for r in rows if r['auto_first_ms'] < r['rfb_ms']]
    credited = [r for r in rows if r['lead']]
    report = {k: distribution(r[k] for r in rows)
              for k in ('rfb_ms', 'off_first_ms', 'auto_first_ms', 'off_settle_ms', 'auto_settle_ms',
                        'off_draws', 'auto_draws')}
    return dict(
        n=len(rows), **report,
        paired_first_saved_ms=distribution(r['off_first_ms']-r['auto_first_ms'] for r in rows),
        paired_settle_saved_ms=distribution(r['off_settle_ms']-r['auto_settle_ms'] for r in rows),
        predicted=len(issued), before_reply=len(early), at_reply=len(credited),
        returned_before_reply=sum(r['peak'] > 0 and r['lead'] == 0 for r in issued),
        first_when_predicted_ms=distribution(r['auto_first_ms'] for r in issued),
        forecast_mae_px=(round(statistics.mean(abs(r['estimate']-r['dy']) for r in issued), 3)
                         if issued else None),
        lead_abs_px=distribution(abs(r['lead']) for r in credited),
        overshoot_count=sum(abs(r['lead']) > abs(r['dy']) for r in credited),
        max_overshoot_px=max([0] + [abs(r['lead'])-abs(r['dy']) for r in credited]),
        max_handoff_jump_px=max([0] + [abs(r['dy']-r['auto_residual']-r['lead']) for r in credited]),
        redraws_added=sum(r['auto_draws']-r['off_draws'] for r in rows),
    )


def check(root):
    gpu = (root/'gpu.txt').read_text().strip()
    require('NVIDIA L4' in gpu, 'Wrong adapter')
    logs = (root/'events.log').read_text().splitlines()
    rows = list(csv.DictReader((root/'stats.csv').read_text().splitlines()))
    require(len(rows) == 96 and len(logs) == 97 and logs[0] == '0 0 focus 0 raw', 'Incomplete run')
    switches, wheel = [], []
    for i, (record, event) in enumerate(zip(rows, logs[1:]), 1):
        step, app, command, distance, wire = event.split()
        action = record.pop('action')
        r = {k: float(v) for k, v in record.items()}
        require(all(map(math.isfinite, r.values())), f'Non-finite data at {i}')
        require(int(step) == i == r['step'] and int(app) == (i//6)%2, f'Order mismatch at {i}')
        switch = i % 6 == 0
        require(action == ('switch' if switch else 'scroll'), f'Unexpected action at {i}')
        require(command == ('focus' if switch else 'up' if i%6 == 4 else 'down'), f'Input mismatch at {i}')
        require(wire == ('copy' if i <= 48 and not switch else 'raw'), f'Encoding mismatch at {i}')
        require(int(distance) == r['dy'], f'Incorrect detected shift at {i}')
        require(0 < r['rfb_ms'] < 20000, f'Invalid receipt at {i}')
        for mode in ('off', 'auto'):
            require(0 < r[mode+'_first_ms'] <= r[mode+'_settle_ms'] and
                    r['rfb_ms'] <= r[mode+'_settle_ms'] and r[mode+'_draws'] >= 1,
                    f'Invalid timings at {i}')
            require(r[mode+'_errors'] == 0, f'{mode} final RGB mismatch at {i}')
        require(r['off_first_ms'] >= r['rfb_ms'], f'Baseline anticipated at {i}')
        require(abs(r['lead']) <= r['peak'] <= 29, f'Unbounded preview at {i}')
        if not r['estimate']:
            require(not r['peak'] and r['auto_first_ms'] >= r['rfb_ms'], f'Untrained preview at {i}')
        if switch:
            require(not r['dy'] and not r['estimate'], f'Prediction on app switch {i}')
            switches.append(r)
            continue
        require(r['dy'] * (-1 if command == 'up' else 1) > 0, f'Wrong direction at {i}')
        require(r['dy'] * r['lead'] >= 0 and r['dy'] * r['estimate'] >= 0, f'Reversed preview at {i}')
        if i%48 in (1, 2, 3, 7, 8, 9):
            require(not r['estimate'], f'Cold profile leakage at {i}')
        r['app'] = int(app)
        wheel.append(r)
    for app in (0, 1):
        require(any(r['app'] == app and r['auto_first_ms'] < r['rfb_ms'] for r in wheel),
                f'No early motion in reader {app}')
    return dict(gpu=gpu, total=summarize(wheel),
                copy=summarize(wheel[:40]), raw=summarize(wheel[40:]),
                switches_rfb_ms=distribution(r['rfb_ms'] for r in switches),
                final_rgb_mismatches=0, verified_frames_per_mode=len(rows))


if __name__ == '__main__':
    print(json.dumps(check(Path(sys.argv[1])), indent=2))
