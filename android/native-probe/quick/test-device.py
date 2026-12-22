#!/usr/bin/env python3
"""Repeat real native desktop gestures on the calibrated 1216x2640 test phone after first-run setup."""
import argparse
import io
import json
import re
import subprocess
import time
from pathlib import Path

from PIL import Image

# Never drive the personal desktop, even if a test package is absent.
APP = 'org.sailfishos.nativechecks'
COMPONENT = APP + '/org.sailfishos.nativequick.QuickActivity'
BINARIES = {'components': 'silicacomponentgallery-qt5', 'tutorial': 'sailfish-tutorial', 'store': 'store-client show',
            'phone': 'voicecall-ui', 'messages': 'jolla-messages', 'browser': 'sailfish-browser'}


def count(image, box, condition):
    colors = image.crop(box).getcolors(image.width * image.height)
    return sum(n for n, color in colors if condition(*color))


def launcher_icons(drawer, top=0, bottom=2640):
    def blue(r, g, b):
        return r < 60 and g > 130 and b > 200

    # New installs and upgraded launchers can order the same icons differently.
    colors = {
        'camera': (lambda r, g, b: r < 54 and g < 105 and b > 117, 300),
        'clock': (lambda r, g, b: min(r, g) > 221 and 140 < b < 215, 1400),
        'gallery': (lambda r, g, b: r > 190 and 35 < g < 108 and b < 106, 1200),
        'contacts': (lambda r, g, b: r > 180 and g < 65 and 40 < b < 110, 2500),
        'settings': (lambda r, g, b: r > 220 and 116 < g < 218 and b < 88, 1600),
        'store': (lambda r, g, b: 60 <= r < 95 and 165 < g < 235 and b > 235, 2000),
        'phone': (lambda r, g, b: r < 80 and g > 130 and b < 125, 2200),
        'messages': (lambda r, g, b: 110 < r < 165 and g > 220 and b > 210, 1150),
        'browser': (blue, 1250),
        'tutorial': (blue, 1800),
        'components': (lambda r, g, b: 80 < r < 165 and r - 25 < g < r - 4 and b > g and abs(b - r) < 13, 1200),
    }
    icons = {}
    # Lipstick fits six rows with both insets, seven with either one or neither.
    centers = (54, 172, 290) if bottom - top == 2393 else (47, 148, 249)
    for center in centers:
        y = round((top + center * (bottom - top) / 720) * drawer.height / 2640)
        for x in (59, 163, 267, 371):
            box = (x - 35, y - 35, x + 35, y + 35)
            for name, (color, minimum) in colors.items():
                if count(drawer, box, color) * 65**2 <= minimum * 60**2:
                    continue
                if name in ('browser', 'tutorial'):
                    white = count(drawer, box, lambda r, g, b: min(r, g, b) > 215)
                    globe = white > 600 and white * 3 > count(drawer, box, blue)
                    if globe != (name == 'browser'):
                        continue
                if name == 'settings' and count(drawer, box, lambda r, g, b: r > 236 and g > 225 and 164 < b < 211) < 500:
                    continue
                if name in icons or (x, y) in icons.values():
                    raise AssertionError(f'ambiguous launcher icon: {name}')
                icons[name] = (x, y)
    if icons.keys() != colors.keys():
        raise AssertionError(f'missing launcher icons: {sorted(colors.keys() - icons.keys())}')
    return icons


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('serial')
    parser.add_argument('output', type=Path)
    parser.add_argument('--timings', action='store_true', help='Measure changed frames with the device-test APK and SurfaceFlinger')
    parser.add_argument('--soak', action='store_true', help='Scroll Settings for 30 minutes with per-swipe presentation checks')
    parser.add_argument('--mixed', action='store_true', help='Time all eleven apps, keyboard and covers; combine with --soak to repeat for at least 30 minutes')
    args = parser.parse_args()
    if args.mixed:
        args.timings = True
    args.output.mkdir(parents=True, exist_ok=False)

    def adb(*command):
        return subprocess.check_output(['adb', '-s', args.serial, *command], timeout=15)

    def shell(*command):
        return adb('shell', *command).decode(errors='replace')

    def activity(expected):
        state = shell('dumpsys window | grep mCurrentFocus; dumpsys power | grep -E "mWakefulness=|lastUserActivityTime="')
        stamp = re.search(r'lastUserActivityTime=(\d+) \((\d+) ms ago\)', state)
        if 'mWakefulness=Awake' not in state or not stamp or not re.search(r'mCurrentFocus=.*' + re.escape(expected), state):
            raise RuntimeError('unexpected foreground or locked display')
        return tuple(map(int, stamp.groups()))

    def check_focus():
        if activity(COMPONENT)[0] != anchor:
            raise RuntimeError('unexpected user activity, stopping before next input')

    def gesture(*command):
        nonlocal anchor
        check_focus()
        if command[0] == 'tap':
            # Match the 55 ms instrumented press; zero-length adb taps sometimes never reach the View.
            _, x, y = command
            command = ('swipe', x, y, x, y, 55)
        shell('input', *map(str, command))
        if command[0] != 'keyevent':
            anchor, age = activity(COMPONENT)
            if age > 1400:
                raise RuntimeError('Android did not confirm the test input')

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
        image = Image.open(io.BytesIO(adb('exec-out', 'screencap', '-p'))).convert('RGB')
        check_focus()
        if image.size != (1216, 2640):
            raise ValueError('unrecognized display geometry')
        if top or bottom != image.height:
            image.paste('black', (0, 0, image.width, top))
            image.paste('black', (0, bottom, image.width, image.height))
        image.thumbnail((430, 940))
        if stage is not None:
            image.save(args.output / f'{iteration}-{stage}.png')
        return image

    def processes():
        import soak
        rows = {int(line.split()[0]): line for line in shell('ps', '-A', '-o', 'PID,PPID,ARGS').splitlines()
                if f'/{APP}/' in line and ' --inhibit-cache ' in line}
        return [rows[pid] for pid in soak.leaders(shell, rows)]

    def action(name, delay, *command, save=None, image=True):
        timed = tracing or (args.timings and save in measured)
        if timed:
            before, _ = timings.history(shell, layer)
        gesture(*command)
        time.sleep(delay)
        if timed:
            check_focus()
            after, period = timings.history(shell, layer)
            single = name.startswith('key-')
            raw = timings.swipe_intervals(before[-1], after, discrete=single)
            event = timings.correlate(shell, pid, after, period, before[-1], discrete=single)
            if tracing:
                record = dict(session=iteration, lap=lap, name=name, intervals_ms=raw, gesture=event, apps=11)
                with (args.output / 'actions.jsonl').open('a', encoding='utf-8') as output:
                    print(json.dumps(record), file=output)
            else:
                measured[save].append(dict(event, display_intervals_ms=raw))
                # Keep completed windows even if the phone leaves the test during a later lap.
                pending = args.output / 'timings.tmp'
                pending.write_text(json.dumps(measured, indent=2) + '\n', encoding='utf-8')
                pending.replace(args.output / 'timings.json')
        if image:
            return capture(save, 0)

    def open_app(drawer, app, stage=None):
        x, y = launcher_icons(drawer, top, bottom)[app]
        image = action('open-' + app, 2.5, 'tap', round(x * 1216 / drawer.width), round(y * 2640 / drawer.height),
                       save=None if app == 'contacts' or tracing else stage or app)
        assert sum(row.endswith('/' + BINARIES.get(app, 'jolla-' + app)) for row in processes()) == 1, f'{app} did not start exactly once'
        return image

    def ty(y, dy):
        return y + round(dy * 934 / 2640)

    def shift(box, dy):
        d = round(dy * 934 / 2640)
        return (box[0], box[1] + d, box[2], box[3] + d)

    def check_keyboard(people):
        dt = top - 135
        db = bottom - 2528
        empty = lambda im: count(im, shift((88, 305, 350, 375), dt), lambda r, g, b: 25 < r < 160 and g > 120 and b > 140) > 1400
        assert empty(people), 'use an empty private People database'
        menu = action('people-menu', 1.5, 'swipe', 594, 784 + dt, 595, 1612 + dt, 700)
        assert count(menu, shift((116, 115, 316, 213), dt), white) > 350, 'Add contact menu missing'
        editor = action('people-editor', 2, 'tap', 605, 430 + dt)
        assert count(editor, shift((15, 600, 415, 878), db), white) > 1600, 'Jolla keyboard missing'
        assert count(editor, shift((8, 73, 145, 131), dt), white) > 220 and count(editor, shift((289, 75, 408, 137), dt), white) < 50
        for i, (x, y) in enumerate(((545, 1864 + db), (304, 1864 + db), (243, 2071 + db), (545, 1864 + db))):  # Test
            action('key-' + str(i), .25, 'tap', x, y, image=False)
        typed = capture(None, .35)
        ink = lambda r, g, b: r > 70 and g > 155 and b > 170
        assert count(typed, shift((289, 75, 408, 137), dt), white) > 220 and count(typed, shift((208, 162, 216, 197), dt), ink) > 40
        erased = action('key-erase', .7, 'tap', 1124, 2266 + db)
        assert count(erased, shift((160, 162, 202, 197), dt), ink) > 170 and count(erased, shift((208, 162, 216, 197), dt), ink) < 8
        assert count(erased, shift((8, 73, 145, 131), dt), white) > 220, 'Cancel missing'
        assert empty(action('people-cancel', 1.5, 'tap', 158, 273 + dt)), 'contact editor did not cancel cleanly'

    pink = lambda r, g, b: r > 190 and b > 85 and g < 95
    white = lambda r, g, b: min(r, g, b) > 222
    blue = lambda r, g, b: r < 46 and 20 < g < 82 and 35 < b < 106 and b > g
    display = (0, 70, 430, 906)

    def check_components(image):
        dt = top - 135
        def controls(page):
            return (count(page, shift((16, 227, 386, 664), dt), white) > 2700
                    and count(page, shift((170, 69, 417, 132), dt), cyan) > 920)

        assert controls(image), 'Components list missing'
        slider = action('slider', 1.25, 'tap', 608, 1534 + dt)
        center, right = shift((197, 239, 233, 276), dt), shift((270, 238, 340, 276), dt)
        assert count(slider, shift((71, 158, 371, 207), dt), cyan) > 640 and count(slider, center, white) > 92
        moved = action('slider-drag', 1.25, 'swipe', 608, 717 + dt, 932, 717 + dt, 500)
        assert count(moved, center, white) < 72 and count(moved, right, white) > 94, 'slider did not move'
        assert controls(action('slider-back', 1.25, 'swipe', 261, 1364, 1017, 1364, 355)), 'component page did not pop'

    cyan = lambda r, g, b: r < 158 and g > 178 and b > 219

    def applications():
        dt = top - 135
        db = bottom - 2528
        apps = ('clock', 'gallery', 'contacts', 'camera', 'components', 'tutorial', 'store', 'phone', 'messages', 'browser', 'settings') if tracing else ('clock', 'gallery', 'contacts', 'settings')
        prompt = lambda r, g, b: 65 < r < 130 and 130 < g < 195 and 160 < b < 220
        for app in apps:
            drawer = action('drawer-' + app, 1.5, 'swipe', 605, 2510, 600, 440, 350, save=None if tracing else 'before-' + app)
            image = open_app(drawer, app, 'switch-' + app)
            if app == 'clock':
                assert count(image, shift((20, 155, 402, 312), dt), cyan) > 3500, 'clock did not render'
                if tracing:
                    watch = action('stopwatch', 1.25, 'tap', 924, 280 + dt)
                    assert count(watch, shift((94, 700, 343, 858), db), white) > 1000, 'stopwatch missing'
                    alarms = action('alarms', 1.25, 'tap', 555, 280 + dt)
                    assert count(alarms, shift((20, 155, 402, 312), dt), cyan) > 3500, 'alarm view missing'
            elif app == 'gallery':
                assert (count(image, shift((105, 295, 210, 415), dt), white) > 850
                        and count(image, shift((210, 295, 420, 415), dt), white) > 620), 'gallery categories missing'
            elif app == 'contacts':
                check_keyboard(image)
            elif app == 'components':
                check_components(image)
            elif app == 'tutorial':
                # The lesson owns edge gestures. Test the lesson separately after all switcher cycles.
                start_ty = round((top + 3 * (bottom - top) // 4) * image.height / 2640)
                assert count(image, (30, 220, 394, 460), white) > 2900 and count(image, (135, start_ty - 36, 296, start_ty + 36), white) > 170
            elif app == 'browser':
                # The isolated session has only the original bookmarks; never enter or follow an address.
                assert count(image, shift((5, 333, 422, 483), dt), white) > 3900, 'browser bookmarks missing'
                assert count(image, shift((10, 135, 335, 227), dt), lambda r, g, b: r < 140 and g > 115 and b > 150) > 900, 'browser address field missing'
            elif app == 'phone':
                assert count(image, shift((14, 153, 422, 263), dt), cyan) > 1600, 'phone transport warning missing'
                assert count(image, shift((140, 398, 290, 582), dt), lambda r, g, b: r < 24 and g < 50 and b < 68) > 27300, 'call history still loading'
            elif app == 'messages':
                assert count(image, shift((14, 191, 405, 503), dt), prompt) > 10500, 'message account prompt missing'
                assert count(image, shift((140, 398, 290, 582), dt), prompt) > 1100, 'message prompt incomplete'
            elif app == 'store':
                assert count(image, shift((231, 71, 420, 135), dt), cyan) > 650, 'store title missing'
                assert count(image, shift((68, 282, 363, 398), dt), prompt) > 2000, 'store account prompt missing'
                assert count(image, shift((160, 839, 272, 892), db), white) > 180, 'store retry missing'
            elif app == 'camera':
                # Only switch modes on the permission-blocked instrumentation build. Never press the shutter.
                assert 'SFOS_CAMERA_TEST_BLOCKED' in shell('logcat', '-d', '--pid=' + str(pid), '-s', 'SailfishQuick')
                center = round((bottom - 385) * image.height / 2640)
                box = (176, center - 39, 253, center + 39)
                red = lambda r, g, b: r > 180 and g < 65 and b < 65
                assert count(image, box, white) > 1000 and count(image, box, red) < 100, 'photo controls missing'
                movie = action('video-mode', 1.25, 'tap', 219, bottom - 295)
                assert count(movie, box, red) > 1650 and count(movie, box, white) > 1100, 'video switch failed'
                still = action('photo-mode', 1.25, 'tap', 219, bottom - 488)
                assert count(still, box, white) > 1000 and count(still, box, red) < 100, 'photo switch failed'
            else:
                assert count(image, display, blue) > 190000 and count(image, display, white) > 1200, 'wrong app reactivated'
            home = action('cover-' + app, 1.5, 'swipe', 1203, 1372, 188, 1372, 395, image=tracing)
            if tracing:
                assert count(home, display, pink) > 12000 and soak.difference(image, home) > 12000, 'cover did not render'
        active = processes()
        assert original in active, 'Settings was restarted instead of reactivated'
        for app in apps:
            assert sum(row.endswith('/' + BINARIES.get(app, 'jolla-' + app)) for row in active) == 1, f'{app} not retained'
        assert sum('/maliit-server -override-address unix:path=' in row for row in active) == 1, 'missing or duplicate keyboard'
        gallery = next(row.split()[0] for row in active if row.endswith('/jolla-gallery'))
        assert [row.split()[1] for row in active if row.endswith('/pictures')] == [gallery], 'missing or detached picture index'

    if not shell('pm', 'path', APP).startswith('package:'):
        raise RuntimeError('install the isolated --test-profile or --device-tests package')
    tracing = False
    for iteration in range(1, 6):
        if processes():
            raise RuntimeError('close the current session before running this test')
        anchor, age = activity('com.android.launcher/')
        if age < 10000:
            time.sleep((10500 - age) / 1000)
            if activity('com.android.launcher/')[0] != anchor:
                raise RuntimeError('launcher is in use')
        start = time.monotonic()
        launch = shell('am', 'start', '-W', '-n', COMPONENT)
        if 'Status: ok' not in launch or COMPONENT not in launch:
            raise RuntimeError('Android did not confirm starting the isolated desktop')
        time.sleep(4)
        check_focus()
        pid = int(shell('pidof', APP))
        geometry = re.findall(r'SFOS_BOUNDS=\[0,(\d+)\]\[1216,(\d+)\]',
                              shell('logcat', '-d', '--pid=' + str(pid), '-s', 'SailfishQuick'))
        if not geometry:
            raise RuntimeError('no native desktop bounds')
        top, bottom = map(int, geometry[-1])
        if top not in (0, 135) or bottom not in (2528, 2640):
            raise RuntimeError('unrecognized display insets')
        display = (0, ty(70, top - 135), 430, min(934, ty(906, bottom - 2528)))
        lock = capture('lock', 0)
        assert count(lock, shift((30, 150, 398, 325), top - 135), white) > 3600, 'lock screen clock missing'
        assert any('/lipstick --wayland-socket-name sfos-desktop' in row for row in processes())
        if args.timings:
            layer = timings.surface(shell, COMPONENT)
        home = action('home', 1.5, 'swipe', 1050, 1250, 97, 1250, 360, save='home')
        assert count(home, display, pink) > 30000, 'unlock did not expose home'
        drawer = action('drawer', 1.5, 'swipe', 605, 2510, 600, 440, 350, save='drawer')
        settings = open_app(drawer, 'settings')
        assert count(settings, display, blue) > 190000 and count(settings, display, white) > 1200, 'Settings did not render'
        if args.timings:
            for stage, y0, y1 in (('scroll-up', 1960, 1230), ('scroll-down', 1200, 2050)):
                scrolled = action(stage, .42, 'swipe', 620, y0, 620, y1, 700, save=stage)
                assert soak.difference(settings, scrolled) >= 4000, 'Settings did not move'
                assert count(scrolled, display, blue) > 190000 and count(scrolled, display, white) > 1200
                settings = scrolled
        if args.soak and not args.mixed and iteration == 5:
            import soak
            soak.run(COMPONENT, shell, gesture, capture, settings, args.output / 'soak.jsonl', args.timings)
        cover = action('cover', 1.5, 'swipe', 1203, 1372, 188, 1372, 395, save='cover')
        assert count(cover, display, pink) > 20000 and count(cover, shift((18, 106, 206, 405), top - 135), blue) > 19000, 'Settings cover missing'
        if iteration == 1 or args.mixed:
            original = next(row for row in processes() if row.endswith('/jolla-settings'))
            tracing = args.mixed
            lap = 1
            applications()
            print('clock, gallery, picture index, People, keyboard and settings reactivation: OK', flush=True)
            if tracing and args.soak and iteration == 5:
                baseline, initial = soak.sample(APP, shell, expected=26)
                begin = time.monotonic()
                with (args.output / 'mixed.jsonl').open('x', encoding='utf-8') as log:
                    print(json.dumps(dict(seconds=0, lap=lap, cpu_seconds=0, **initial)), file=log, flush=True)
                    while time.monotonic() - begin < 1800 or lap < 21:
                        lap += 1
                        applications()
                        cpu, stats = soak.sample(APP, shell, expected=26)
                        assert cpu.keys() == baseline.keys(), 'mixed session process set changed'
                        record = dict(seconds=round(time.monotonic() - begin, 2), lap=lap,
                                      cpu_seconds=sum(cpu.values()) - sum(baseline.values()), **stats)
                        print(json.dumps(record), file=log, flush=True)
                        print(record, flush=True)
                    assert lap >= 21, 'fewer than 20 mixed application cycles in 30 minutes'
            if tracing:
                drawer = action('lesson-drawer', 1.5, 'swipe', 605, 2510, 600, 440, 350)
                welcome = open_app(drawer, 'tutorial')
                start_ty = round((top + 3 * (bottom - top) // 4) * welcome.height / 2640)
                assert count(welcome, (30, 220, 394, 460), white) > 2900 and count(welcome, (135, start_ty - 36, 296, start_ty + 36), white) > 170
                lesson = action('lesson-start', 1.32, 'tap', 606, top + 3 * (bottom - top) // 4)
                assert count(lesson, (135, start_ty - 36, 296, start_ty + 36), white) < 80
                assert count(lesson, shift((0, 655, 430, 904), bottom - 2528), lambda r, g, b: r < 150 and g > 135 and b > 100) > 6000
                print('Components slider, tutorial, signed-out Store, Phone, Messages, Browser and eleven retained apps: OK', flush=True)
            tracing = False
        print(f'{iteration}/5 lock, home, drawer, settings, cover: OK; {time.monotonic() - start:.1f}s including waits', flush=True)
        gesture('keyevent', '4')
        time.sleep(3)
        assert not processes(), 'native children survived exit'
    if args.timings:
        timings.report(measured)
        if args.mixed:
            timings.verify_mixed(args.output)
        else:
            timings.verify_desktop(measured)


if __name__ == '__main__':
    if not __debug__:
        raise RuntimeError('run with assertions enabled')
    main()
