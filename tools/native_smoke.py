# SPDX-License-Identifier: MIT
"""End-to-end checks of the native engine (--engine native) without a capture card.

Pipes ffmpeg test patterns into Glasir.exe --engine native --input-raw (the
path a card's frames take), drives it over Glasir's IPC pipe (the native
engine answers a part of mpv's protocol: src/native/ipc_server.h) and checks
what it shows. Each check opens a 1280x720 window for a few seconds; nothing
takes the keyboard (keys are sent over IPC), and the window is looked at with
PrintWindow, never a copy of the screen.

    python tools/native_smoke.py                  # all of them
    python tools/native_smoke.py play colours     # some: play, hdr, switch, overlay, colours,
                                                  # seam, order, scaling, framegen

play      NV12, YUY2, UYVY and P010 (SDR) play at the source's rate; clean exit
hdr       P010 HDR10: shown as HDR, the swap chain HDR10 where Windows HDR is on
switch    a P010 pattern that looks SDR, then HDR, then SDR (video.mode = auto),
          then the Picture choices: the picture follows, in one window and one
          swap chain
colours   SDR screenshots of a still pattern in each format against ffmpeg's
          own conversion of the same frame (BT.709 limited)
overlay   the menu (Tab), the HUD (F7), a toast, and a screenshot (s): drawn
          (PrintWindow) and saved; the screenshot's files are removed after
seam      the test stage (GLASIR_NATIVE_TEST_STAGE=1, an enhancer that copies
          the picture and marks its corner green) runs on a still picture
          once: with the menu open (redrawn about 60 times a second) the
          stages do not run again; the mark is in the screenshot
order     a 640x360 capture in a 1280x720 window: the enhancer gets the
          window's size (upscale, enhance: the default) or the capture's
          (enhance_before_upscale), switched while playing
scaling   Lanczos, FSR 1, Sharpen (RCAS) and Supersample (scale_to), switched
          while playing, on a still 640x360 pattern in a 1280x720 window, SDR
          and P010 HDR10: valid pictures, Lanczos as PIL's, each as sharp as
          it should be against bilinear
framegen  fg_interp 2x on a 30 fps source with dedup: about 60 frames shown a
          second, every other one made in between; F8 switches it off and on
          while playing; 3x and 4x (provided as is, not recommended: as many
          as hold, at least 2x); the time between presents; clean exit
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import json
import os
import subprocess
import sys
import tempfile
import time

import numpy as np
from PIL import Image

PIPE = r'\\.\pipe\glasir'
FFMPEG_FORMAT = {'nv12': 'nv12', 'p010': 'p010le', 'yuy2': 'yuyv422', 'uyvy': 'uyvy422'}
APP = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'out', 'Glasir')


class Ipc:
    def __init__(self, timeout=15, process=None):
        deadline = time.time() + timeout
        while True:
            try:
                self.pipe = open(PIPE, 'r+b', buffering=0)
                break
            except OSError:
                if time.time() > deadline or (process and process.poll() is not None):
                    raise
                time.sleep(0.1)
        self.rid = 0
        self.buf = b''

    def __call__(self, *command):
        self.rid += 1
        self.pipe.write((json.dumps({'command': list(command), 'request_id': self.rid}) + '\n').encode())
        while True:
            while b'\n' in self.buf:
                line, self.buf = self.buf.split(b'\n', 1)
                msg = json.loads(line)
                if msg.get('request_id') == self.rid:
                    return msg
            chunk = self.pipe.read(4096)
            if not chunk:
                raise OSError('pipe closed')
            self.buf += chunk

    def get(self, name):
        return self('get_property', name).get('data')

    def user(self, key):
        return self.get('user-data/glasir/' + key)

    def close(self):
        try:
            self.pipe.close()
        except OSError:
            pass


class Run:
    """Glasir.exe --engine native on an ffmpeg pattern."""

    def __init__(self, fmt='nv12', size='1280x720', fps=60, game_fps=30, sets=(), vf='', source=None, env=None):
        self.width, self.height = (int(v) for v in size.split('x'))
        src = source or f'testsrc2=size={size}:rate={game_fps:g}'
        filters = f'fps={fps:g},' + (vf + ',' if vf else '') + f'format={FFMPEG_FORMAT[fmt]}'
        self.ffmpeg = subprocess.Popen(
            ['ffmpeg', '-hide_banner', '-loglevel', 'fatal', '-re', '-f', 'lavfi', '-i', src, '-vf', filters,
             '-f', 'rawvideo', '-'], stdout=subprocess.PIPE)
        command = [os.path.join(APP, 'Glasir.exe'), '--engine', 'native', '--no-dialogs', '--input-raw', '-',
                   '--raw-format', fmt, '--set', f'capture.width={self.width}', '--set',
                   f'capture.height={self.height}', '--set', f'capture.fps={fps:g}', '--set', 'window.mode=windowed',
                   '--set', 'window.hud=0']
        for s in sets:
            command += ['--set', s]
        self.glasir = subprocess.Popen(command, stdin=self.ffmpeg.stdout, env=dict(os.environ, **(env or {})))
        self.ffmpeg.stdout.close()
        self.ipc = Ipc(15, self.glasir)

    def finish(self):
        """Quits over IPC; returns Glasir's exit code (None if it had to be killed)."""
        try:
            self.ipc('quit')
        except (OSError, ValueError):
            pass
        self.ipc.close()
        try:
            code = self.glasir.wait(15)
        except subprocess.TimeoutExpired:
            self.glasir.kill()
            code = None
        self.ffmpeg.kill()
        return code


