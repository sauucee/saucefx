"""Check audio service recovery and compare idle CPU on a hardware-free runner."""
import array
import contextlib
import ctypes
import hashlib
import json
import math
import os
from pathlib import Path
import statistics
import subprocess as sp
import sys
import tempfile
import time
import wave

RATE = 48000
MIN_OPENING_BINS = 13
MIN_BODY_BINS = 170
SIGNAL_FLOOR = 500
GAP_FRAMES = RATE * 5 // 1000  # 5 ms, just under one 256-frame cycle


def cmd(*args):
    return sp.check_output(args, text=True, stderr=sp.DEVNULL, timeout=8).strip()


def wait_for(description, fn):
    end = time.monotonic() + 12
    last_error = None
    while time.monotonic() < end:
        try:
            if fn():
                return
            last_error = None
        except (FileNotFoundError, KeyError, sp.CalledProcessError) as error:
            last_error = error
        time.sleep(.1)
    raise RuntimeError(description) from last_error


def feeders(*, paused=False, monitor=False):
    graph = json.loads(cmd('pw-dump'))
    nodes = [o for o in graph if o['type'].endswith(':Node')]
    ports = {o['id']: o['info']['props'].get('audio.channel')
             for o in graph if o['type'].endswith(':Port')}
    ids = {}
    names = ['SauceFX', 'saucefx.capture', 'saucefx.render', 'dspout']
    if monitor:
        names.append('pw-cat')
    expected_states = ('idle', 'suspended') if paused else ('running',)
    for name in names:
        matches = [o for o in nodes if o['info']['props'].get('node.name') == name]
        if len(matches) != 1:
            raise KeyError(name)
        state = matches[0]['info']['state']
        if state not in expected_states:
            raise KeyError(f'{name} is {state}, expected one of {expected_states}')
        ids[name] = matches[0]['id']
    links = [o['info'] for o in graph if o['type'].endswith(':Link')]
    players = {link['output-node-id'] for link in links if link['input-node-id'] == ids['SauceFX']}
    if players and (paused or len(players) != 1 or not players.isdisjoint(ids.values())):
        raise KeyError('unexpected player connected to SauceFX')
    routes = set()

    def stereo(source, target, passive=False):
        route = [link for link in links if link['output-node-id'] == source
                 and link['input-node-id'] == target]
        channels = {(ports[link['output-port-id']], ports[link['input-port-id']]) for link in route}
        state = 'paused' if paused else 'active'
        if (len(route) != 2 or channels != {('FL', 'FL'), ('FR', 'FR')}
                or any(link['state'] != state for link in route)
                or (paused or passive) and any(link['props'].get('link.passive') is not True for link in route)):
            # wait_for can retry a graph sampled during link negotiation.
            raise KeyError(f'{source} -> {target} is not a ready stereo route')
        routes.add((source, target))

    stereo(ids['SauceFX'], ids['saucefx.capture'])
    stereo(ids['saucefx.render'], ids['dspout'])
    if monitor:
        stereo(ids['dspout'], ids['pw-cat'], passive=True)
    if players:
        player = next(iter(players))
        if not any(n['id'] == player and n['info']['state'] == 'running' for n in nodes):
            raise KeyError('player is not running')
        stereo(player, ids['SauceFX'])
    # An additional route to the monitor or its sink can make a silent
    # engine appear to work. The private stack has no other audio clients.
    tested = set(ids.values()) | players
    for link in links:
        source, target = link['output-node-id'], link['input-node-id']
        if (source in tested or target in tested) and (source, target) not in routes:
            raise KeyError(f'unexpected route {source} -> {target}')
    return 2 if players else 0


def process_clock(pid):
    # Linux exposes a CPU clock for all threads of a live process. At
    # USER_HZ=100 a /proc/PID/stat tick spans 0.5% of a two-second window,
    # enough to turn the median of a lightly loaded engine into zero.
    clock = ctypes.c_int()
    error = ctypes.CDLL(None).clock_getcpuclockid(pid, ctypes.byref(clock))
    if error:
        raise OSError(error, os.strerror(error))
    return clock.value


