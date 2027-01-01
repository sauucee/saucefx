"""Check the packaged app under the private X11 or Wayland test compositor."""
from contextlib import contextmanager
import json
import os
import pathlib
import re
import subprocess
import sys
import time
import wave

log, state, app_run = map(pathlib.Path, sys.argv[1:])


def x(*args):
    return subprocess.run(['xdotool', *map(str, args)], text=True,
                          capture_output=True, timeout=5, check=True).stdout.strip()


def sway(*args):
    out = subprocess.check_output(['swaymsg', '-r', *args], text=True, timeout=5)
    return json.loads(out)


def visible_wayland():
    workspaces = {w['name'] for w in sway('-t', 'get_workspaces') if w['visible']}

    def windows(node, on_screen=False):
        if node['type'] == 'workspace':
            on_screen = node['name'] in workspaces
        if (on_screen and node.get('shell') == 'xdg_shell'
                and (node.get('name') or '').startswith('SauceFX')):
            yield node['id']
        for child in node['nodes'] + node['floating_nodes']:
            yield from windows(child, on_screen)

    return list(windows(sway('-t', 'get_tree')))


def visible():
    if os.environ.get('SAUCEFX_TEST_WAYLAND') == '1':
        return visible_wayland()
    try:
        return x('search', '--onlyvisible', '--name', '^SauceFX').splitlines()
    except subprocess.CalledProcessError as e:
        if e.returncode != 1:
            raise
        return []


def samples():
    return log.read_text().splitlines().count('saucefx: spectrum sample')


def wait(description, condition, timeout=20):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if condition():
            return
        time.sleep(.05)
    if os.environ.get('SAUCEFX_TEST_WAYLAND') == '1':
        print('test workspaces:', sway('-t', 'get_workspaces'), flush=True)
        print('test window tree:', sway('-t', 'get_tree'), flush=True)
    # The compositor state alone cannot tell a stalled wake timer from a
    # compositor that never delivered a frame. Always surface what the app
    # itself last reported, so the next failure names its own cause.
    try:
        text = log.read_text()
        tail = text.splitlines()[-60:]
        size = f'{len(text)} chars, {text.count(chr(10))} lines'
    except OSError as error:
        tail = [f'<could not read {log}: {error}>']
        size = '<unreadable>'
    print(f'app log: {size}', flush=True)
    print('app processes:', subprocess.run(
        ['pgrep', '-af', 'SauceFX|AppRun'], capture_output=True, text=True).stdout.strip() or '<none>',
        flush=True)
    print('app log tail:', flush=True)
    for line in tail:
        print('  ' + line[:200], flush=True)
    raise AssertionError(description)


@contextmanager
def playback():
    # Extend smoke-test.sh's verified tone into one uninterrupted stream so
    # silent gaps between players cannot make a hidden-window check pass.
    path = log.with_name('visualizer.wav')
    if not path.exists():
        with wave.open(str(log.with_name('tone440.wav')), 'rb') as source, \
                wave.open(str(path), 'wb') as out:
            out.setparams(source.getparams())
            pcm = source.readframes(source.getnframes())
            for _ in range(40):
                out.writeframesraw(pcm)
    server = '--server=' + os.environ['PULSE_SERVER']

    def attached():
        assert player.poll() is None, 'paplay stopped unexpectedly'
        inputs = subprocess.check_output(['pactl', server, 'list', 'short', 'sink-inputs'],
                                         text=True, timeout=5)
        return any(line.split()[1] == sink for line in inputs.splitlines())

    sinks = subprocess.check_output(['pactl', server, 'list', 'short', 'sinks'],
                                    text=True, timeout=5)
    sink = next((line.split()[0] for line in sinks.splitlines() if line.split()[1] == 'SauceFX'), None)
    assert sink is not None, 'SauceFX sink disappeared before visualizer playback'
    with subprocess.Popen(['paplay', server, '--device=SauceFX', str(path)]) as player:
        try:
            wait('tone did not reach SauceFX', attached)
            yield
            assert attached(), 'tone left SauceFX during visualizer checks'
        finally:
            player.kill()


def resume(label, action):
    before = samples()
    action()
    wait(label + ': no visible window', visible)
    wait(label + ': no fresh samples', lambda: samples() >= before + 3)
    print(label + ': sampling resumed', flush=True)
    return visible()[0]