def log_lines():
    path = os.path.join(APP, 'logs', 'glasir.log')
    if not os.path.exists(path):
        return []
    with open(path, encoding='utf-8-sig', errors='replace') as f:
        return [line.rstrip() for line in f]


def clean_exit(code):
    lines = log_lines()  # Glasir starts a new log each run (the last is glasir-previous.log)
    closed = any('native engine closed (code 0)' in line for line in lines)
    errors = [line for line in lines if ' error: ' in line or 'present failed' in line or 'GPU was lost' in line]
    for line in errors:
        print('   log: ' + line)
    return code == 0 and closed and not errors


# ------------------------------------------------------------------ PrintWindow

user32 = ctypes.WinDLL('user32', use_last_error=True)
gdi32 = ctypes.WinDLL('gdi32', use_last_error=True)


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [('biSize', wt.DWORD), ('biWidth', wt.LONG), ('biHeight', wt.LONG), ('biPlanes', wt.WORD),
                ('biBitCount', wt.WORD), ('biCompression', wt.DWORD), ('biSizeImage', wt.DWORD),
                ('biXPelsPerMeter', wt.LONG), ('biYPelsPerMeter', wt.LONG), ('biClrUsed', wt.DWORD),
                ('biClrImportant', wt.DWORD)]


def print_window(hwnd):
    """The window's client area as an RGB array, drawn by PrintWindow (flag 3), whatever covers it."""
    user32.GetClientRect.argtypes = [wt.HWND, ctypes.POINTER(wt.RECT)]
    rect = wt.RECT()
    user32.GetClientRect(hwnd, ctypes.byref(rect))
    w, h = rect.right, rect.bottom
    user32.GetDC.restype = wt.HDC
    gdi32.CreateCompatibleDC.restype = wt.HDC
    gdi32.CreateCompatibleBitmap.restype = wt.HBITMAP
    gdi32.SelectObject.restype = wt.HGDIOBJ
    gdi32.SelectObject.argtypes = [wt.HDC, wt.HGDIOBJ]
    gdi32.CreateCompatibleBitmap.argtypes = [wt.HDC, ctypes.c_int, ctypes.c_int]
    gdi32.CreateCompatibleDC.argtypes = [wt.HDC]
    gdi32.GetDIBits.argtypes = [wt.HDC, wt.HBITMAP, wt.UINT, wt.UINT, ctypes.c_void_p, ctypes.c_void_p, wt.UINT]
    gdi32.DeleteObject.argtypes = [wt.HGDIOBJ]
    gdi32.DeleteDC.argtypes = [wt.HDC]
    user32.ReleaseDC.argtypes = [wt.HWND, wt.HDC]
    user32.PrintWindow.argtypes = [wt.HWND, wt.HDC, wt.UINT]
    screen = user32.GetDC(hwnd)
    dc = gdi32.CreateCompatibleDC(screen)
    bmp = gdi32.CreateCompatibleBitmap(screen, w, h)
    old = gdi32.SelectObject(dc, bmp)
    user32.PrintWindow(hwnd, dc, 3)
    info = BITMAPINFOHEADER()
    info.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    info.biWidth, info.biHeight, info.biPlanes, info.biBitCount = w, -h, 1, 32
    pixels = (ctypes.c_ubyte * (w * h * 4))()
    gdi32.GetDIBits(dc, bmp, 0, h, pixels, ctypes.byref(info), 0)
    gdi32.SelectObject(dc, old)
    gdi32.DeleteObject(bmp)
    gdi32.DeleteDC(dc)
    user32.ReleaseDC(hwnd, screen)
    return np.frombuffer(pixels, np.uint8).reshape(h, w, 4)[:, :, 2::-1].copy()


