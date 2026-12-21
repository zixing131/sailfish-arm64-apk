#!/usr/bin/env python3
"""Repeat real native desktop gestures on the calibrated 1216x2640 test phone after first-run setup."""
import argparse
import io
import re
import subprocess
import time
from pathlib import Path

from PIL import Image

# Never drive the personal desktop, even if a test package is absent.
APP = 'org.sailfishos.nativechecks'
COMPONENT = APP + '/org.sailfishos.nativequick.QuickActivity'


def count(image, box, condition):
    colors = image.crop(box).getcolors(image.width * image.height)
    return sum(n for n, color in colors if condition(*color))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial')
    parser.add_argument('output', type=Path)
    parser.add_argument('--timings', action='store_true', help='Measure changed frames with the device-test APK and SurfaceFlinger')
    parser.add_argument('--soak', action='store_true', help='Scroll Settings for 30 minutes with per-swipe presentation checks')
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

    measured = {key: [] for key in ('home', 'drawer', 'settings', 'cover', 'scroll-up', 'scroll-down')}
    if args.timings:
        import soak
        import timings
        if 'nativequick.SessionChecks' not in shell('pm', 'list', 'instrumentation', APP):
            raise RuntimeError('install the --device-tests APK for timing runs')

    if args.soak and not args.timings and 'nativequick.SessionChecks' in shell('pm', 'list', 'instrumentation', APP):
        raise RuntimeError('use --test-profile without instrumentation for the sustained test')

    def capture(stage, delay):
        time.sleep(delay)
        check_focus()
        if args.timings and stage in measured:
            measured[stage].append(timings.sample(shell, COMPONENT))
            check_focus()
        image = Image.open(io.BytesIO(adb('exec-out', 'screencap', '-p'))).convert('RGB')
        check_focus()
        if image.size != (1216, 2640):
            raise ValueError('unrecognized display geometry')
        image.thumbnail((430, 940))
        if stage is not None:
            image.save(args.output / f'{iteration}-{stage}.png')
        return image

    def processes():
        return [line for line in shell('ps', '-A', '-o', 'PID,PPID,ARGS').splitlines()
                if f'/{APP}/' in line and ' --inhibit-cache ' in line]

    def open_app(drawer, app, stage=None):
        # Check the full layout: clock, gallery and settings all contain orange.
        icons = {
            'camera': (63, 114, lambda r, g, b: r < 54 and g < 105 and b > 117, 300),
            'clock': (164, 114, lambda r, g, b: min(r, g) > 221 and 140 < b < 215, 1400),
            'gallery': (266, 114, lambda r, g, b: r > 190 and 35 < g < 108 and b < 106, 1200),
            'contacts': (367, 114, lambda r, g, b: r > 180 and g < 65 and 40 < b < 110, 2500),
            'settings': (63, 255, lambda r, g, b: r > 220 and 116 < g < 218 and b < 88, 1600),
        }
        for name, (x, y, color, minimum) in icons.items():
            assert count(drawer, (x - 35, y - 35, x + 35, y + 35), color) > minimum, f'{name} icon missing'
        x, y = icons[app][:2]
        gesture('tap', round(x * 1216 / drawer.width), round(y * 2640 / drawer.height))
        image = capture(None if app == 'contacts' else stage or app, 2.5)
        assert sum(row.endswith('/jolla-' + app) for row in processes()) == 1, f'{app} did not start exactly once'
        return image

    def check_keyboard(people):
        empty = lambda im: count(im, (88, 305, 350, 375), lambda r, g, b: 25 < r < 160 and g > 120 and b > 140) > 1400
        assert empty(people), 'use an empty private People database'
        gesture('swipe', 594, 784, 595, 1612, 700)
        menu = capture(None, 1.5)
        assert count(menu, (116, 115, 316, 213), white) > 350, 'Add contact menu missing'
        gesture('tap', 605, 430)
        editor = capture(None, 2)
        assert count(editor, (15, 600, 415, 878), white) > 1600, 'Jolla keyboard missing'
        assert count(editor, (8, 73, 145, 131), white) > 220 and count(editor, (289, 75, 408, 137), white) < 50
        for x, y in ((545, 1864), (304, 1864), (243, 2071), (545, 1864)):  # Test
            gesture('tap', x, y)
            time.sleep(.25)
        typed = capture(None, .35)
        ink = lambda r, g, b: r > 70 and g > 155 and b > 170
        assert count(typed, (289, 75, 408, 137), white) > 220 and count(typed, (208, 162, 216, 197), ink) > 40
        gesture('tap', 1124, 2266)  # Backspace
        erased = capture(None, .7)
        assert count(erased, (160, 162, 202, 197), ink) > 170 and count(erased, (208, 162, 216, 197), ink) < 8
        assert count(erased, (8, 73, 145, 131), white) > 220, 'Cancel missing'
        gesture('tap', 158, 273)
        assert empty(capture(None, 1.5)), 'contact editor did not cancel cleanly'

    pink = lambda r, g, b: r > 190 and b > 85 and g < 95
    white = lambda r, g, b: min(r, g, b) > 222
    blue = lambda r, g, b: r < 46 and 20 < g < 82 and 35 < b < 106 and b > g
    display = (0, 70, 430, 906)
    if not shell('pm', 'path', APP).startswith('package:'):
        raise RuntimeError('install the isolated --test-profile or --device-tests package')
    for iteration in range(1, 6):
        if processes():
            raise RuntimeError('close the current session before running this test')
        if not re.search(r'mCurrentFocus=.*com\.android\.launcher/', shell('dumpsys', 'window')):
            raise RuntimeError('the calibrated phone launcher is not in the foreground')
        start = time.monotonic()
        launch = shell('am', 'start', '-W', '-n', COMPONENT)
        if 'Status: ok' not in launch or COMPONENT not in launch:
            raise RuntimeError('Android did not confirm starting the isolated desktop')
        lock = capture('lock', 4)
        assert count(lock, (30, 150, 398, 325), white) > 3600, 'lock screen clock missing'
        assert any('/lipstick --wayland-socket-name sfos-desktop' in row for row in processes())
        gesture('swipe', 1050, 1250, 97, 1250, 360)
        home = capture('home', 1.5)
        assert count(home, display, pink) > 30000, 'unlock did not expose home'
        gesture('swipe', 605, 2510, 600, 440, 350)
        drawer = capture('drawer', 1.5)
        settings = open_app(drawer, 'settings')
        assert count(settings, display, blue) > 190000 and count(settings, display, white) > 1200, 'Settings did not render'
        if args.timings:
            for stage, y0, y1 in (('scroll-up', 1960, 1230), ('scroll-down', 1200, 2050)):
                gesture('swipe', 620, y0, 620, y1, 700)
                scrolled = capture(stage, .42)
                assert soak.difference(settings, scrolled) >= 4000, 'Settings did not move'
                assert count(scrolled, display, blue) > 190000 and count(scrolled, display, white) > 1200
                settings = scrolled
        if args.soak and iteration == 5:
            import soak
            soak.run(COMPONENT, shell, gesture, capture, settings, args.output / 'soak.jsonl', args.timings)
        gesture('swipe', 1203, 1372, 188, 1372, 395)
        cover = capture('cover', 1.5)
        assert count(cover, display, pink) > 20000 and count(cover, (18, 106, 206, 405), blue) > 19000, 'Settings cover missing'
        if iteration == 1:
            original = next(row for row in processes() if row.endswith('/jolla-settings'))
            for app in ('clock', 'gallery', 'contacts', 'settings'):
                gesture('swipe', 605, 2510, 600, 440, 350)
                image = open_app(capture('before-' + app, 1.5), app, 'switch-' + app)
                if app == 'clock':
                    cyan = lambda r, g, b: r < 158 and g > 178 and b > 219
                    assert count(image, (20, 155, 402, 312), cyan) > 3500, 'clock did not render'
                elif app == 'gallery':
                    assert count(image, (120, 295, 245, 415), white) > 1000, 'gallery categories missing'
                elif app == 'contacts':
                    check_keyboard(image)
                else:
                    assert count(image, display, blue) > 190000 and count(image, display, white) > 1200, 'wrong app reactivated'
                gesture('swipe', 1203, 1372, 188, 1372, 395)
                time.sleep(1.5)
            active = processes()
            assert original in active, 'Settings was restarted instead of reactivated'
            for app in ('clock', 'gallery', 'contacts', 'settings'):
                assert sum(row.endswith('/jolla-' + app) for row in active) == 1, f'{app} not retained'
            assert sum('/maliit-server -override-address unix:path=' in row for row in active) == 1, 'missing or duplicate keyboard'
            gallery = next(row.split()[0] for row in active if row.endswith('/jolla-gallery'))
            assert [row.split()[1] for row in active if row.endswith('/pictures')] == [gallery], 'missing or detached picture index'
            print('clock, gallery, picture index, People, keyboard and settings reactivation: OK', flush=True)
        print(f'{iteration}/5 lock, home, drawer, settings, cover: OK; {time.monotonic() - start:.1f}s including waits', flush=True)
        gesture('keyevent', '4')
        time.sleep(3)
        assert not processes(), 'native children survived exit'
    if args.timings:
        timings.report(measured, args.output / 'timings.json')


if __name__ == '__main__':
    if not __debug__:
        raise RuntimeError('run with assertions enabled')
    main()