def find_worker(task):
    workers = []
    for name in task.glob('*/comm'):
        try:
            if name.read_text().strip() == 'saucefx-worker':
                workers.append(name.with_name('schedstat'))
        except FileNotFoundError:
            continue  # A short-lived thread exited during enumeration.
    assert len(workers) == 1, ('expected one bridge worker', workers)
    return workers[0]


def worker_counters(path):
    # Linux schedstat counts every dispatch, including external events and
    # preemption. Only the in-process loop test can isolate timer expiry.
    runtime_ns, _, scheduled = map(int, path.read_text().split())
    return runtime_ns, scheduled


def idle_cpu(proc, paused, *, worker_samples=None):
    clock = process_clock(proc.pid)
    worker = find_worker(Path('/proc') / str(proc.pid) / 'task') if worker_samples is not None else None
    measured = []
    for _ in range(3):
        assert proc.poll() is None and feeders(paused=paused) == 0
        if worker:
            runtime, scheduled = worker_counters(worker)
        start, cpu = time.monotonic(), time.clock_gettime_ns(clock)
        time.sleep(2)
        elapsed_cpu = (time.clock_gettime_ns(clock) - cpu) / 1e9
        seconds = time.monotonic() - start
        measured.append(100 * elapsed_cpu / seconds)
        if worker:
            end_runtime, end_scheduled = worker_counters(worker)
            worker_samples.append({'seconds': seconds, 'runtime_ns': end_runtime - runtime,
                                   'times_scheduled': end_scheduled - scheduled})
    assert proc.poll() is None and feeders(paused=paused) == 0
    return measured  # Percent of one core, not percent of whole machine.


@contextlib.contextmanager
def child(args):
    p = sp.Popen(args, stdin=sp.DEVNULL)
    try:
        yield p
    finally:
        if p.poll() is None:
            p.terminate()
            try:
                p.wait(4)
            except sp.TimeoutExpired:
                p.kill()
                p.wait()


def stimulus(path):
    # Short opening note makes losing the beginning of a stream observable.
    a = array.array('h', (round(9000 * math.sin(2*math.pi*(880 if i < RATE*.16 else 440)*i/RATE)) for i in range(2*RATE)))
    with wave.open(str(path), 'wb') as f:
        f.setparams((2, 2, RATE, 0, 'NONE', ''))
        f.writeframes(array.array('h', (s for s in a for _ in range(2))).tobytes())


def note_bins(samples, bin_size):
    basis = {f: [complex(math.cos(2*math.pi*f*i/RATE), math.sin(2*math.pi*f*i/RATE)) for i in range(bin_size)] for f in (440, 880)}
    for start in range(0, len(samples)-bin_size+1, bin_size):
        block = samples[start:start+bin_size]
        energy = sum(x*x for x in block)
        if energy > bin_size*SIGNAL_FLOOR**2:
            for f, weights in basis.items():
                projection = sum(x*b for x, b in zip(block, weights))
                if 2*abs(projection)**2 / (bin_size*energy) > .65:
                    yield f
                    break
            else:
                yield 'other'
        else:
            yield 'quiet'


def detected_notes(samples, bin_size):
    # Pre-roll, low energy and unclassified bins don't count toward either note.
    return [note for note in note_bins(samples, bin_size) if note in (440, 880)]


def signal_gap(samples):
    # The stimulus is continuous. A silent PipeWire quantum can straddle
    # two bins that both contain enough signal to pass the tone check.
    # Ignore pre-roll and decay below the note detector's signal floor.
    first = next((i for i, v in enumerate(samples) if abs(v) > SIGNAL_FLOOR), len(samples))
    end = next((len(samples) - i for i, v in enumerate(reversed(samples)) if abs(v) > SIGNAL_FLOOR), 0)
    quiet = 0
    for i in range(first, end):
        if abs(samples[i]) <= 2:  # allow for conversion to signed 16-bit PCM
            quiet += 1
        elif quiet >= GAP_FRAMES:
            return {'start_frame': i - quiet, 'frames': quiet}
        else:
            quiet = 0
    return None


