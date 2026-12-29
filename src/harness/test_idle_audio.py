"""Exercise the idle benchmark with synthetic pw-dump data, without a daemon."""
import contextlib
import io
import json
import os
from pathlib import Path
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import wave

import idle_audio


def graph(state='paused', *, monitor=False, playing=False, passive=True):
    nodes = {1: 'SauceFX', 2: 'saucefx.capture', 3: 'saucefx.render', 4: 'dspout'}
    routes = [(1, 2, passive), (3, 4, passive)]
    if monitor:
        nodes[5] = 'pw-cat'
        routes.append((4, 5, True))
    if playing:
        nodes[6] = 'paplay'
        routes.append((6, 1, False))
    objects = [{'type': 'PipeWire:Interface:Node', 'id': key,
                'info': {'props': {'node.name': value},
                         'state': 'idle' if state == 'paused' else 'running'}}
               for key, value in nodes.items()]
    for src, dst, is_passive in routes:
        for index, channel in enumerate(('FL', 'FR')):
            out_port, in_port = 10 * src + index, 10 * dst + index + 2
            for port in (out_port, in_port):
                objects.append({'type': 'PipeWire:Interface:Port', 'id': port,
                                'info': {'props': {'audio.channel': channel}}})
            objects.append({'type': 'PipeWire:Interface:Link', 'info': {
                'output-node-id': src, 'input-node-id': dst,
                'output-port-id': out_port, 'input-port-id': in_port,
                'state': state, 'props': {'link.passive': is_passive}}})
    return objects


def sample(objects, **options):
    with patch.object(idle_audio, 'cmd', return_value=json.dumps(objects)):
        return idle_audio.feeders(**options)


