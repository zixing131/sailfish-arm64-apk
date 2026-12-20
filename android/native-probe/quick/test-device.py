#!/usr/bin/env python3
"""Repeat real native desktop gestures on the calibrated 1216x2640 test phone after first-run setup."""
import argparse
import io
import re
import subprocess
import time
from pathlib import Path

from PIL import Image

APP = 'org.sailfishos.nativedesktop'
COMPONENT = APP + '/org.sailfishos.nativequick.QuickActivity'


def count(image, box, condition):
    colors = image.crop(box).getcolors(image.width * image.height)
    return sum(n for n, color in colors if condition(*color))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial')
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)

    def adb(*command):
        return subprocess.check_output(['adb', '-s', args.serial, *command], timeout=15)

    def shell(*command):
        return adb('shell', *command).decode(errors='replace')

    def check_focus():
        if not re.search(r'mCurrentFocus=.*' + re.escape(COMPONENT), shell('dumpsys', 'window')):
            raise RuntimeError('native activity lost focus, stopping before next input')

    def gesture(*command):
        check_focus()
        shell('input', *map(str, command))

    def capture(stage, delay):
        time.sleep(delay)
        check_focus()
        image = Image.open(io.BytesIO(adb('exec-out', 'screencap', '-p'))).convert('RGB')
        check_focus()
        if image.size != (1216, 2640):
            raise ValueError('unrecognized display geometry')
        image.thumbnail((430, 940))
        image.save(args.output / f'{iteration}-{stage}.png')
        return image

    def processes():
        return [line for line in shell('ps', '-A', '-o', 'PID,PPID,ARGS').splitlines()
                if f'/{APP}/' in line and ' --inhibit-cache ' in line]

    pink = lambda r, g, b: r > 190 and b > 85 and g < 95
    white = lambda r, g, b: min(r, g, b) > 222
    blue = lambda r, g, b: r < 46 and 20 < g < 82 and 35 < b < 106 and b > g
    display = (0, 70, 430, 906)
    for iteration in range(1, 6):
        if processes():
            raise RuntimeError('close the current session before running this test')
        start = time.monotonic()
        shell('am', 'start', '-W', '-n', COMPONENT)
        lock = capture('lock', 4)
        assert count(lock, (30, 150, 398, 325), white) > 3600, 'lock screen clock missing'
        assert any('/lipstick --wayland-socket-name sfos-desktop' in row for row in processes())
        gesture('swipe', 1050, 1250, 97, 1250, 360)
        home = capture('home', 1.5)
        assert count(home, display, pink) > 30000, 'unlock did not expose home'
        gesture('swipe', 605, 2510, 600, 440, 350)
        drawer = capture('drawer', 1.5)
        # Locate the one provisioned application by its orange icon, not a blind tap on an arbitrary page.
        points = [(x, y) for y in range(60, 883, 2) for x in range(5, 195, 2)
                  if (lambda r, g, b: r > 220 and 116 < g < 218 and b < 88)(*drawer.getpixel((x, y)))]
        assert len(points) > 110, 'Settings icon missing'
        x, y = (round(sum(axis) / len(points) * 1216 / 430) for axis in zip(*points))
        gesture('tap', x, y)
        settings = capture('settings', 2.5)
        assert sum(row.endswith('/jolla-settings') for row in processes()) == 1, 'Settings did not start exactly once'
        assert count(settings, display, blue) > 190000 and count(settings, display, white) > 1200, 'Settings did not render'
        gesture('swipe', 1203, 1372, 188, 1372, 395)
        cover = capture('cover', 1.5)
        assert count(cover, display, pink) > 20000 and count(cover, (18, 106, 206, 405), blue) > 19000, 'Settings cover missing'
        print(f'{iteration}/5 lock, home, drawer, settings, cover: OK; {time.monotonic() - start:.1f}s including waits', flush=True)
        gesture('keyevent', '4')
        time.sleep(3)
        assert not processes(), 'native children survived exit'


if __name__ == '__main__':
    if not __debug__:
        raise RuntimeError('run with assertions enabled')
    main()
