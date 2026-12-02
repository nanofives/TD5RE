#!/usr/bin/env python3
"""zd_launch.py -- launch td5re.exe from this tree without stealing focus (round Z ZD).

    py -3.12 verify/zd_launch.py [--env K=V ...] [--timeout S] [--copy-logs DIR] -- <td5re args>

Clears every TD5RE_* variable inherited from the shell, sets the given ones plus a unique
TD5RE_WINDOW_TITLE, starts the exe, pushes its window to the bottom of the z-order
(SetWindowPos HWND_BOTTOM, SWP_NOSIZE|SWP_NOMOVE|SWP_NOACTIVATE), waits for it to exit and
prints the exit code. Kills only the PID it started, and only on timeout. --copy-logs copies
log/*.log and log/selftest_report.* to DIR after the exit. Run it through the test slot.
"""
import ctypes, os, shutil, subprocess, sys, time, glob
from ctypes import wintypes

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def find_window(title):
    user32 = ctypes.windll.user32
    found = []
    EnumProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def cb(hwnd, _):
        n = user32.GetWindowTextLengthW(hwnd)
        if n:
            buf = ctypes.create_unicode_buffer(n + 1)
            user32.GetWindowTextW(hwnd, buf, n + 1)
            if buf.value == title:
                found.append(hwnd)
        return True
    user32.EnumWindows(EnumProc(cb), 0)
    return found[0] if found else None


def main():
    argv = sys.argv[1:]
    env_kv, timeout, copy_dir = [], 600, None
    while argv and argv[0] != '--':
        a = argv.pop(0)
        if a == '--env':
            env_kv.append(argv.pop(0))
        elif a == '--timeout':
            timeout = int(argv.pop(0))
        elif a == '--copy-logs':
            copy_dir = argv.pop(0)
        else:
            sys.exit('unknown option ' + a)
    if argv and argv[0] == '--':
        argv.pop(0)
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith('TD5RE_')}
    title = 'td5re-zd-%d-%d' % (os.getpid(), int(time.time()))
    env['TD5RE_WINDOW_TITLE'] = title
    for kv in env_kv:
        k, v = kv.split('=', 1)
        env[k] = v
    exe = os.path.join(ROOT, 'td5re.exe')
    t0 = time.time()
    p = subprocess.Popen([exe] + argv, cwd=ROOT, env=env)
    print('[zd_launch] pid %d title %s args %s env %s' % (p.pid, title, ' '.join(argv), ' '.join(env_kv)),
          flush=True)
    pushed = False
    while p.poll() is None:
        if not pushed:
            hwnd = find_window(title)
            if hwnd:
                ctypes.windll.user32.SetWindowPos(hwnd, 1, 0, 0, 0, 0, 0x13)
                pushed = True
        if time.time() - t0 > timeout:
            print('[zd_launch] TIMEOUT after %d s, killing pid %d' % (timeout, p.pid), flush=True)
            p.kill()
            break
        time.sleep(0.25)
    rc = p.wait()
    print('[zd_launch] exit %d after %.1f s' % (rc, time.time() - t0), flush=True)
    if copy_dir:
        os.makedirs(copy_dir, exist_ok=True)
        for f in glob.glob(os.path.join(ROOT, 'log', '*.log')) + \
                glob.glob(os.path.join(ROOT, 'log', 'selftest_report.*')):
            shutil.copy2(f, copy_dir)
    return rc


if __name__ == '__main__':
    sys.exit(main())
