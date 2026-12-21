"""Correlate test APK uploads with this SurfaceView's Android presentation timestamps."""
import argparse
import bisect
import itertools
import json
import math
import re
import time
from pathlib import Path


def percentile(samples, fraction):
    return sorted(samples)[math.ceil(len(samples) * fraction) - 1]


def measure(rows, draws, down):
    # The requested timestamp precedes actual presentation, but follows onDrawFrame. Never reuse a draw.
    if not rows or rows[0][0] >= down or not draws or draws[0][0] >= down:
        raise ValueError('missing pre-gesture reference (frame history or log truncated)')
    stamps = [draw[0] for draw in draws]
    previous = previous_body = previous_center = None
    presented = []
    changes = []
    regions = []
    long_gaps = []
    previous_request = 0
    for request, actual in rows:
        i = bisect.bisect_right(stamps, request) - 1
        if request < down:
            if i >= 0:
                previous = draws[i][1]
        else:
            if previous is None or i < 0 or stamps[i] <= previous_request:
                raise ValueError('unmatched SurfaceView buffer')
            if actual <= 0 or actual >= 2**62 or (presented and actual <= presented[-1]):
                raise ValueError(f'missing or unordered display timestamp: request={request} actual={actual} preceding={presented[-1:]}')
            if stamps[i] >= down:
                presented.append(actual)
                if draws[i][1] != previous:
                    if changes:
                        # Deepest changed region: center, right edge of the body, or status area only.
                        regions.append('C' if draws[i][3] != previous_center else 'R' if draws[i][2] != previous_body else 'S')
                    if changes and actual - changes[-1] >= 100_000_000:
                        long_gaps.append({'start_ms': (changes[-1] - down) / 1e6,
                                          'gap_ms': (actual - changes[-1]) / 1e6,
                                          'body_changed': draws[i][2] != previous_body,
                                          'center_changed': draws[i][3] != previous_center})
                    changes.append(actual)
                    previous_body, previous_center = draws[i][2:]
            previous = draws[i][1]
        previous_request = request
    if len(changes) < 2 or changes[0] < down:
        raise ValueError('not enough distinct frames after input')
    return {'presented': len(presented), 'changed': len(changes), 'first_ms': (changes[0] - down) / 1e6,
            'long_gaps': long_gaps, 'regions': ''.join(regions),
            'intervals_ms': [(b - a) / 1e6 for a, b in zip(changes, changes[1:])]}


def presentations(raw):
    rows = []
    for line in raw.splitlines():
        fields = line.split()
        if len(fields) == 3 and all(word.isdecimal() for word in fields) and int(fields[0]) != 0:
            rows.append((int(fields[0]), int(fields[1])))
    return rows


def surface(shell, component):
    layers = shell('dumpsys', 'SurfaceFlinger', '--list')
    pattern = re.escape('SurfaceView[' + component + '](BLAST)#') + r'[0-9]+'
    matches = set(re.findall(pattern, layers))
    if len(matches) != 1:
        raise ValueError('expected one live native SurfaceView')
    return matches.pop()


def history(shell, layer):
    command = 'dumpsys SurfaceFlinger --latency "' + layer + '"'
    raw = shell(command)
    rows = presentations(raw)
    # Pending present fences have no timestamp yet. Resolve only the original sample, never drop pending rows.
    for _ in range(3):
        if all(0 < t < 2**62 for _, t in rows):
            break
        time.sleep(.05)
        resolved = dict(presentations(shell(command)))
        rows = [(key, resolved.get(key, value)) for key, value in rows]
    if not rows:
        raise ValueError('missing SurfaceView history')
    return rows, int(raw.splitlines()[0]) / 1e6


def swipe_intervals(anchor, rows):
    # The anchor predates the swipe. Its idle time is not a measure of input latency.
    if anchor not in rows:
        raise ValueError('display history changed or wrapped during swipe')
    times = [stamp for _, stamp in rows[rows.index(anchor) + 1:]]
    if len(times) < 2 or any(not 0 < t < 2**62 for t in times) or any(a >= b for a, b in zip(times, times[1:])):
        raise ValueError('incomplete or unordered swipe presentation history')
    return [(b - a) / 1e6 for a, b in zip(times, times[1:])]


def sample(shell, component):
    rows, period = history(shell, surface(shell, component))
    pid = int(shell('pidof', component.split('/')[0]))
    return correlate(shell, pid, rows, period)


