"""Bounded scrolling test for the calibrated native Settings screen. No taps or system settings changes."""
import json
import re
import time

from PIL import ImageChops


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


def sample(app, shell):
    cpu = processes(app, shell('ps', '-A', '-o', 'PID,TIME,ARGS'))
    if len(cpu) != 9:
        raise RuntimeError('expected Android activity, six desktop children, keyboard and Settings')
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


def run(app, shell, gesture, capture, initial, output):
    baseline, first = sample(app, shell)
    previous = initial
    start = last = time.monotonic()
    total = 0
    peak = first['pss_kib']
    with output.open('x', encoding='utf-8') as log:
        print(json.dumps(dict(seconds=0, swipes=0, cpu_seconds=0, **first)), file=log, flush=True)
        while True:
            for y0, y1 in ((1960, 1230), (1200, 2050)):
                gesture('swipe', 620, y0, 620, y1, 700)
                image = capture(None, .42)
                total += 1
                if difference(previous, image) < 4000 or sum(image.crop((0, 153, 426, 900)).convert('L').histogram()[180:]) < 900:
                    raise AssertionError(f'blank or unresponsive Settings after swipe {total}')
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
                return


if __name__ == '__main__':
    assert processes('app', '123 00:11:31 app\n124 01:00:03 ld --inhibit-cache /data/app/cache/quick\n125 00:00:06 other') == {123: 691, 124: 3603}
