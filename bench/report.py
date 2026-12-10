"""Render a release report from complete, matching QEMU runs."""
from pathlib import Path
import json
import sys

ROOT=Path(__file__).resolve().parents[1]


def read(path):
    return json.loads(path.read_text())


def report(soak):
    release=read(soak/'release.json')
    runs={'soak':soak}
    for mode in ('gate','demo','pilot','study','idle'):
        runs[mode]=max(p for p in (ROOT/'results').glob(f'phase?-{mode}-*')
                       if not (p/'INCOMPLETE').exists() and read(p/'release.json')==release)
    if (soak/'INCOMPLETE').exists():
        raise ValueError('Incomplete soak')
    data={k:read(p/'summary.json') for k,p in runs.items() if k not in ('gate','demo')}
    if not all(r['passed'] for r in data.values()):
        raise ValueError('Review failed release checks')
    study=data['study']
    lines=['# Svcguard AArch64 results','',
           'The 1,000 ms fixed watchdog met the two-second p95 target for a blocked reader. '
           'Adaptive recovery was faster here, with more unnecessary restarts during healthy bursts. '
           'Keep fixed as the reference default for this workload.','',
           '![Recovery and false restarts](recovery.svg)','',
           '## Recovery and healthy slowdowns','',
           'Each row covers 30 seeds per profile. Recovery is measured in milliseconds from injection to a verified replacement reading. '
           'Burst counts include repeat restarts of the same worker. Steady workers had zero watchdog restarts.','',
           '| T (ms) | Policy | Crash p95 | Blocked median | Blocked p95 | Forced p95 | Burst restarts | Burst worker-hours |',
           '|---:|---|---:|---:|---:|---:|---:|---:|']
    svg=['<svg xmlns="http://www.w3.org/2000/svg" width="860" height="360" viewBox="0 0 860 360">',
         '<rect width="860" height="360" fill="#f7fafc"/><g font-family="sans-serif" fill="#132d45" font-size="15">']
    def label(x,y,value):
        svg.append(f'<text x="{x}" y="{y}">{value}</text>')
    label(24,36,'Watchdog / T'); label(205,36,'Blocked reader recovery · p95 (ms)'); label(560,36,'Healthy burst restarts · count')
    y=77
    for t in (500,1000,2000):
        for policy in ('fixed','adaptive'):
            g={v['profile']:v for v in study['groups'] if v['timeout_ms']==t and v['policy']==policy}
            b=g['blocked']['recovery_ms']
            burst=g['burst']
            lines.append(f"| {t} | {policy} | {g['crash']['recovery_ms']['p95']:.1f} | {b['median']:.1f} | {b['p95']:.1f} | {g['forced']['recovery_ms']['p95']:.1f} | {burst['false_restarts']} | {burst['healthy_hours']:.4f} |")
            label(24,y,f'{policy.title()} / {t} ms')
            color='#155a85' if policy=='fixed' else '#067769'
            for x,value,scale in [(205,b['p95'],0.11),(560,burst['false_restarts'],7)]:
                w=value*scale
                svg.append(f'<rect x="{x}" y="{y-15}" width="{w}" height="17" rx="3" fill="{color}"/>')
                label(x+w+8,y,round(value))
            y+=41
        y+=9
    svg.append('</g></svg>')
    lines+=['','## Paired differences','',
            'Median adaptive minus fixed recovery in milliseconds, with approximate 95% paired bootstrap intervals. '
            'Negative values favor adaptive. The analysis uses 2,000 resamples and seed 410. Seeds share six-seed batches, so dependence can narrow these intervals. '
            'The p95 is the 29th ordered observation out of 30. Short healthy exposure limits extrapolation.','',
            '| T (ms) | Fault | Pairs | Median difference | 95% interval |','|---:|---|---:|---:|---|']
    for p in study['paired']:
        lo,hi=p['ci95_ms']
        lines.append(f"| {p['timeout_ms']} | {p['profile']} | {p['n']} | {p['median_delta_ms']:.1f} | {lo:.1f} to {hi:.1f} |")
    lines+=['','## Sibling and resources','']
    for key in ('baseline','injection_window'):
        v=study[key]
        lines.append(f"The {key.replace('_',' ')} had {v['failed']} failed PINGs in {v['requests']:,} attempts. Successful p95 was {v['latency_ms']['p95']:.2f} ms.\n")
    lines+=['| Workers | Seconds | First 60 s CPU | Overall CPU | Peak RSS (KiB) | RSS change (KiB) | FDs | Event loss |',
            '|---:|---:|---:|---:|---:|---:|---|---:|']
    for key in ('idle','soak'):
        a=data[key]
        lines.append(f"| {a['workers']} | {a['elapsed_s']:.1f} | {a['first_60s_cpu_pct']:.2f}% | {a['cpu_pct']:.2f}% | {a['peak_rss_kib']} | {a['rss_delta_kib']} | {a['fd_range']} | {a['event_loss']} |")
    lines+=['','CPU is daemon user plus system time as a percentage of one guest CPU. '
            'These are QEMU TCG measurements with two vCPUs and 256 MiB. Host scheduling and overlapping guest runs affect timings. '
            'The resource run aligns eight 250 ms readers. The fault study uses independent phases.','',
            '## Evidence','']
    for mode,path in runs.items():
        lines.append(f'- [{mode.title()}](../results/{path.name}/)')
    for path in sorted((ROOT/'results').glob('phase7-soak-*')):
        if (path/'INCOMPLETE').exists() and (path/'release.json').exists() and read(path/'release.json')==release:
            lines.append(f'- [Incomplete soak](../results/{path.name}/1-stable-soak.log)')
    (ROOT/'docs/recovery.svg').write_text('\n'.join(svg))
    (ROOT/'docs/results.md').write_text('\n'.join(lines)+'\n')


if __name__=='__main__':
    report(Path(sys.argv[1]).resolve())