# ------------------------------------------------------------------ checks

def check_play(_):
    ok = True
    for fmt in ('nv12', 'yuy2', 'uyvy', 'p010'):
        r = Run(fmt, sets=['video.mode=sdr'])
        time.sleep(2)
        n0, t0, d0 = r.ipc.get('estimated-frame-number') or 0, time.time(), r.ipc.get('frame-drop-count')
        time.sleep(3)
        n1, t1, d1 = r.ipc.get('estimated-frame-number') or 0, time.time(), r.ipc.get('frame-drop-count')
        fps = (n1 - n0) / (t1 - t0)
        vp = r.ipc.get('video-params') or {}
        out = r.ipc.get('video-out-params') or {}
        cs, chains = r.ipc.user('colorspace'), r.ipc.user('swapchains')
        code = r.finish()
        good = (abs(fps - 30) < 4.5 and vp.get('w') == r.width and vp.get('pixelformat') ==
                {'nv12': 'nv12', 'p010': 'p010', 'yuy2': 'yuyv422', 'uyvy': 'uyvy422'}[fmt] and
                out.get('gamma') == 'bt.1886' and cs == 'RGB_FULL_G22_NONE_P709' and chains == 1 and d1 == d0 and
                clean_exit(code))
        print(f'  {fmt}: {fps:.1f} fps shown (30 new a second), {vp.get("w")}x{vp.get("h")} {vp.get("pixelformat")}, '
              f'{out.get("gamma")}, {cs}, swap chains {chains}, dropped {d0} while starting and {d1 - d0} after, exit {code}: '
              f'{"ok" if good else "FAIL"}')
        ok = ok and good
    return ok


def check_hdr(_):
    r = Run('p010', sets=['video.mode=hdr', 'video.rtx_hdr=0'])
    time.sleep(3)
    out = r.ipc.get('video-out-params') or {}
    signal, output, cs = r.ipc.user('signal'), r.ipc.user('output'), r.ipc.user('colorspace')
    windows_hdr, gsync, n = r.ipc.user('windows-hdr'), r.ipc.user('gsync'), r.ipc.get('estimated-frame-number')
    code = r.finish()
    want_out = 'hdr10' if windows_hdr == 'on' else 'sdr'
    good = signal == 'hdr' and out.get('gamma') == 'pq' and output == want_out and (n or 0) > 30 and clean_exit(code)
    print(f'  P010 as HDR: signal {signal}, gamma {out.get("gamma")}, swap chain {output} ({cs}), Windows HDR '
          f'{windows_hdr}, G-SYNC {gsync} (windowed), {n} frames, exit {code}: {"ok" if good else "FAIL"}')
    return good