failures = []


def quiet(label):
    time.sleep(.2)  # Allow the final in-flight window event to finish.
    before = samples()
    time.sleep(.8)
    delta = samples() - before
    print(f'{label}: {delta} samples during quiet window', flush=True)
    if delta:
        failures.append(label)


def drained():
    # Old PipeWire versions and different DSP tails may settle at different
    # times. Wait past two idle polls before measuring the quiet window.
    before = samples()
    time.sleep(1.1)
    return samples() == before


assert 'saucefx: login audio ready; no window created' in log.read_text(), 'login never became ready'
if os.environ.get('SAUCEFX_TEST_WAYLAND') == '1':
    assert 'get_toplevel(' not in log.read_text(), 'login registered an unwanted native window'
assert not visible(), 'autostart unexpectedly mapped the window'


def relaunch():
    # Exercise the second desktop launch, including lock acquisition and IPC,
    # instead of writing the first instance's private show marker ourselves.
    result = subprocess.run([str(app_run)], capture_output=True, text=True,
                            timeout=20, check=True)
    assert 'asked it to show its window' in result.stderr, result.stderr


with playback():
    quiet('hidden at login')
    wid = resume('show after login', relaunch)
    if os.environ.get('SAUCEFX_TEST_WAYLAND') == '1':
        assert 'get_toplevel(' in log.read_text(), 'test must see the first real top-level at Open'
        assert sway('workspace visualizer-away')[0]['success']
        wait('workspace switch did not hide native window', lambda: not visible())
        quiet('Wayland hidden workspace')
        resume('return to Wayland workspace', lambda: sway(f'[con_id={wid}] focus'))
    else:
        assert x('getwindowname', wid) == 'SauceFX', 'shipping app has a preview or unexpected title'
        x('windowminimize', wid)
        wait('window manager did not minimize', lambda: not visible())
        quiet('minimized')
        wid = resume('restore from taskbar', lambda: x('windowactivate', '--sync', wid))
        geometry = x('getwindowgeometry', '--shell', wid)
        match = re.search(r'^WIDTH=(\d+)$', geometry, re.M)
        assert match, f'window width missing: {geometry}'
        width = int(match[1])
        # Click SauceFX's own close button instead of destroying the window with XKillClient.
        x('mousemove', '--window', wid, width - 26, 25, 'click', '1')
        wait('close-to-background did not hide', lambda: not visible())
        quiet('closed to background')
        resume('reopen from background', relaunch)

# Let the four-second silence guard, effect tails and meter history drain.
# Audio alone must wake the visible meter without any focus or pointer event.
# The guard holds the DSP for four seconds of silent input after the last
# sample, so allow well past that before the meter can settle.
stopped = time.monotonic()
time.sleep(4)
wait('visible meter kept polling through silence', drained, timeout=30)
print(f'visible meter quiet by {time.monotonic() - stopped:.1f}s', flush=True)
assert visible(), 'window disappeared after playback stopped'
quiet('visible after silence settled')
with playback():
    before = samples()
    t0 = time.monotonic()
    # Wake and cadence are two different promises, and resume takes time:
    # the tone has to reach the sink, the capture graph has to be released
    # from its idle pause, and the gate has to leave its settled state.
    # Observed resume latency on a loaded Wayland runner is ~2.4 s, so the
    # old fixed "eight samples in three seconds" conflated the two and
    # failed a meter that was already running at full 20 Hz cadence.
    # First: did audio wake it at all? Generous deadline, small threshold.
    wait('visible meter did not wake on audio', lambda: samples() >= before + 1, timeout=15)
    woke = time.monotonic()
    # Then: is it actually back on the 20 Hz cadence, not the idle poll?
    # Measure that over samples arriving after the wake, so the latency
    # before the first sample cannot mask a stuck meter.
    start = samples()
    wait('visible meter woke but stayed on the idle poll',
         lambda: samples() >= start + 8, timeout=3)
    elapsed = max(time.monotonic() - woke, 1e-6)
    print(f'visible after silence: sampling resumed '
          f'(woke after {woke - t0:.1f}s, {(samples() - start) / elapsed:.0f} Hz)', flush=True)
    assert visible(), 'window disappeared after playback resumed'
assert not failures, 'unexpected spectrum sampling: ' + ', '.join(failures)
