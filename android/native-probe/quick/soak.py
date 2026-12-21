"""Bounded scrolling test for the calibrated native Settings screen. No taps or system settings changes."""
import json
import re
import time

from PIL import ImageChops
import timings


def processes(app, listing):
    cpu = {}
    for line in listing.splitlines():
        row = line.split(None, 2)
        if len(row) != 3 or not row[0].isdigit():
            continue
        pid, elapsed, command = row
        if command == app or (f'/{app}/' in command and ' --inhibit-cache ' in command):
            hours, minutes, seconds = map(int, elapsed.split(':'))
            cpu[int(pid)] = hours * 3600 + minutes * 60 + seconds
    return cpu


def leaders(shell, ids):
    # This phone's ps -A sometimes lists a Qt worker thread as another process with identical argv.
    if not ids:
        return set()
    paths = [f'/proc/{int(pid)}/status' for pid in ids]
    status = shell('grep', '-H', '^Tgid:', *paths)
    groups = {int(pid): int(group) for pid, group in re.findall(r'^/proc/(\d+)/status:Tgid:\s+(\d+)\r?$', status, re.M)}
    if set(groups) != set(ids) or any(groups.get(group) != group for group in groups.values()):
        raise ValueError('missing session leader or incomplete process snapshot')
    return set(groups.values())


def sample(app, shell, expected=15):
    cpu = processes(app, shell('ps', '-A', '-o', 'PID,TIME,ARGS'))
    cpu = {pid: cpu[pid] for pid in leaders(shell, cpu)}
    if len(cpu) != expected:
        raise RuntimeError(f'expected {expected} session processes, got {len(cpu)}')
    pss = 0
    for pid in cpu:
        info = shell('dumpsys', 'meminfo', str(pid))
        pss += int(re.search(r'TOTAL PSS:\s+(\d+)', info)[1])
    battery = shell('dumpsys', 'battery')
    level = int(re.search(r'level:\s+(\d+)', battery)[1])
    temperature = int(re.search(r'temperature:\s+(\d+)', battery)[1]) / 10
    plugged = bool(re.search(r'powered:\s+true', battery))
    thermal = int(re.search(r'Thermal Status:\s+(\d+)', shell('dumpsys', 'thermalservice'))[1])
    if temperature >= 43 or thermal >= 3 or (level < 20 and not plugged):
        raise RuntimeError(f'stopping at battery {level}%, {temperature} C, thermal status {thermal}')
    return cpu, dict(pss_kib=pss, battery=level, powered=plugged, battery_c=temperature, thermal=thermal)


def difference(before, after):
    # Ignore status and navigation bars. Require more than a scroll indicator to have changed.
    region = (0, 153, 426, 900)
    return sum(ImageChops.difference(before.crop(region), after.crop(region)).convert('L').histogram()[32:])


def run(component, shell, gesture, capture, initial, output, trace):
    app = component.split('/')[0]
    pid = int(shell('pidof', app))
    layer = timings.surface(shell, component)
    baseline, first = sample(app, shell)
    previous = initial
    start = last = time.monotonic()
    total = 0
    peak = first['pss_kib']
    intervals, changes, first_response = [], [], []
    with output.open('x', encoding='utf-8') as log, output.with_name('swipes.jsonl').open('x', encoding='utf-8') as swipes:
        print(json.dumps(dict(seconds=0, swipes=0, cpu_seconds=0, **first)), file=log, flush=True)
        while True:
            for y0, y1 in ((1960, 1230), (1200, 2050)):
                before, _ = timings.history(shell, layer)
                gesture('swipe', 620, y0, 620, y1, 700)
                time.sleep(.42)
                after, period = timings.history(shell, layer)
                sample_ms = timings.swipe_intervals(before[-1], after)
                record = dict(swipe=total + 1, period_ms=period, intervals_ms=sample_ms)
                if trace:
                    event = timings.correlate(shell, pid, after, period, before[-1])
                    record['gesture'] = event
                    changes.extend(event['intervals_ms'])
                    first_response.append(event['first_ms'])
                image = capture(None, 0)
                total += 1
                if difference(previous, image) < 4000 or sum(image.crop((0, 153, 426, 900)).convert('L').histogram()[180:]) < 900:
                    raise AssertionError(f'blank or unresponsive Settings after swipe {total}')
                intervals.extend(sample_ms)
                print(json.dumps(record), file=swipes, flush=True)
                previous = image
            now = time.monotonic()
            if now - last >= 60 or now - start >= 1800:
                cpu, stats = sample(app, shell)
                if cpu.keys() != baseline.keys():
                    raise AssertionError('session process set changed during the test')
                used = sum(cpu.values()) - sum(baseline.values())
                peak = max(peak, stats['pss_kib'])
                record = dict(seconds=round(now - start, 2), swipes=total, cpu_seconds=used, **stats)
                print(json.dumps(record), file=log, flush=True)
                print(record, flush=True)
                last = now
            if now - start >= 1800:
                if total < 600:
                    raise AssertionError('fewer than 600 verified swipes in 30 minutes')
                print(f'30-minute scroll: {total} verified swipes, sampled peak PSS {peak} KiB, CPU {used}s', flush=True)
                print(f'{len(intervals)} presentation intervals, p95/max={timings.percentile(intervals, .95):.2f}/{max(intervals):.2f}ms, '
                      f'>=100ms: {sum(t >= 100 for t in intervals)}', flush=True)
                if trace:
                    for metric, samples in (('changed frames', changes), ('touch to first change', first_response)):
                        print(f'{len(samples)} {metric}, p95/max={timings.percentile(samples, .95):.2f}/{max(samples):.2f}ms, '
                              f'>=100ms: {sum(t >= 100 for t in samples)}', flush=True)
                return


if __name__ == '__main__':
    status = '/proc/8341/status:Tgid:\t8341\n/proc/8350/status:Tgid:\t8341\n'
    assert leaders(lambda *args: status, [8341, 8350]) == {8341}
    assert leaders(lambda *args: status.replace('\n', '\r\n'), [8341, 8350]) == {8341}
    assert leaders(lambda *args: status.replace('8350/status:Tgid:\t8341', '8350/status:Tgid:\t8350'), [8341, 8350]) == {8341, 8350}
    for partial in (status.splitlines()[0], status.splitlines()[1], status.replace('8341/status:Tgid:\t8341', '8341/status:Tgid:\t9999')):
        try:
            leaders(lambda *args: partial, [8341, 8350])
            raise AssertionError('accepted missing session leader')
        except ValueError:
            pass
    assert processes('app', '123 00:11:31 app\n124 01:00:03 ld --inhibit-cache /data/app/cache/quick\n125 00:00:06 other') == {123: 691, 124: 3603}