def check_switch(a):
    each = a.each
    # The 10-bit pattern as SDR comes; "HDR" with white at 675 and the colours
    # a third as far from grey (tools/picture_check.py's pattern).
    pale = ("lutyuv=y='val*0.65+64':u='(val-512)*0.3+512':v='(val-512)*0.3+512'"
            f":enable='between(mod(t,{2 * each:g}),{each:g},{2 * each:g})'")
    r = Run('p010', sets=['video.mode=auto', 'video.auto_found=sdr', 'video.rtx_hdr=0'],
            vf='format=yuv420p10le,' + pale, env={'GLASIR_SIGNAL_LOG': '1'})
    changes = []
    start = time.time()
    windows_hdr = r.ipc.user('windows-hdr')
    menu = [(each * 2.2, 'hdr'), (each * 2.2 + 1.5, 'sdr'), (each * 2.2 + 3, 'auto')]
    while time.time() - start < each * 4 + 2:
        t = time.time() - start
        while menu and t >= menu[0][0]:
            print(f'  {t:5.1f} s  menu: Picture {menu[0][1]}')
            r.ipc('script-message', 'glasir-signal', menu.pop(0)[1])
        now = (r.ipc.user('signal'), r.ipc.user('output'), r.ipc.user('colorspace'))
        if not changes or changes[-1][1] != now:
            changes.append((t, now))
            print(f'  {t:5.1f} s  signal {now[0]}, swap chain {now[1]} ({now[2]})')
        time.sleep(0.2)
    chains, wins, pid = r.ipc.user('swapchains'), r.ipc.user('windows'), r.ipc.get('pid')
    code = r.finish()
    # The properties are read one at a time: a reading taken during a switch
    # can mix the two (gone at the next one), so only readings that lasted count.
    ends = [c[0] for c in changes[1:]] + [time.time() - start]
    changes = [c for c, end in zip(changes, ends) if end - c[0] >= 0.3]
    kinds = [c[1][0] for c in changes]
    collapsed = [k for i, k in enumerate(kinds) if i == 0 or kinds[i - 1] != k]
    want_out = 'hdr10' if windows_hdr == 'on' else 'sdr'
    outs_ok = all(c[1][1] == (want_out if c[1][0] == 'hdr' else 'sdr') for c in changes)
    # sdr, hdr (the signal), sdr (the signal), hdr, sdr (the menu), hdr (the signal, Automatic again).
    good = (collapsed[:6] == ['sdr', 'hdr', 'sdr', 'hdr', 'sdr', 'hdr'] and outs_ok and chains == 1 and
            wins == 1 and clean_exit(code))
    print(f'  pictures in order: {" -> ".join(collapsed)}; one window ({wins}), one swap chain ({chains}), '
          f'process {pid} throughout; exit {code}: {"ok" if good else "FAIL"}')
    return good


def check_colours(_):
    ok = True
    size = '1280x720'
    with tempfile.TemporaryDirectory() as tmp:
        for fmt in ('nv12', 'yuy2', 'uyvy', 'p010'):
            raw = os.path.join(tmp, f'bars.{fmt}')
            # The still frame, in the format, and ffmpeg's RGB of exactly it (BT.709, limited range).
            subprocess.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-f', 'lavfi', '-i',
                            f'smptehdbars=size={size}:rate=30', '-frames:v', '1', '-vf',
                            f'scale=out_color_matrix=bt709:out_range=tv,format={FFMPEG_FORMAT[fmt]}', '-f',
                            'rawvideo', raw], check=True)
            ref = os.path.join(tmp, f'ref_{fmt}.png')
            subprocess.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-f', 'rawvideo', '-pix_fmt',
                            FFMPEG_FORMAT[fmt], '-s', size, '-i', raw, '-vf',
                            'scale=in_color_matrix=bt709:in_range=tv:flags=bilinear+accurate_rnd+full_chroma_int,'
                            'format=rgb24', ref], check=True)
            r = Run(fmt, size=size, sets=['video.mode=sdr'],
                    source=f'smptehdbars=size={size}:rate=30',
                    vf='scale=out_color_matrix=bt709:out_range=tv')
            time.sleep(2)
            r.ipc('set_property', 'geometry', size)  # the picture 1:1, no scaling
            time.sleep(1)
            before = r.ipc.user('screenshots') or 0
            r.ipc('keypress', 's')
            deadline = time.time() + 10
            while (r.ipc.user('screenshots') or 0) == before and time.time() < deadline:
                time.sleep(0.2)
            files = r.ipc.user('screenshot') or []
            code = r.finish()
            png = [f for f in files if f.lower().endswith('.png')]
            if not png:
                print(f'  {fmt}: no screenshot ({r.ipc}): FAIL')
                ok = False
                continue
            got = np.asarray(Image.open(png[0]).convert('RGB'), np.float64)
            want = np.asarray(Image.open(ref).convert('RGB'), np.float64)
            for f in files:
                os.remove(f)
            if got.shape != want.shape:
                print(f'  {fmt}: screenshot {got.shape} vs {want.shape}: FAIL')
                ok = False
                continue
            diff = np.abs(got - want)
            # Away from the bars' edges (where chroma upsampling may differ by a pixel).
            edges = np.zeros(diff.shape[:2], bool)
            g = np.abs(np.diff(want.mean(axis=2), axis=1)) > 8
            edges[:, 1:] |= g
            edges[:, :-1] |= g
            g = np.abs(np.diff(want.mean(axis=2), axis=0)) > 8
            edges[1:, :] |= g
            edges[:-1, :] |= g
            flat = diff[~edges]
            good = flat.mean() < 1.5 and np.percentile(flat, 99.5) <= 4 and clean_exit(code)
            print(f'  {fmt}: screenshot vs ffmpeg: mean |diff| {flat.mean():.2f}, 99.5th percentile '
                  f'{np.percentile(flat, 99.5):.0f}, max {flat.max():.0f} (8-bit steps, away from edges); '
                  f'exit {code}: {"ok" if good else "FAIL"}')
            ok = ok and good
    return ok