def correlate(shell, pid, rows, period, anchor=None):
    log = shell('logcat', '-d', '--pid=' + str(pid), '-s', 'SailfishQuick')
    events = re.findall(r'SFOS_(DOWN|UP)=(\d+)', log)
    if len(events) < 2 or [kind for kind, _ in events[-2:]] != ['DOWN', 'UP']:
        raise ValueError('no complete touch; install --device-tests and launch normally')
    draws = [tuple(map(int, row)) for row in re.findall(r'SFOS_DRAW=(\d+) content=(\d+) body=(\d+) center=(\d+)', log)]
    down, up = (int(t) for _, t in events[-2:])
    if up < down:
        raise ValueError('release precedes touch-down')
    result = measure(rows, draws, down)
    result['release_ms'] = (up - down) / 1e6
    if anchor is not None:
        if anchor[0] >= down or sum(kind == 'DOWN' and int(t) > anchor[0] for kind, t in events) != 1:
            raise ValueError('expected one new touch after the swipe anchor')
        # Keep the untrimmed display history alongside the timing of the actual finger-down event.
        result['first_present_from_down_ms'] = (rows[rows.index(anchor) + 1][1] - down) / 1e6
    result['period_ms'] = period
    return result


def report(results, output):
    output.write_text(json.dumps(results, indent=2) + '\n', encoding='utf-8')
    for stage, runs in results.items():
        frames = [ms for run in runs for ms in run['intervals_ms']]
        first = [run['first_ms'] for run in runs]
        for index, run in enumerate(runs, 1):
            for gap in run['long_gaps']:
                print(f'{stage} run {index}: {gap}')
        print(f'{stage}: runs={len(runs)}, changed={sum(r["changed"] for r in runs)}/{sum(r["presented"] for r in runs)}, '
              f'interval p50/p95/max={percentile(frames, .5):.2f}/{percentile(frames, .95):.2f}/{max(frames):.2f}ms, '
              f'down-to-next-change p50/p95={percentile(first, .5):.2f}/{percentile(first, .95):.2f}ms')


def verify_soak(directory):
    stats = [json.loads(line) for line in (directory / 'soak.jsonl').read_text().splitlines()]
    records = [json.loads(line) for line in (directory / 'swipes.jsonl').read_text().splitlines()]
    if not stats or stats[-1]['seconds'] < 1800 or stats[-1]['swipes'] != len(records) or len(records) < 600:
        raise ValueError('incomplete sustained run')
    raw, changes, first, long_gaps = [], [], [], []
    contact, released, markers = [], [], 0
    for number, record in enumerate(records, 1):
        intervals = record['intervals_ms']
        if record['swipe'] != number or not intervals or not all(math.isfinite(v) and v > 0 for v in intervals):
            raise ValueError('invalid raw swipe history')
        raw.extend(intervals)
        if 'gesture' not in record:
            continue
        gesture = record['gesture']
        if not 2 <= gesture['changed'] == len(gesture['intervals_ms']) + 1 <= gesture['presented'] <= len(intervals) + 1:
            raise ValueError('inconsistent frame count')
        if not math.isfinite(gesture['first_present_from_down_ms']) or not all(v > 0 for v in gesture['intervals_ms']):
            raise ValueError('invalid gesture timeline')
        times = list(itertools.accumulate(intervals, initial=gesture['first_present_from_down_ms']))
        long_gaps.extend((start, start + delta) for start, delta in zip(times, intervals) if delta >= 100)
        # Require each reported content change to match a distinct actual presentation within one microsecond.
        pos = 0
        for change in itertools.accumulate(gesture['intervals_ms'], initial=gesture['first_ms']):
            pos = bisect.bisect_left(times, change - .001, pos)
            if not math.isfinite(change) or change < 0 or pos >= len(times) or abs(change - times[pos]) > .001:
                raise ValueError('change without a matching display timestamp')
            pos += 1
        if 'release_ms' in gesture or 'regions' in gesture:
            up = gesture.get('release_ms', 0)
            regions = gesture.get('regions', '')
            if not 0 < up < times[-1] or len(regions) != len(gesture['intervals_ms']) or set(regions) - set('CRS'):
                raise ValueError('inconsistent release or region markers')
            markers += 1
            start = gesture['first_ms']
            for interval, region in zip(gesture['intervals_ms'], regions):
                (contact if start < up else released).append((interval, region))
                start += interval
        changes.extend(gesture['intervals_ms'])
        first.append(gesture['first_ms'])
    print(f'{len(records)} swipes, {len(raw)} raw intervals, max={max(raw):.3f}ms, >=100ms={sum(t >= 100 for t in raw)}')
    if not first:
        print('No touch markers: cannot attribute raw intervals to a gesture')
        return
    if len(first) != len(records):
        raise ValueError('missing gesture traces')
    crossing = [end for begin, end in long_gaps if begin < 0 <= end]
    print(f'{len(crossing)} raw gaps >=100ms spanning touch-down, latest end={max(crossing, default=0):.3f}ms')
    for name, values in (('changed intervals', changes), ('first responses', first)):
        print(f'{len(values)} {name}, p95/max={percentile(values, .95):.3f}/{max(values):.3f}ms, '
              f'>=100ms={sum(t >= 100 for t in values)}')
    if markers:
        if markers != len(records):
            raise ValueError('missing release markers')
        for phase, samples in (('before release', contact), ('after release', released)):
            values = [v for v, _ in samples]
            if not values:
                raise ValueError('missing swipe phase')
            slow = [region for v, region in samples if v >= 45]
            print(f'{len(values)} intervals starting {phase}, p95/max={percentile(values, .95):.3f}/{max(values):.3f}ms, '
                  f'>=45ms C/R/S={slow.count("C")}/{slow.count("R")}/{slow.count("S")}')
    if max(first) >= 100 or max(changes) >= 100 or any(begin >= 0 for begin, end in long_gaps):
        raise ValueError('100ms threshold reached after touch-down')


