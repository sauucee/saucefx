"""Act as a late X11 window manager on the private audio-wait display."""
import ctypes as c
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def next_map(display):
    event = (c.c_long * 24)()  # XEvent
    deadline = time.monotonic() + 5
    while not x.XCheckTypedEvent(display, 20, c.byref(event)):  # MapRequest
        assert time.monotonic() < deadline, 'no MapRequest'
        time.sleep(.01)
    return event[5]  # XMapRequestEvent.window


def restart(display, app, directory):
    ready, mapped = Path(directory, 'ready'), Path(directory, 'mapped')
    env = dict(os.environ, SAUCEFX_RESTART_READY_PATH=str(ready),
               SAUCEFX_RESTART_ACK_PATH=str(mapped))
    child = subprocess.Popen([app, '--restart-wait'], env=env)
    try:
        window = next_map(display)
        assert ready.is_file()
        # Drop the first request. Even when the retry reaches us, we
        # haven't allowed the window to appear yet.
        assert next_map(display) == window, 'retry replaced the native window'
        assert not mapped.exists(), 'restart acknowledged before the window was mapped'
        x.XMapWindow(display, c.c_ulong(window))
        x.XSync(display, 0)
        deadline = time.monotonic() + 3
        while not mapped.is_file():
            assert child.poll() is None and time.monotonic() < deadline, 'no map acknowledgement'
            time.sleep(.01)
        visible = subprocess.check_output(
            ['xdotool', 'search', '--onlyvisible', '--class', 'io.github.sauucee.SauceFX'],
            text=True).split()
        assert visible == [str(window)], visible
        subprocess.run([app, '--quit'], timeout=3, check=True)
        assert child.wait(timeout=4) == 0
    finally:
        if child.poll() is None:
            child.kill()
            child.wait()


x = c.CDLL('libX11.so.6')
x.XOpenDisplay.restype = c.c_void_p
x.XDefaultRootWindow.restype = c.c_ulong
display = c.c_void_p(x.XOpenDisplay(None))
assert display, 'no private X display'
root = c.c_ulong(x.XDefaultRootWindow(display))
x.XSelectInput(display, root, c.c_long(1 << 20))  # SubstructureRedirectMask
x.XSync(display, 0)
if sys.argv[2:] == ['--restart-wait']:
    with tempfile.TemporaryDirectory() as directory:
        restart(display, sys.argv[1], directory)
else:
    subprocess.run([sys.argv[1]], check=True, timeout=5)
    next_map(display)
x.XCloseDisplay(display)