def check_overlay(_):
    r = Run('nv12', sets=['video.mode=sdr'], source='smptehdbars=size=1280x720:rate=30')
    time.sleep(2)
    hwnd = int(r.ipc.get('window-id'))
    plain = print_window(hwnd)
    w = plain.shape[1]
    results = []

    r.ipc('keypress', 'TAB')
    time.sleep(1.0)
    menu_state, menu_frames = r.ipc.user('menu'), r.ipc.user('menu-frames')
    with_menu = print_window(hwnd)
    right = slice(int(w * 0.75), w)
    menu_change = np.abs(with_menu[:, right].astype(int) - plain[:, right].astype(int)).mean()
    left_change = np.abs(with_menu[:, :int(w * 0.6)].astype(int) - plain[:, :int(w * 0.6)].astype(int)).mean()
    r.ipc('keypress', 'TAB')
    time.sleep(0.5)
    results.append(('menu (Tab)', menu_state == 'open' and (menu_frames or 0) > 10 and menu_change > 10 and
                    left_change < 3 and r.ipc.user('menu') == 'closed',
                    f'{menu_state}, drawn on {menu_frames} frames, right quarter changed by {menu_change:.1f}, '
                    f'the rest {left_change:.1f}'))

    time.sleep(2.0)  # the menu's closing toast-free
    r.ipc('keypress', 'F7')
    time.sleep(2.0)  # past the "HUD on" toast
    hud_frames = r.ipc.user('hud-frames')
    with_hud = print_window(hwnd)
    corner = (slice(0, 60), slice(0, int(w * 0.35)))
    hud_change = np.abs(with_hud[corner].astype(int) - plain[corner].astype(int)).mean()
    r.ipc('keypress', 'F7')
    time.sleep(0.3)
    results.append(('HUD (F7)', (hud_frames or 0) >= 2 and hud_change > 5 and r.ipc.user('hud') == '0',
                    f'drawn on {hud_frames} frames, corner changed by {hud_change:.1f}'))

    r.ipc('script-message', 'glasir-toast', 'Native smoke test', '3000')
    time.sleep(0.4)
    with_toast = print_window(hwnd)
    top = (slice(0, int(plain.shape[0] * 0.12)), slice(int(w * 0.4), int(w * 0.6)))
    toast_change = np.abs(with_toast[top].astype(int) - plain[top].astype(int)).mean()
    results.append(('toast', r.ipc.user('toast') == 'Native smoke test' and toast_change > 5,
                    f'top centre changed by {toast_change:.1f}'))
    time.sleep(3)

    before = r.ipc.user('screenshots') or 0
    r.ipc('keypress', 's')
    deadline = time.time() + 10
    while (r.ipc.user('screenshots') or 0) == before and time.time() < deadline:
        time.sleep(0.2)
    files = r.ipc.user('screenshot') or []
    shot_ok, detail = False, 'none saved'
    for f in files:
        if f.lower().endswith('.png') and os.path.exists(f):
            im = Image.open(f)
            arr = np.asarray(im.convert('RGB'))
            shot_ok = im.size == (r.width, r.height) and arr.std() > 20
            detail = f'{os.path.basename(f)} {im.size[0]}x{im.size[1]}, std {arr.std():.0f}'
    for f in files:
        if os.path.exists(f):
            os.remove(f)
    results.append(('screenshot (s)', shot_ok, detail + f'; {len(files)} file(s) written and removed'))

    code = r.finish()
    results.append(('exit', clean_exit(code), f'code {code}'))
    for name, good, detail in results:
        print(f'  {name}: {detail}: {"ok" if good else "FAIL"}')
    return all(good for _, good, _ in results)


def take_screenshot(r):
    """Asks for a screenshot (s) and returns its PNG as an RGB array (None if none); removes its files."""
    before = r.ipc.user('screenshots') or 0
    r.ipc('keypress', 's')
    deadline = time.time() + 10
    while (r.ipc.user('screenshots') or 0) == before and time.time() < deadline:
        time.sleep(0.1)
    if (r.ipc.user('screenshots') or 0) == before:
        return None
    files = r.ipc.user('screenshot') or []
    arr = None
    for f in files:
        if f.lower().endswith('.png') and os.path.exists(f):
            arr = np.asarray(Image.open(f).convert('RGB'), np.float64)
    for f in files:
        if os.path.exists(f):
            os.remove(f)
    return arr


