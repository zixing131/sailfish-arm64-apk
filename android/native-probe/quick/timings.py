"""Correlate test APK uploads with this SurfaceView's Android presentation timestamps."""
import bisect
import json
import math
import re
import time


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
            'long_gaps': long_gaps,
            'intervals_ms': [(b - a) / 1e6 for a, b in zip(changes, changes[1:])]}


def presentations(raw):
    rows = []
    for line in raw.splitlines():
        fields = line.split()
        if len(fields) == 3 and all(word.isdecimal() for word in fields) and int(fields[0]) != 0:
            rows.append((int(fields[0]), int(fields[1])))
    return rows


def sample(shell, component):
    layers = shell('dumpsys', 'SurfaceFlinger', '--list')
    pattern = re.escape('SurfaceView[' + component + '](BLAST)#') + r'[0-9]+'
    matches = set(re.findall(pattern, layers))
    if len(matches) != 1:
        raise ValueError('expected one live native SurfaceView')
    command = 'dumpsys SurfaceFlinger --latency "' + matches.pop() + '"'
    raw = shell(command)
    rows = presentations(raw)
    # Pending present fences have no timestamp yet. Resolve only the original sample, never drop pending rows.
    for _ in range(3):
        if all(0 < t < 2**62 for _, t in rows):
            break
        time.sleep(.05)
        resolved = dict(presentations(shell(command)))
        rows = [(key, resolved.get(key, value)) for key, value in rows]
    pid = int(shell('pidof', component.split('/')[0]))
    log = shell('logcat', '-d', '--pid=' + str(pid), '-s', 'SailfishQuick')
    touches = re.findall(r'SFOS_DOWN=(\d+)', log)
    if not touches:
        raise ValueError('no input marker; install --device-tests and launch normally')
    draws = [tuple(map(int, row)) for row in re.findall(r'SFOS_DRAW=(\d+) content=(\d+) body=(\d+) center=(\d+)', log)]
    result = measure(rows, draws, int(touches[-1]))
    result['period_ms'] = int(raw.splitlines()[0]) / 1e6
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


if __name__ == '__main__':
    assert presentations('11111111\r\n0\t0\t0\r\n10\t15\t12\r\nOPlusFrameTracker\r\n') == [(10, 15)]
    rows = [(10, 15), (20, 25), (30, 35), (40, 45), (50, 55)]
    draws = [(9, 1, 0, 0), (19, 1, 0, 0), (29, 2, 1, 1), (39, 2, 1, 1), (49, 1, 0, 0)]
    assert measure(rows, draws, 18) == {'presented': 4, 'changed': 2, 'first_ms': 17 / 1e6,
                                       'intervals_ms': [20 / 1e6], 'long_gaps': []}
    late = measure(rows + [(150000060, 150000065), (300000070, 300000075), (400000070, 400000075)],
                   draws + [(150000059, 3, 0, 0), (300000069, 4, 5, 0), (400000069, 5, 6, 1)], 18)
    assert [gap['body_changed'] for gap in late['long_gaps']] == [False, True, True]
    assert [gap['center_changed'] for gap in late['long_gaps']] == [False, False, True]
    assert late['intervals_ms'] == [20 / 1e6, 150000010 / 1e6, 150000010 / 1e6, 100.0]
    assert percentile(range(1, 21), .95) == 19
    for invalid in (rows[1:], rows[:-1] + [(50, 2**63 - 1)], rows[:2] + [(21, 26)] + rows[2:]):
        try:
            measure(invalid, draws, 18)
            raise AssertionError('accepted incomplete timing sample')
        except ValueError:
            pass
