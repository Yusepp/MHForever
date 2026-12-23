#!/usr/bin/env python3
"""Summarize frame pacing from a game log.

Reads the per-second `[vk][pace]` lines (MHF_PACE_TRACE=1) and, when present, the per-frame
lines of MHF_PACE_TRACE=2 (`[vk][queue-present]`, `[vk][native-camera]`, `[vk][native-skin]`,
`[vk][native-wait]`). F9 in game writes `[mark] n=<k>`; each mark reports the next seconds.

    python3 scripts/pace_report.py game.log [--mark-seconds 5] [--check]

--check exits 1 when fewer than --min-pairs of the 3D draws are matched between guest frames (object blending),
a skin checkpoint fails, or a validation error (VUID) not in --allow-vuid appears.
"""
import argparse
import collections
import re
import statistics
import sys

FIELD = re.compile(r'(\w+)=([^\s]+)')


def fields(line):
    return dict(FIELD.findall(line))


def pct(values, q):
    if not values:
        return float('nan')
    values = sorted(values)
    return values[min(len(values) - 1, int(q * (len(values) - 1)))]


def summarize(seconds):
    fps = [float(s['queuedFPS']) for s in seconds]
    native = sum(int(s.get('native_camera_presents', 0)) + int(s.get('native_presents', 0)) for s in seconds)
    total = sum(int(s.get('presents', 0)) for s in seconds) or 1
    p50 = [int(s['gap_p50_us']) / 1000 for s in seconds if s.get('gap_p50_us', '0') != '0']
    p95 = [int(s['gap_p95_us']) / 1000 for s in seconds if s.get('gap_p95_us', '0') != '0']
    harmonic = [float(s['harmonic']) for s in seconds if 'harmonic' in s]
    scan95 = [int(s['scanout_p95_us']) / 1000 for s in seconds if s.get('scanouts', '0') != '0']
    content = [int(s['content_spread_us']) / 1000 for s in seconds if s.get('content_spread_us', '0') != '0']
    fallbacks = collections.Counter()
    for s in seconds:
        for reason in s.get('fallbacks', 'none').split(','):
            name, _, count = reason.partition(':')
            if count:
                fallbacks[name] += int(count)
    top = ','.join(f'{k}:{v}' for k, v in fallbacks.most_common(2)) or '-'
    return (f"{len(seconds):>4}s  fps {statistics.median(fps):6.1f} (min {min(fps):5.1f})  "
            f"gap p50 {statistics.median(p50) if p50 else float('nan'):5.2f} p95 {statistics.median(p95) if p95 else float('nan'):5.2f} ms  "
            f"harmonic {statistics.mean(harmonic) if harmonic else 0:4.2f}  native {100 * native / total:5.1f}%  fallback {top}"
            + (f"  scanout p95 {statistics.median(scan95):5.2f} ms" if scan95 else '')
            + (f"  content spread {statistics.median(content):5.2f} ms" if content else ''))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('log')
    ap.add_argument('--mark-seconds', type=int, default=5)
    ap.add_argument('--check', action='store_true')
    ap.add_argument('--allow-vuid', action='append', default=[], help='known validation ID ignored by --check')
    ap.add_argument('--min-pairs', type=float, default=95.0, help='percent of 3D draws --check requires matched')
    opts = ap.parse_args()

    seconds, marks = [], []
    present_us, skin, waits = [], [], collections.Counter()
    scanouts, refresh_ns, display_stage, content_us = [], 0, False, {}
    gpu_us, record_us, vuids = [], [], collections.Counter()
    with open(opts.log, errors='replace') as log:
        for line in log:
            if line.startswith('[vk][pace-config]'):
                refresh_ns = int(fields(line).get('refresh_ns', '0')) or refresh_ns
            if line.startswith('[vk][present-timing] enabled='):
                display_stage = int(fields(line).get('stages', '0'), 16) & 0xC != 0
            if line.startswith('[vk][pace] '):
                seconds.append(fields(line))
            elif line.startswith('[mark] '):
                marks.append((fields(line).get('n', '?'), len(seconds)))
            elif line.startswith('[vk][queue-present]'):
                f = fields(line)
                if 'kind=native' in line:
                    present_us.append(int(f['host_us']))
                if int(f.get('content_us', '0')) and int(f['present_id']):
                    content_us[int(f['present_id'])] = int(f['content_us'])
            elif line.startswith('[vk][scanout]'):
                f = fields(line)
                scanouts.append((int(f['present_id']), int(f['time_ns'])))
            elif line.startswith('[vk][native-skin]'):
                skin.append(fields(line))
            elif line.startswith('[vk][native-camera] '):
                f = fields(line)
                if 'cpu_record_us' in f:
                    record_us.append(int(f['cpu_record_us']))
            elif line.startswith('[vk][native-gpu] '):
                gpu_us.append(float(fields(line)['draw_us']))
            elif line.startswith('[vk][native-wait]'):
                f = fields(line)
                waits[f['reason']] += int(f['wait_us'])
            if 'VUID-' in line:
                for vuid in re.findall(r'VUID-[\w-]+', line):
                    vuids[vuid] += 1

    if not seconds:
        sys.exit('no [vk][pace] lines: run with MHF_PACE_TRACE=1 or 2')
    print(f'{opts.log}')
    print(f'all      {summarize(seconds)}')
    native_seconds = [s for s in seconds if int(s.get('native_camera_presents', 0)) > 0]
    if native_seconds:
        print(f'native   {summarize(native_seconds)}')
    by_area = collections.defaultdict(list)
    for s in native_seconds:
        by_area[s.get('area', '?')].append(s)
    for area, group in sorted(by_area.items(), key=lambda kv: -len(kv[1])):
        print(f'area {area:>4} {summarize(group)}')
    for n, at in marks:
        window = seconds[at:at + opts.mark_seconds]
        if window:
            print(f'mark {n:>4} {summarize(window)}')

    # A palette conflict (another actor sharing the hunter's bone nodes) holds the pose; only mismatches fail.
    held = [s for s in skin if s.get('conflict', '0') == '1']
    failing = [s for s in skin if s.get('mismatches', '0') != '0' or
               (s.get('missing', '0') != '0' and s.get('conflict', '0') != '1')]
    if present_us:
        gaps = [(b - a) / 1000 for a, b in zip(present_us, present_us[1:]) if b - a < 200000]
        print(f'frames   native presents {len(present_us)}  gap p50 {pct(gaps, .5):.2f} p95 {pct(gaps, .95):.2f} '
              f'p99 {pct(gaps, .99):.2f} ms')
    # Only FIRST_PIXEL_OUT / VISIBLE are display times; REQUEST_DEQUEUED (X11) is the hand-off to the compositor.
    if scanouts and display_stage:
        gaps = [(b[1] - a[1]) / 1e6 for a, b in zip(scanouts, scanouts[1:]) if b[0] - a[0] == 1 and a[1] and b[1]]
        period = refresh_ns / 1e6 if refresh_ns else min((g for g in gaps if g > 3.0), default=0.0)
        if period:
            held = collections.Counter(round(g / period) for g in gaps if 0 <= g < 200)
            n = sum(held.values()) or 1
            print('screen   ' + '  '.join(f'{k} refresh {100 * v / n:4.1f}%' for k, v in sorted(held.items()) if k <= 4)
                  + f'  (refresh {period:.2f} ms)')
        # Frame generation: a shown frame's content should advance as much as its time on screen did.
        shown = dict(scanouts)
        steps = [(shown[i + 1] - shown[i]) / 1000 - (content_us[i + 1] - content_us[i])
                 for i in sorted(content_us) if i + 1 in content_us and shown.get(i) and shown.get(i + 1)]
        steps = [d for d in steps if abs(d) < 200000]
        if steps:
            even = sum(abs(d) < 2000 for d in steps)
            print(f'motion   {100 * even / len(steps):5.1f}% of generated-frame steps even (within 2 ms)  '
                  f'held {100 * sum(d >= 2000 for d in steps) / len(steps):4.1f}%  '
                  f'jumped {100 * sum(d <= -2000 for d in steps) / len(steps):4.1f}%')
    elif scanouts:
        print('screen   unavailable: this surface only reports the hand-off to the compositor')
    if gpu_us or record_us:
        print(f'cost     gpu {statistics.median(gpu_us) if gpu_us else 0:.0f} us  '
              f'cpu record {statistics.median(record_us) if record_us else 0:.0f} us')
    if waits:
        print('waits    ' + '  '.join(f'{k} {v / 1e6:.1f}s' for k, v in waits.most_common()))
    if skin:
        print(f'skin     {len(skin) - len(failing)}/{len(skin)} checkpoints'
              + (f'  ({len(held)} held by palette conflict)' if held else ''))
    unlit = sum(int(s.get('unlit_guest', '0')) for s in seconds)
    if any('unlit_guest' in s for s in seconds):
        print(f'unlit    {unlit} guest frames shown without enhanced lighting')
    eligible = sum(int(s.get('pair_eligible', '0')) for s in seconds)
    pairs_low = False
    if eligible:
        matched = sum(int(s.get('pair_matched', '0')) for s in seconds)
        vertex = sum(int(s.get('pair_vertex', '0')) for s in seconds)
        late = sum(int(s.get('pair_late', '0')) for s in seconds)
        print(f'pairs    {100 * matched / eligible:5.1f}% of 3D draws matched ({100 * vertex / eligible:4.1f}% per vertex)'
              f'  {late} scene activations waited for pairing')
        pairs_low = 100 * matched / eligible < opts.min_pairs
    print('vuids    ' + ('  '.join(f'{k} x{v}' for k, v in vuids.most_common()) or 'none'))
    if opts.check and (failing or pairs_low or set(vuids) - set(opts.allow_vuid)):
        sys.exit(1)


if __name__ == '__main__':
    main()