def wait_for(r, key, want, timeout=5):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if r.ipc.user(key) == want:
            return True
        time.sleep(0.1)
    return False


def sharpness(img):
    """Mean |Laplacian| of the luma: larger is sharper (detail and edges)."""
    y = img @ np.array([0.2126, 0.7152, 0.0722])
    lap = 4 * y[1:-1, 1:-1] - y[:-2, 1:-1] - y[2:, 1:-1] - y[1:-1, :-2] - y[1:-1, 2:]
    return float(np.abs(lap).mean())


STILL = 'testsrc2=size={size}:rate=30,loop=loop=-1:size=1:start=0'  # its first frame, for ever


def check_seam(_):
    r = Run('nv12', sets=['video.mode=sdr', 'frames.dedup=1'], source='smptehdbars=size=1280x720:rate=30',
            env={'GLASIR_NATIVE_TEST_STAGE': '1'})
    time.sleep(2.5)
    runs0, test0, shown0 = r.ipc.user('stage-runs'), r.ipc.user('test-runs'), r.ipc.user('presented')
    keep0 = r.ipc.user('keepalives')
    r.ipc('keypress', 'TAB')
    time.sleep(2.0)
    runs1, test1, shown1 = r.ipc.user('stage-runs'), r.ipc.user('test-runs'), r.ipc.user('presented')
    keep1, menu_frames = r.ipc.user('keepalives'), r.ipc.user('menu-frames')
    r.ipc('keypress', 'TAB')
    time.sleep(0.5)
    shot = take_screenshot(r)
    test_input = r.ipc.user('test-input')
    code = r.finish()
    mark = shot is not None and shot[4:80, 4:80].mean(axis=(0, 1)).tolist()
    green = bool(mark) and mark[1] > 200 and mark[0] < 60 and mark[2] < 60
    redraws = (shown1 or 0) - (shown0 or 0)
    good = ((test0 or 0) >= 1 and runs1 == runs0 and test1 == test0 and redraws > 40 and (menu_frames or 0) > 40 and
            (keep1 or 0) > (keep0 or 0) and green and test_input == '1280x720' and clean_exit(code))
    print(f'  test stage ran {test0} time(s) on the still picture; menu open 2 s: {redraws} presents, {menu_frames} menu '
          f'frames, {(keep1 or 0) - (keep0 or 0)} keepalives, stage runs {runs0} -> {runs1}; mark in the screenshot '
          f'{"green" if green else mark}; enhancer input {test_input}; exit {code}: {"ok" if good else "FAIL"}')
    return good


def check_order(_):
    r = Run('nv12', size='640x360', sets=['video.mode=sdr'], source='smptehdbars=size=640x360:rate=30',
            env={'GLASIR_NATIVE_TEST_STAGE': '1'})
    time.sleep(1.5)
    r.ipc('set_property', 'geometry', '1280x720')
    time.sleep(1.5)
    order0, input0 = r.ipc.user('order'), r.ipc.user('test-input')
    shot0 = take_screenshot(r)
    r.ipc('script-message', 'glasir-order', 'enhance-first')
    time.sleep(1.0)
    order1, input1 = r.ipc.user('order'), r.ipc.user('test-input')
    shot1 = take_screenshot(r)
    r.ipc('script-message', 'glasir-order', 'upscale-first')
    time.sleep(1.0)
    order2, input2 = r.ipc.user('order'), r.ipc.user('test-input')
    code = r.finish()

    def mark(shot):  # the green corner's side in the screenshot (pixels)
        if shot is None:
            return 0
        g = (shot[:, :, 1] > 200) & (shot[:, :, 0] < 60) & (shot[:, :, 2] < 60)
        return int(g[:, :200].any(axis=0).sum()) if g.any() else 0

    m0, m1 = mark(shot0), mark(shot1)
    good = (order0 == 'upscale,enhance,framegen' and input0 == '1280x720' and
            order1 == 'enhance,upscale,framegen' and input1 == '640x360' and
            order2 == 'upscale,enhance,framegen' and input2 == '1280x720' and
            abs(m0 - 90) <= 3 and abs(m1 - 90) <= 4 and clean_exit(code))
    print(f'  {order0}: enhancer input {input0}, mark {m0} px; {order1}: input {input1}, mark {m1} px '
          f'(45 scaled up); back: {order2}, {input2}; exit {code}: {"ok" if good else "FAIL"}')
    return good