def channel_diagnostic(samples):
    # Only on failure. Runs use half-open intervals from the start of the
    # recording, so pre-roll remains visible without guessing playback onset.
    runs = []
    opening = body = 0
    first_opening = first_body = None
    for index, note in enumerate(note_bins(samples, RATE // 100)):
        start = index * 10
        if runs and runs[-1][2] == note:
            runs[-1][1] = start + 10
        else:
            runs.append([start, start + 10, note])
        if note == 440:
            body += 1
            if first_body is None:
                first_body = start
        elif note == 880 and first_body is None:
            opening += 1
            if first_opening is None:
                first_opening = start
    return {'opening_bins': opening, 'body_bins': body, 'gap': signal_gap(samples),
            'first_opening_ms': first_opening, 'first_body_ms': first_body, 'runs_ms': runs}


def wake_failure(path, diagnostic, reason, *, details='', **evidence):
    message = reason + details
    if diagnostic is not None:
        report = {'recording': Path(path).name, 'failure': reason, **evidence}
        try:
            Path(diagnostic).write_text(json.dumps(report, separators=(',', ':')) + '\n')
            message += f' | diagnostics={diagnostic}'
        except OSError as exc:
            message += f' | could not write diagnostics: {exc}'
    return AssertionError(message)


def analyze(path, *, diagnostic=None):
    try:
        with wave.open(str(path)) as recording:
            count, width, rate, frames = recording.getparams()[:4]
            fmt = {'channels': count, 'sample_bytes': width, 'rate': rate}
            if (count, width, rate) != (2, 2, RATE):
                raise wake_failure(path, diagnostic, f'unexpected monitor format {fmt}', format=fmt)
            data = recording.readframes(frames)
    except (OSError, EOFError, wave.Error) as error:
        reason = f'cannot read monitor recording ({type(error).__name__}) {error}'
        raise wake_failure(path, diagnostic, reason) from error
    # readframes can return less than the WAV header promised, even if
    # enough of the signal survived to pass all the tone checks.
    evidence = {'format': fmt, 'declared_frames': frames, 'recorded_bytes': len(data)}
    if len(data) != frames * count * width:
        reason = f'truncated monitor recording ({len(data)} bytes for {frames} stereo frames)'
        raise wake_failure(path, diagnostic, reason, **evidence)
    stereo = array.array('h', data)
    left, right = stereo[::2], stereo[1::2]
    try:
        return check_tone(left, right)
    except AssertionError as error:
        channels = {'left': channel_diagnostic(left), 'right': channel_diagnostic(right)}
        details = [f'{name} opening={c["opening_bins"]}/{MIN_OPENING_BINS} '
                   f'body={c["body_bins"]}/{MIN_BODY_BINS} '
                   f'first_opening_ms={c["first_opening_ms"]} first_body_ms={c["first_body_ms"]}'
                   for name, c in channels.items()]
        raise wake_failure(path, diagnostic, str(error), **evidence, channels=channels, bin_ms=10,
                           runs_ms_format='[start, end exclusive, Hz or quiet/other]',
                           details=' (10 ms bins, detected/minimum) ' + ' | '.join(details)) from error


def check_tone(left, right):
    # Keep the original mono decay comparison, but don't let one good
    # channel hide a silent or disconnected speaker.
    for name, channel in (('left', left), ('right', right)):
        assert sum(s*s for s in channel) > RATE * (32768 * .035)**2, 'missing signal on one speaker'
        # Allow three 10 ms bins for recorder alignment, the attack and
        # the frequency transition in the 160 ms opening. Ignore pre-roll.
        notes = detected_notes(channel, RATE // 100)
        assert notes.count(440) >= MIN_BODY_BINS, f'{name} speaker lost the body of the tone'
        assert notes.index(440) >= MIN_OPENING_BINS, f'{name} speaker lost the opening note on wake'
        gap = signal_gap(channel)
        if gap:
            raise AssertionError(f'{name} speaker has a silent gap of {gap["frames"]} frames '
                                 f'at frame {gap["start_frame"]}')
    a = [(l + r) / 2 for l, r in zip(left, right)]
    size = RATE // 100
    powers = [sum(v*v for v in a[i:i+size]) / (size*32768**2) for i in range(0, len(a)-size+1, size)]
    loud = [i for i, v in enumerate(powers) if v > .035**2]
    assert loud, 'no output reached the monitor'
    end = loud[-1]; tail = powers[end+10:end+35]
    assert len(tail) == 25, 'recording ended before the effect tail'
    tail_power = statistics.mean(tail)
    notes = detected_notes(a, RATE // 50)
    assert notes and notes[0] == 880, 'opening note lost on wake'
    result = {'opening_seconds': notes.count(880)/50, 'body_seconds': notes.count(440)/50,
              'tail_dbfs': 10*math.log10(tail_power) if tail_power > 0 else None}
    assert result['opening_seconds'] >= .10 and result['body_seconds'] >= 1.70, result
    return result


def prepare_audio():
    home = Path(os.environ['HOME']); run = Path(os.environ['XDG_RUNTIME_DIR'])
    assert not Path('/dev/snd').exists() and os.environ['PULSE_SERVER'] == f'unix:{run}/pulse/native'
    cfg = Path(os.environ['XDG_CONFIG_HOME'])/'wireplumber/wireplumber.conf.d'
    cfg.mkdir(parents=True)
    (cfg/'90-isolated.conf').write_text('wireplumber.profiles = { main = { monitor.alsa = disabled monitor.bluez = disabled monitor.v4l2 = disabled monitor.libcamera = disabled } }\n')
    tone = home/'input.wav'; stimulus(tone)
    return tone


@contextlib.contextmanager
def audio_services(*, set_default=True):
    run = Path(os.environ['XDG_RUNTIME_DIR'])
    with contextlib.ExitStack() as stack:
        spawn = lambda args: stack.enter_context(child(args))
        spawn(['pipewire']); wait_for('private PipeWire did not start', lambda: (run/'pipewire-0').is_socket())
        spawn(['pipewire-pulse']); spawn(['wireplumber'])
        wait_for('private output unavailable', lambda: cmd('env', 'PULSE_PROP=media.category=Manager', 'pactl', 'load-module', 'module-null-sink', 'sink_name=dspout').isdigit())
        if set_default:
            wait_for('private sink not default', lambda: cmd('pactl','set-default-sink','dspout') == '' and cmd('pactl','get-default-sink') == 'dspout')
        yield


def capture_wake(tone, recording, paused, use_default):
    # Waiting for bytes would require an already running driver.
    # Pin the monitor so a default change cannot move it to the dry input.
    with child(['pw-cat', '--record', '--target=dspout', '--rate=48000', '--channels=2',
                '--format=s16', '--properties={ node.passive=true stream.capture.sink=true '
                'node.dont-move=true }',
                recording]) as recorder:
        def check_monitor():
            status = recorder.poll()
            assert status is None, f'passive monitor stopped early (exit {status})'

        def ready(player=None):
            check_monitor()
            if player is None:
                return feeders(paused=paused, monitor=True) == 0
            status = player.poll()
            assert status is None, f'player exited before the stereo route was observed (exit {status})'
            return feeders(monitor=True) > 0

        wait_for('passive stereo monitor did not settle', ready)
        # Only the restart fixture routes the system default through SauceFX.
        # An explicit device there could hide a failed default restoration.
        device = [] if use_default else ['--device=SauceFX']
        with child(['paplay', *device, tone]) as player:
            wait_for('stimulus did not wake the entire stereo route', lambda: ready(player))
            status = player.wait(8)
            assert status == 0, f'player failed (exit {status})'
        time.sleep(1.1)
        check_monitor()


def record_wake(tone, recording, paused, diagnostic, *, use_default=False):
    try:
        capture_wake(tone, recording, paused, use_default)
    except (AssertionError, OSError, RuntimeError, sp.SubprocessError) as error:
        reason = str(error)
        if error.__cause__ is not None:
            reason += f' ({error.__cause__})'
        raise wake_failure(recording, diagnostic, reason) from error
    return analyze(recording, diagnostic=diagnostic)


def check_decay(reference_dbfs, measured_dbfs):
    # Both comparisons use a preset with a measurable reverb tail. The notes
    # alone also pass through a completely bypassed engine.
    assert reference_dbfs is not None and -88 < reference_dbfs < -30, (
        'reference decay not measurable', reference_dbfs)
    assert measured_dbfs is not None and abs(measured_dbfs - reference_dbfs) <= 3, (
        'effect decay changed', reference_dbfs, measured_dbfs)


def check_restart(engine, preset, output):
    """Keep one engine and its audible Ambience effect across a server restart."""
    tone = prepare_audio()
    results = []
    with contextlib.ExitStack() as stack:
        for phase in ('before', 'after'):
            # On reconnect only the engine may restore the default route.
            with audio_services(set_default=phase == 'before'):
                if phase == 'before':
                    process = stack.enter_context(child(
                        [engine, '--quiet', '--default', '--out', 'dspout', '--preset', preset]))
                wait_for(f'route unavailable {phase} restart', lambda:
                         feeders(paused=True) == 0 and cmd('pactl', 'get-default-sink') == 'SauceFX')
                assert process.poll() is None, 'original engine exited'
                results.append(record_wake(tone, tone.with_name(f'{phase}.wav'), True,
                                           Path(output).with_suffix(f'.{phase}.json'),
                                           use_default=True))
                if phase == 'after':
                    process.terminate()
                    assert process.wait(4) == 0, 'engine failed to quit cleanly'
                    wait_for('original output not restored', lambda:
                             cmd('pactl', 'get-default-sink') == 'dspout' and
                             'SauceFX' not in cmd('pactl', 'list', 'short', 'sinks'))
            if phase == 'before':
                time.sleep(1)
                assert process.poll() is None, 'engine exited during outage'
    Path(output).write_text(json.dumps(results, indent=2))
    check_decay(results[0]['tail_dbfs'], results[1]['tail_dbfs'])
    print('PASS: default stereo playback and effect decay survived restart and Quit restored dspout', results)


def run_engine(engine, preset, output, label):
    tone = prepare_audio()
    home = tone.parent
    with audio_services(), contextlib.ExitStack() as stack:
        # The pinned reference always processes. The candidate must release
        # its driver after the startup guard and after each effect tail.
        paused = label == 'candidate'
        process = stack.enter_context(child([engine, '--quiet', '--out', 'dspout', '--preset', preset]))
        wait_for('bridge did not settle', lambda: feeders(paused=paused) == 0)
        time.sleep(2)
        # The pinned reference predates the named worker. Keep process CPU
        # comparable and report the candidate's control thread separately.
        result = {}
        if paused:
            result.update(cold_worker=[], post_worker=[])
        result['cold_cpu'] = idle_cpu(process, paused, worker_samples=result.get('cold_worker'))
        tones = []
        for i in range(2):
            recording = home/f'out{i}.wav'
            tones.append(record_wake(tone, recording, paused,
                                     Path(output).with_suffix(f'.wake-{i+1}.json')))
            wait_for('bridge did not settle after playback', lambda: feeders(paused=paused) == 0)
            time.sleep(2)
        result['post_cpu'] = idle_cpu(process, paused, worker_samples=result.get('post_worker'))
    result.update(tones=tones, engine_sha256=hashlib.sha256(Path(engine).read_bytes()).hexdigest())
    Path(output).write_text(json.dumps(result,indent=2)); print(output,result,flush=True)


def isolated_run(binary, preset, path, label):
    with tempfile.TemporaryDirectory(prefix='sfx-') as temp:
        root = Path(temp)
        run = root / 'run'
        run.mkdir(mode=0o700)
        home = root / 'home'
        home.mkdir()
        env = dict(os.environ, HOME=str(home), XDG_CONFIG_HOME=str(home / '.config'),
                   XDG_STATE_HOME=str(home / '.state'), XDG_DATA_HOME=str(home / '.data'),
                   XDG_CACHE_HOME=str(home / '.cache'), XDG_RUNTIME_DIR=str(run),
                   PIPEWIRE_RUNTIME_DIR=str(run), PIPEWIRE_REMOTE='pipewire-0',
                   PULSE_SERVER=f'unix:{run}/pulse/native', FXSOUND_REG_FILE=str(home / 'registry'),
                   GIO_USE_VFS='local')
        for name in ('PIPEWIRE_CONFIG_DIR', 'WIREPLUMBER_CONFIG_DIR', 'PULSE_RUNTIME_PATH'):
            env.pop(name, None)
        sp.run(['dbus-run-session', '--', sys.executable, Path(__file__).resolve(),
                '--engine', binary, preset, path, label], env=env, check=True, timeout=90)


def compare(control, candidate, preset, out):
    out.mkdir(parents=True,exist_ok=True); data = {'control':[], 'candidate':[]}
    for index, (label, binary) in enumerate([('control',control),('candidate',candidate),('candidate',candidate),('control',control)]):
        path = out/f'{index}-{label}.json'
        isolated_run(binary, preset, path, label)
        data[label].append(json.loads(path.read_text()))
    summary = {}
    for name, rows in data.items():
        summary[name] = {}
        for stage in ('cold_cpu', 'post_cpu'):
            samples = [value for row in rows for value in row[stage]]
            summary[name][stage] = statistics.median(samples)
            summary[name][stage + '_mean'] = statistics.mean(samples)
        tones=[t for row in rows for t in row['tones']];assert all(t['tail_dbfs'] is not None for t in tones), (name,tones)
        summary[name]['tail_dbfs'] = statistics.median(t['tail_dbfs'] for t in tones)
        summary[name]['wakeups_checked'] = len(tones)
    print('IDLE COMPARISON',json.dumps(summary),flush=True); (out/'summary.json').write_text(json.dumps(summary,indent=2))
    a, b = summary['control'], summary['candidate']
    for row in data['candidate']:
        for tone in row['tones']:
            check_decay(a['tail_dbfs'], tone['tail_dbfs'])
    # Retain the typical-window gate and also account for periodic work
    # that wakes the engine in fewer than half of the measured windows.
    for stage in ('cold_cpu', 'post_cpu', 'cold_cpu_mean', 'post_cpu_mean'):
        assert b[stage] < .75*a[stage], ('less than 25% idle CPU improvement',stage,a,b)


if __name__ == '__main__':
    if os.environ.get('GITHUB_ACTIONS') != 'true' or Path('/dev/snd').exists():
        sys.exit('This test requires a GitHub runner with no sound hardware.')
    if sys.argv[1] == '--engine':
        if sys.argv[-1] == 'restart':
            check_restart(*sys.argv[2:-1])
        else:
            run_engine(*sys.argv[2:])
    elif sys.argv[1] == '--restart':
        isolated_run(*(Path(arg).resolve() for arg in sys.argv[2:]), 'restart')
    else:
        compare(*(Path(arg).resolve() for arg in sys.argv[1:]))