if __name__ == '__main__':
    assert presentations('11111111\r\n0\t0\t0\r\n10\t15\t12\r\nOPlusFrameTracker\r\n') == [(10, 15)]
    rows = [(10, 15), (20, 25), (30, 35), (40, 45), (50, 55)]
    draws = [(9, 1, 0, 0), (19, 1, 0, 0), (29, 2, 1, 1), (39, 2, 1, 1), (49, 1, 0, 0)]
    assert measure(rows, draws, 18) == {'presented': 4, 'changed': 2, 'first_ms': 17 / 1e6,
                                       'intervals_ms': [20 / 1e6], 'long_gaps': [], 'regions': 'C'}
    late = measure(rows + [(150000060, 150000065), (300000070, 300000075), (400000070, 400000075)],
                   draws + [(150000059, 3, 0, 0), (300000069, 4, 5, 0), (400000069, 5, 6, 1)], 18)
    assert late['regions'] == 'CSRC'
    assert [gap['body_changed'] for gap in late['long_gaps']] == [False, True, True]
    assert [gap['center_changed'] for gap in late['long_gaps']] == [False, False, True]
    assert late['intervals_ms'] == [20 / 1e6, 150000010 / 1e6, 150000010 / 1e6, 100.0]
    assert percentile(range(1, 21), .95) == 19
    log = 'SFOS_DOWN=28\nSFOS_UP=43\n' + '\n'.join(f'SFOS_DRAW={t} content={c} body={b} center={m}' for t, c, b, m in draws)
    event = correlate(lambda *args: log, 1, rows, 10, rows[0])
    assert event['release_ms'] == 15 / 1e6
    for invalid in (log.replace('SFOS_UP=43', ''), log.replace('SFOS_UP=43', 'SFOS_UP=27')):
        try:
            correlate(lambda *args: invalid, 1, rows, 10, rows[0])
            raise AssertionError('accepted missing or inverted release')
        except ValueError:
            pass
    assert event['first_present_from_down_ms'] == -3 / 1e6 and event['first_ms'] == 7 / 1e6
    try:
        correlate(lambda *args: 'SFOS_DOWN=12\n' + log, 1, rows, 10, rows[0])
        raise AssertionError('accepted additional gesture')
    except ValueError:
        pass
    assert swipe_intervals(rows[2], rows + [(150000060, 150000065)]) == [10 / 1e6, 150000010 / 1e6]
    for invalid in (rows[1:], rows[:2], rows[:-1] + [(50, 2**63 - 1)], rows[:-1] + [(50, 45)]):
        try:
            swipe_intervals(rows[0], invalid)
            raise AssertionError('accepted truncated or invalid swipe history')
        except ValueError:
            pass
    for invalid in (rows[1:], rows[:-1] + [(50, 2**63 - 1)], rows[:2] + [(21, 26)] + rows[2:]):
        try:
            measure(invalid, draws, 18)
            raise AssertionError('accepted incomplete timing sample')
        except ValueError:
            pass
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--verify-soak', type=Path, help='Check recorded frame times against the original presentations')
    args = parser.parse_args()
    if args.verify_soak:
        verify_soak(args.verify_soak)