def check_scaling(_):
    ok = True
    size = '640x360'
    with tempfile.TemporaryDirectory() as tmp:
        ref_png = os.path.join(tmp, 'still.png')
        subprocess.run(['ffmpeg', '-hide_banner', '-loglevel', 'error', '-y', '-f', 'lavfi', '-i',
                        STILL.format(size=size), '-frames:v', '1', '-vf',
                        'scale=out_color_matrix=bt709:out_range=tv,format=nv12,'
                        'scale=in_color_matrix=bt709:in_range=tv:flags=bilinear+accurate_rnd+full_chroma_int,'
                        'format=rgb24', ref_png], check=True)
        src = Image.open(ref_png).convert('RGB')
        bilinear = np.asarray(src.resize((1280, 720), Image.BILINEAR), np.float64)
        pil_lanczos = np.asarray(src.resize((1280, 720), Image.LANCZOS), np.float64)
        for kind in ('sdr', 'hdr'):
            fmt = 'nv12' if kind == 'sdr' else 'p010'
            sets = ['video.mode=' + kind, 'video.rtx_hdr=0', 'video.scaling=mpv', 'video.sharpen=off',
                    'video.scale_to=screen']
            r = Run(fmt, size=size, sets=sets, source=STILL.format(size=size),
                    vf='scale=out_color_matrix=bt709:out_range=tv')
            time.sleep(1.5)
            r.ipc('set_property', 'geometry', '1280x720')
            time.sleep(1.5)
            steps = [('Lanczos', [('glasir-scaling', 'mpv')], 'Lanczos'),
                     ('FSR 1', [('glasir-scaling', 'fsr')], 'FSR 1'),
                     ('FSR 1 + Sharpen high', [('glasir-sharpen', '3')], 'FSR 1'),
                     ('FSR 1 + Supersample 4K', [('glasir-sharpen', '0'), ('glasir-target', '2160')], 'FSR 1 to 2560x1440'),
                     ('Lanczos + Sharpen medium', [('glasir-target', 'screen'), ('glasir-scaling', 'mpv'),
                                                   ('glasir-sharpen', '2')], 'Lanczos')]
            shots = {}
            for name, messages, way in steps:
                for m, v in messages:
                    r.ipc('script-message', m, v)
                time.sleep(0.8)
                got_way = r.ipc.user('scaling-way') or ''
                shot = take_screenshot(r)
                valid = shot is not None and shot.shape == (720, 1280, 3) and shot.mean() > 20 and shot.std() > 20
                shots[name] = shot
                sharp = sharpness(shot) if valid else 0
                line = f'  {kind} {name}: way "{got_way}", sharpness {sharp:.2f} (bilinear {sharpness(bilinear):.2f})'
                good = valid and got_way.startswith(way)
                if kind == 'sdr' and name == 'Lanczos' and valid:
                    d = np.abs(shot - pil_lanczos)[8:-8, 8:-8]
                    line += f', vs PIL Lanczos mean |diff| {d.mean():.2f}'
                    good = good and d.mean() < 2.0
                print(line + (': ok' if good else ': FAIL'))
                ok = ok and good
            code = r.finish()
            s = {k: sharpness(v) if v is not None else 0 for k, v in shots.items()}
            order_ok = (s['Lanczos'] > (sharpness(bilinear) if kind == 'sdr' else 0) and
                        # FSR 1 against Lanczos: a little sharper on SDR, a little softer on
                        # PQ values once tone-mapped (EASU is tuned for gamma)
                        s['FSR 1'] > s['Lanczos'] * 0.9 and s['FSR 1 + Sharpen high'] > s['FSR 1'] * 1.05 and
                        # Sharpen shows less once PQ is tone-mapped for the screenshot
                        s['Lanczos + Sharpen medium'] > s['Lanczos'] * (1.03 if kind == 'sdr' else 1.01) and
                        s['FSR 1 + Supersample 4K'] > 0)
            good = order_ok and clean_exit(code)
            print(f'  {kind}: sharper in order (bilinear < Lanczos ~ FSR 1 < FSR 1 + Sharpen; Lanczos < Lanczos + '
                  f'Sharpen); exit {code}: {"ok" if good else "FAIL"}')
            ok = ok and good
    return ok