class IdleGraphTest(unittest.TestCase):
    def test_timeout_preserves_the_failing_node_for_ci(self):
        data = graph()
        data[0]['info']['state'] = 'running'
        with patch.object(time, 'monotonic', side_effect=(0, 0, 13)), \
                patch.object(time, 'sleep'):
            with self.assertRaises(RuntimeError) as failure:
                idle_audio.wait_for('bridge did not settle', lambda: sample(data, paused=True))
        self.assertIn('SauceFX is running', str(failure.exception.__cause__))

    def test_direct_playback_cannot_bypass_the_dsp(self):
        data = graph('active', monitor=True, playing=True)
        # The expected stereo routes are all present, but the raw input
        # also reaches the monitored sink without going through SauceFX.
        for obj in [o for o in data if o['info'].get('input-node-id') == 1]:
            link = obj['info'].copy()
            link['input-node-id'] = 4
            link['input-port-id'] += 30
            data.append({'type': obj['type'], 'info': link})
        with self.assertRaises(KeyError):
            sample(data, monitor=True)

    def test_suspended_player_is_not_playing(self):
        data = graph('active', monitor=True, playing=True)
        player = next(o for o in data if o.get('id') == 6)
        player['info']['state'] = 'suspended'
        with self.assertRaises(KeyError):
            sample(data, monitor=True)

    def test_stereo_leg_cannot_lose_one_channel(self):
        for target in (2, 4, 5, 1):
            with self.subTest(target=target):
                data = graph('active', monitor=True, playing=True)
                data.remove(next(o for o in data if o['info'].get('input-node-id') == target))
                with self.assertRaises(KeyError):
                    sample(data, monitor=True)

    def test_duplicate_or_crossed_ports_cannot_masquerade_as_stereo(self):
        for port in (42, 43):
            data = graph()
            left, right = [o['info'] for o in data if o['info'].get('input-node-id') == 4]
            left['input-port-id'], right['input-port-id'] = port, 42
            with self.assertRaises(KeyError):
                sample(data, paused=True)

    def test_passive_recorder_waits_for_both_chains_to_sleep_before_wake(self):
        self.assertEqual(sample(graph(monitor=True), paused=True, monitor=True), 0)
        for data in (graph(), graph('active', monitor=True), graph(monitor=True, passive=False)):
            with self.assertRaises(KeyError):
                sample(data, paused=True, monitor=True)
        data = graph(monitor=True)
        data[-1]['info']['props']['link.passive'] = False
        with self.assertRaises(KeyError):
            sample(data, paused=True, monitor=True)

    def test_each_node_must_match_the_expected_driver_state(self):
        for paused in (True, False):
            data = graph('paused' if paused else 'active', monitor=True)
            for node in [obj for obj in data if obj['type'].endswith(':Node')]:
                with self.subTest(paused=paused, node=node['info']['props']['node.name']):
                    with patch.dict(node['info'], state='running' if paused else 'suspended'):
                        with self.assertRaises(KeyError):
                            sample(data, paused=paused, monitor=True)

    def test_reference_remains_active_and_recording_is_passive_during_playback(self):
        self.assertEqual(sample(graph('active', passive=False, monitor=True), monitor=True), 0)
        data = graph('active', monitor=True, playing=True)
        self.assertEqual(sample(data, monitor=True), 2)
        next(o for o in data if o['info'].get('input-node-id') == 5)['info']['props'].clear()
        with self.assertRaises(KeyError):
            sample(data, monitor=True)
        with self.assertRaises(KeyError):
            sample(graph('paused', monitor=True, playing=True), monitor=True)

    def test_monitor_requires_signal_on_both_channels(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'input.wav'
            idle_audio.stimulus(path)
            with wave.open(str(path)) as tone:
                self.assertEqual(tone.getnchannels(), 2)
                data = bytearray(tone.readframes(tone.getnframes()))
            path = Path(tmp) / 'output.wav'
            for missing in (None, 0, 1):
                output = data + bytearray(48000 * 4)
                if missing is not None:
                    for byte in (2 * missing, 2 * missing + 1):
                        output[byte::4] = bytes(len(output) // 4)
                with wave.open(str(path), 'wb') as recording:
                    recording.setparams((2, 2, 48000, 0, 'NONE', ''))
                    recording.writeframes(output)
                if missing is None:
                    self.assertGreaterEqual(idle_audio.analyze(path)['opening_seconds'], .1)
                else:
                    # Even an unwritable report must preserve the audio failure.
                    with self.assertRaisesRegex(AssertionError, 'missing signal') as failure:
                        idle_audio.analyze(path, diagnostic=Path(tmp))
                    name = ('left', 'right')[missing]
                    self.assertIn(f'{name} opening=0/13 body=0/170 first_opening_ms=None '
                                  'first_body_ms=None', str(failure.exception))
                    self.assertIn('could not write diagnostics', str(failure.exception))

    def test_wake_preserves_the_opening_on_each_speaker(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'wake.wav'
            idle_audio.stimulus(path)
            with wave.open(str(path)) as tone:
                data = tone.readframes(tone.getnframes())

            def record(left_ms, right_ms):
                frames = bytearray(data)
                for channel, muted_ms in enumerate((left_ms, right_ms)):
                    count = muted_ms * 48
                    for byte in (2 * channel, 2 * channel + 1):
                        frames[byte:count * 4:4] = bytes(count)
                with wave.open(str(path), 'wb') as recording:
                    recording.setparams((2, 2, 48000, 0, 'NONE', ''))
                    # A recorder can start between graph cycles. Silence
                    # before playback must not count against the note.
                    recording.writeframes(bytes(317 * 4) + frames + bytes(48000 * 4))
                return idle_audio.analyze(path)

            self.assertGreaterEqual(record(0, 0)['opening_seconds'], .10)
            for left, right in ((60, 60), (160, 0), (0, 160), (1500, 0)):
                with self.subTest(left_ms=left, right_ms=right):
                    with self.assertRaises(AssertionError):
                        record(left, right)

    def test_failed_wake_reports_both_channels_and_records_gap_times(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'out1.wav'
            diagnostic = Path(tmp) / '2-candidate.wake-2.json'
            idle_audio.stimulus(path)
            with wave.open(str(path)) as tone:
                data = tone.readframes(tone.getnframes())

            def record(channel, start, stop):
                # Whole 10 ms bins with 40 ms of recorder pre-roll.
                frames = bytearray(data)
                for byte in (2 * channel, 2 * channel + 1):
                    frames[start * 48 * 4 + byte:stop * 48 * 4:4] = bytes((stop - start) * 48)
                with wave.open(str(path), 'wb') as recording:
                    recording.setparams((2, 2, 48000, 0, 'NONE', ''))
                    recording.writeframes(bytes(1920 * 4) + frames + bytes(48000 * 4))
                return idle_audio.analyze(path, diagnostic=diagnostic)

            # Recorder alignment can trim the edges of the capture.
            record(0, 0, 30)
            record(1, 1860, 2000)
            self.assertFalse(diagnostic.exists())
            for speaker, start, stop, part in (
                    (0, 0, 40, 'opening'), (1, 500, 650, 'body')):
                with self.subTest(speaker=speaker, part=part):
                    with self.assertRaises(AssertionError) as failure:
                        record(speaker, start, stop)
                    message = str(failure.exception)
                    name = ('left', 'right')[speaker]
                    self.assertIn(f'{name} speaker lost the {part}', message)
                    self.assertIn('left opening=', message)
                    self.assertIn('right opening=', message)
                    self.assertIn('first_body_ms=200', message)
                    report = json.loads(diagnostic.read_text())
                    self.assertEqual(report['recording'], 'out1.wav')
                    self.assertEqual(report['bin_ms'], 10)
                    failed = report['channels'][name]
                    good = report['channels'][('right', 'left')[speaker]]
                    self.assertEqual((good['opening_bins'], good['body_bins']), (16, 184))
                    self.assertEqual(good['first_opening_ms'], 40)
                    self.assertEqual(failed['first_body_ms'], 200)
                    if speaker == 0:
                        self.assertEqual(failed['opening_bins'], 12)
                        self.assertEqual(failed['first_opening_ms'], 80)
                        self.assertIn([0, 80, 'quiet'], failed['runs_ms'])
                    else:
                        self.assertEqual(failed['body_bins'], 169)
                        self.assertIn([540, 690, 'quiet'], failed['runs_ms'])
                        self.assertIn([690, 2040, 440], failed['runs_ms'])

    def test_silent_quanta_inside_a_note_are_not_hidden_by_bin_alignment(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'wake.wav'
            diagnostic = path.with_suffix('.json')
            idle_audio.stimulus(path)
            with wave.open(str(path)) as tone:
                data = tone.readframes(tone.getnframes())
            # A 512-frame dropout at this offset spans two 10 ms bins,
            # neither of which is silent. Also exercise a single quantum
            # during the opening and a near-zero conversion noise floor.
            for channel, start, frames in ((0, 84736, 512), (1, 3136, 256)):
                with self.subTest(channel=channel):
                    samples = bytearray(data)
                    for i in range(start, start + frames):
                        offset = 4 * i + 2 * channel
                        samples[offset:offset+2] = bytes([channel, 0])
                    with wave.open(str(path), 'wb') as recording:
                        recording.setparams((2, 2, 48000, 0, 'NONE', ''))
                        recording.writeframes(samples + bytes(48000 * 4))
                    name = ('left', 'right')[channel]
                    with self.assertRaisesRegex(AssertionError, f'{name} speaker.*gap'):
                        idle_audio.analyze(path, diagnostic=diagnostic)
                    channels = json.loads(diagnostic.read_text())['channels']
                    self.assertEqual(channels[name]['gap'], {'start_frame': start, 'frames': frames})
                    self.assertIsNone(channels[('right', 'left')[channel]]['gap'])

    def test_gap_limit_ignores_recording_edges_and_small_noise(self):
        # At 48 kHz a run of 240 frames is exactly five milliseconds.
        quiet = [0, -2, 2] * 80
        self.assertIsNone(idle_audio.signal_gap(quiet))
        self.assertIsNone(idle_audio.signal_gap(quiet + [900] + quiet + [100]))
        self.assertIsNone(idle_audio.signal_gap([900] + quiet[:-1] + [-900]))
        self.assertEqual(idle_audio.signal_gap(quiet + [900] + quiet + [-900] + quiet),
                         {'start_frame': 241, 'frames': 240})

    def test_gap_diagnostics_distinguish_low_energy_from_unrecognized_sound(self):
        samples = [0] * 480 + [4000] * 960
        report = idle_audio.channel_diagnostic(samples)
        self.assertEqual(report['runs_ms'], [[0, 10, 'quiet'], [10, 30, 'other']])
        self.assertIsNone(report['first_opening_ms'])
        self.assertIsNone(report['first_body_ms'])


class RecordingFailureTest(unittest.TestCase):
    def test_missing_or_unreadable_monitor_output_saves_a_failure_report(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'monitor.wav'
            for index, data in enumerate((None, b'', b'not a wave file')):
                with self.subTest(data=data):
                    if data is not None:
                        path.write_bytes(data)
                    diagnostic = path.with_suffix(f'.{index}.json')
                    with self.assertRaisesRegex(AssertionError, 'cannot read monitor recording'):
                        idle_audio.analyze(path, diagnostic=diagnostic)
                    report = json.loads(diagnostic.read_text())
                    self.assertEqual(report['recording'], path.name)
                    self.assertIn('cannot read monitor recording', report['failure'])
                    self.assertNotIn('channels', report)

    def test_declared_format_and_short_reads_cannot_masquerade_as_good_audio(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'monitor.wav'
            diagnostic = path.with_suffix('.json')
            with wave.open(str(path), 'wb') as recording:
                recording.setparams((1, 2, 44100, 0, 'NONE', ''))
                recording.writeframes(bytes(100))
            with self.assertRaisesRegex(AssertionError, 'unexpected monitor format'):
                idle_audio.analyze(path, diagnostic=diagnostic)
            self.assertEqual(json.loads(diagnostic.read_text())['format'],
                             {'channels': 1, 'sample_bytes': 2, 'rate': 44100})
            # The notes and the entire decay window still fit. A truncated
            # file must fail even when all the signal checks would pass.
            idle_audio.stimulus(path)
            with wave.open(str(path)) as tone:
                audio = tone.readframes(tone.getnframes())
            with wave.open(str(path), 'wb') as recording:
                recording.setparams((2, 2, 48000, 0, 'NONE', ''))
                recording.writeframes(audio + bytes(48000 * 4))
            path.write_bytes(path.read_bytes()[:-4])
            with self.assertRaisesRegex(AssertionError, 'truncated monitor recording'):
                idle_audio.analyze(path, diagnostic=diagnostic)
            report = json.loads(diagnostic.read_text())
            self.assertEqual(report['declared_frames'], 144000)
            self.assertEqual(report['recorded_bytes'], 143999 * 4)

    def test_monitor_exit_is_reported_before_waiting_for_an_impossible_graph(self):
        recorder = SimpleNamespace(poll=lambda: 7)
        with tempfile.TemporaryDirectory() as tmp, \
                patch.object(idle_audio, 'child', return_value=contextlib.nullcontext(recorder)), \
                patch.object(idle_audio, 'feeders', side_effect=AssertionError('polled graph')):
            diagnostic = Path(tmp) / 'failure.json'
            with self.assertRaisesRegex(AssertionError, 'passive monitor stopped early.*7'):
                idle_audio.record_wake('tone.wav', 'out.wav', True, diagnostic)
            report = json.loads(diagnostic.read_text())
            self.assertEqual(report['recording'], 'out.wav')
            self.assertIn('passive monitor stopped early', report['failure'])


class EffectDecayTest(unittest.TestCase):
    def test_restart_cannot_lose_ambience_while_the_notes_still_play(self):
        # Measured on the Music fixture, with Ambience cleared on reconnect.
        # Both runs retained 140 ms of opening and 1.84 s of the body.
        for tail in (-84.69, -45.0, None):
            with self.subTest(tail=tail), self.assertRaisesRegex(AssertionError, 'decay changed'):
                idle_audio.check_decay(-52.60, tail)

    def test_a_dry_or_clipped_reference_cannot_prove_effect_recovery(self):
        for tail in (None, -99, -2):
            with self.subTest(tail=tail), self.assertRaisesRegex(AssertionError, 'not measurable'):
                idle_audio.check_decay(tail, tail)

    def test_small_variations_from_recorder_alignment_are_allowed(self):
        idle_audio.check_decay(-52.60, -52.58)
        idle_audio.check_decay(-39.29, -40.16)


class IdleCpuTest(unittest.TestCase):
    def test_benchmark_and_restart_use_the_desktop_worker_policy(self):
        class Launched(Exception):
            pass

        with patch.object(idle_audio, 'prepare_audio', return_value=Path('input.wav')), \
                patch.object(idle_audio, 'audio_services', side_effect=lambda **kw: contextlib.nullcontext()), \
                patch.object(idle_audio, 'child', side_effect=Launched) as launch:
            for label in ('control', 'candidate', 'restart'):
                with self.subTest(label=label):
                    with self.assertRaises(Launched):
                        if label == 'restart':
                            idle_audio.check_restart('engine', 'preset', 'report')
                        else:
                            idle_audio.run_engine('engine', 'preset', 'report', label)
                    args = launch.call_args.args[0]
                    self.assertIn('--quiet', args)
                    self.assertEqual('--default' in args, label == 'restart')

    def test_count_only_the_named_bridge_worker(self):
        # Main, registry and Pulse threads may all run during an idle sample.
        with tempfile.TemporaryDirectory() as directory:
            task = Path(directory)
            for tid, name in enumerate(('saucefxrt', 'saucefxrt', 'threaded-ml', 'saucefx-worker', 'data-loop.0')):
                thread = task / str(tid)
                thread.mkdir()
                (thread / 'comm').write_text(name + '\n')
                (thread / 'schedstat').write_text('100000 300 7\n')
            worker = idle_audio.find_worker(task)
            self.assertEqual(worker, task / '3' / 'schedstat')
            start = idle_audio.worker_counters(worker)
            (task / '1' / 'schedstat').write_text('300000 500 23\n')
            worker.write_text('105000 400 9\n')
            end = idle_audio.worker_counters(worker)
            self.assertEqual((end[0] - start[0], end[1] - start[1]), (5000, 2))
            (task / '2' / 'comm').write_text('saucefx-worker\n')
            with self.assertRaisesRegex(AssertionError, 'worker'):
                idle_audio.find_worker(task)

    def test_worker_metrics_cover_each_cold_and_post_playback_sample(self):
        proc = SimpleNamespace(pid=os.getpid(), poll=lambda: None)
        # Counts jump between windows while the graph is inspected. Only
        # work within the matching CPU window belongs in the idle report.
        counters = []
        for i in range(6):
            counters.extend([(1000 * i, 10 * i), (1000 * i + 25 * i, 11 * i)])
        with tempfile.TemporaryDirectory() as directory, contextlib.ExitStack() as stack:
            output = Path(directory) / 'candidate.json'
            for name, value in {
                'prepare_audio': output.with_suffix('.wav'),
                'audio_services': contextlib.nullcontext(),
                'child': contextlib.nullcontext(proc),
                'feeders': 0,
                'record_wake': {},
                'find_worker': Path('schedstat'),
            }.items():
                stack.enter_context(patch.object(idle_audio, name, return_value=value))
            stack.enter_context(patch.object(idle_audio, 'worker_counters', side_effect=counters))
            stack.enter_context(patch.object(time, 'sleep'))
            stack.enter_context(patch.object(time, 'monotonic', side_effect=range(0, 100, 2)))
            stack.enter_context(contextlib.redirect_stdout(io.StringIO()))
            idle_audio.run_engine(__file__, 'preset', output, 'candidate')
            report = json.loads(output.read_text())
            for stage, start in [('cold', 0), ('post', 3)]:
                self.assertEqual(len(report[stage + '_cpu']), 3)
                self.assertEqual(report[stage + '_worker'], [
                    {'seconds': 2, 'runtime_ns': 25 * i, 'times_scheduled': i}
                    for i in range(start, start + 3)])

    def test_periodic_work_cannot_hide_behind_a_low_median(self):
        def capture(args, **kwargs):
            path, label = args[-2:]
            samples = [.5, .5, .5] if label == 'control' else [.01, .01, 2]
            row = {'cold_cpu': samples, 'post_cpu': samples, 'tones': [{'tail_dbfs': -50}] * 2}
            Path(path).write_text(json.dumps(row))

        with tempfile.TemporaryDirectory() as directory, \
                patch.object(idle_audio.sp, 'run', side_effect=capture), \
                contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(AssertionError, 'idle CPU improvement'):
                idle_audio.compare('control', 'candidate', 'preset', Path(directory))

    def test_short_cpu_bursts_are_visible_in_every_window(self):
        proc = SimpleNamespace(pid=os.getpid(), poll=lambda: None)

        def burst(_):
            deadline = time.process_time_ns() + 2_000_000
            while time.process_time_ns() < deadline:
                pass

        # Exercise the real process clock. Simulate the wall time so this
        # fixture needs neither a PipeWire daemon nor six seconds of sleep.
        with patch.object(idle_audio, 'feeders', return_value=0), \
                patch.object(time, 'sleep', side_effect=burst), \
                patch.object(time, 'monotonic', side_effect=range(0, 12, 2)):
            values = idle_audio.idle_cpu(proc, paused=True)
        self.assertEqual(len(values), 3)
        for value in values:
            self.assertGreaterEqual(value, .09)


if __name__ == '__main__':
    unittest.main()