def check_framegen(_):
    r = Run('nv12', fps=60, game_fps=30, sets=['video.mode=sdr', 'frames.dedup=1', 'framegen.enabled=1',
                                               'framegen.multiplier=2'])
    time.sleep(3)

    def measure(seconds):
        a = (r.ipc.user('presented') or 0, r.ipc.user('generated') or 0, r.ipc.get('estimated-frame-number') or 0,
             time.time())
        time.sleep(seconds)
        b = (r.ipc.user('presented') or 0, r.ipc.user('generated') or 0, r.ipc.get('estimated-frame-number') or 0,
             time.time())
        dt = b[3] - a[3]
        return (b[0] - a[0]) / dt, (b[1] - a[1]) / dt, (b[2] - a[2]) / dt, r.ipc.user('present-intervals') or {}

    hz, state, now = r.ipc.user('refresh-hz'), r.ipc.user('framegen'), r.ipc.user('framegen-now')
    on = measure(5)
    # Screenshots while it runs: any of them may be a frame made in between.
    shots = [take_screenshot(r) for _ in range(6)]
    shots_ok = all(x is not None and x.std() > 20 and x.mean() > 20 for x in shots)
    # A new window size mid-run: the stages start again at it, frame generation goes on.
    r.ipc('set_property', 'geometry', '960x540')
    time.sleep(1.5)
    r.ipc('set_property', 'geometry', '1280x720')
    time.sleep(1.5)
    resized = measure(2)
    r.ipc('keypress', 'F8')
    off_state = wait_for(r, 'framegen', 'off')
    time.sleep(2.5)  # past the toast (its frames are presents too)
    off = measure(3)
    r.ipc('keypress', 'F8')
    time.sleep(2.5)
    again_state = r.ipc.user('framegen')
    again = measure(3)
    # 3x and 4x (opt-in, provided as is): as many as the display and the GPU hold.
    more = []
    for m in (3, 4):
        r.ipc('script-message', 'glasir-multiplier', str(m))
        time.sleep(2)
        more.append((f'{m}x ({r.ipc.user("framegen-now")}x shown)', measure(3)))
    r.ipc('script-message', 'glasir-multiplier', '2')
    tearing = r.ipc.user('tearing-now')
    code = r.finish()
    print(f'  6 screenshots while generating: {"valid" if shots_ok else "NOT all valid"}')
    for name, m in [('on', on), ('after two resizes', resized), ('F8 off', off), ('F8 on again', again)] + more:
        iv = m[3]
        print(f'  {name}: {m[0]:.1f} shown a second ({m[2]:.1f} new, {m[1]:.1f} made in between); between presents '
              f'{iv.get("mean", 0):.2f} ms mean, {iv.get("sd", 0):.2f} sd, {iv.get("max", 0):.2f} max')
    good = (state == 'on' and now == 2 and abs(on[0] - 60) < 6 and abs(on[1] - 30) < 4 and abs(on[2] - 30) < 3 and
            off_state and abs(off[0] - 30) < 4 and off[1] < 0.5 and again_state == 'on' and abs(again[0] - 60) < 6 and
            all(m[1][0] > 54 for m in more) and shots_ok and abs(resized[0] - 60) < 8 and clean_exit(code))
    print(f'  display {hz} Hz, tearing {tearing}; state {state} ({now}x), off after F8: {off_state}, on again: '
          f'{again_state}; exit {code}: {"ok" if good else "FAIL"}')
    return good


CHECKS = {'play': check_play, 'hdr': check_hdr, 'switch': check_switch, 'colours': check_colours,
          'overlay': check_overlay, 'seam': check_seam, 'order': check_order, 'scaling': check_scaling,
          'framegen': check_framegen}


def main():
    p = argparse.ArgumentParser()
    p.add_argument('checks', nargs='*', choices=[[]] + sorted(CHECKS), default=[])
    p.add_argument('--each', type=float, default=6, help='switch: seconds of each kind of signal')
    a = p.parse_args()
    names = a.checks or list(CHECKS)
    failed = []
    for name in names:
        print(f'{name}:')
        try:
            if not CHECKS[name](a):
                failed.append(name)
        except Exception as e:  # noqa: BLE001 - a broken check is a failed one
            print(f'  {type(e).__name__}: {e}')
            failed.append(name)
    print('FAIL: ' + ', '.join(failed) if failed else 'PASS')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
