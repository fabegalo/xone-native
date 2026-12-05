"""Compare ERA builds on one immutable capture; reject non-equivalent or noisy evidence.

Captures contain title data and stay local. Replay times describe the recorded
graphics stream, not gameplay FPS. No title executable is started by this tool.
"""
import argparse
import ctypes
import hashlib
import json
import math
import os
from pathlib import Path
import random
import statistics
import subprocess
import sys
import threading
import time


def identity(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def active_builds():
    if os.name != 'nt':
        return []
    # Same direct snapshot as the title supervisor; tasklist can block on host services.
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    dword, handle = ctypes.c_uint32, ctypes.c_void_p
    class Process(ctypes.Structure):
        _fields_ = [('size', dword), ('usage', dword), ('pid', dword), ('heap', ctypes.c_size_t),
                    ('module', dword), ('threads', dword), ('parent', dword), ('priority', ctypes.c_int32),
                    ('flags', dword), ('exe', ctypes.c_wchar * 260)]
    kernel.CreateToolhelp32Snapshot.argtypes = [dword, dword]
    kernel.CreateToolhelp32Snapshot.restype = handle
    kernel.Process32FirstW.argtypes = [handle, ctypes.POINTER(Process)]
    kernel.Process32NextW.argtypes = kernel.Process32FirstW.argtypes
    kernel.CloseHandle.argtypes = [handle]
    snapshot = kernel.CreateToolhelp32Snapshot(2, 0)
    if snapshot == ctypes.c_void_p(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    names = {'cmake.exe', 'ninja.exe', 'cl.exe', 'clang-cl.exe', 'clang++.exe',
             'link.exe', 'lld-link.exe', 'msbuild.exe', 'rustc.exe', 'cargo.exe',
             'gcc.exe', 'g++.exe', 'cc1.exe', 'cc1plus.exe'}
    found = []
    try:
        entry = Process()
        entry.size = ctypes.sizeof(entry)
        valid = kernel.Process32FirstW(snapshot, ctypes.byref(entry))
        while valid:
            if entry.exe.lower() in names:
                found.append((entry.exe, str(entry.pid)))
            valid = kernel.Process32NextW(snapshot, ctypes.byref(entry))
        if ctypes.get_last_error() != 18:  # ERROR_NO_MORE_FILES; other errors invalidate the window.
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        kernel.CloseHandle(snapshot)
    return found


def ratio_interval(pairs):
    ratios = [candidate / baseline for baseline, candidate in pairs]
    if not ratios or any(value <= 0 for value in ratios):
        raise ValueError('invalid timing pairs')
    rng = random.Random(360)
    samples = sorted(statistics.median(rng.choices(ratios, k=len(ratios))) for _ in range(4000))
    return statistics.median(ratios), samples[100], samples[3899]


def checked_mean(report):
    scope = report.get('scope')
    if scope not in ('era_command_stream', 'era_frame_stream') or report.get('equivalent') is not True or report.get('repeatable') is not True:
        raise ValueError('replay did not verify image/memory equivalence and repeatability')
    if scope == 'era_frame_stream' and (report.get('frame_count') != 1 or
            len(report.get('frame_output_sha256', '')) != 64):
        raise ValueError('replay did not verify a complete presented frame')
    rows = report.get('passes', [])
    # The second pass may compile the first restore/upload path after validation readback.
    warm = [row['wall_ms'] for row in rows if row.get('pass', 0) >= 2]
    if not warm or any(not isinstance(value, (int, float)) or not math.isfinite(value) or not 0 < value < 120000 for value in warm):
        raise ValueError('invalid warm replay measurements')
    return statistics.mean(warm)


def rendering_fps(report):
    mean = checked_mean(report)
    return 1000 / mean if report['scope'] == 'era_frame_stream' else None


def execute(executable, capture, modules, report, log, passes, warp, record_builds=False):
    builds = active_builds()
    if builds and not record_builds:
        raise RuntimeError(f'external build detected; measurement not started: {builds}')
    observations = [dict(seconds=0, builds=builds)]
    recording_complete = True
    args = [str(executable), 'replay', str(capture), '--system-modules', str(modules),
            '--report', str(report), '--passes', str(passes)] + (['--warp'] if warp else [])
    flags = subprocess.CREATE_NO_WINDOW if os.name == 'nt' else 0
    limited = threading.Event()
    with log.open('xb') as destination:
        process = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, creationflags=flags)

        def drain():
            total = 0
            while block := process.stdout.read(16384):
                destination.write(block[:max(0, 2 * 1024 * 1024 - total)])
                total += len(block)
                if total > 2 * 1024 * 1024:
                    limited.set()

        reader = threading.Thread(target=drain, daemon=True)
        reader.start()
        started = time.monotonic()
        try:
            while process.poll() is None:
                if limited.is_set() or time.monotonic() - started > 125:
                    raise RuntimeError('owned replay exceeded its log/duration limit')
                builds = active_builds()
                if builds != observations[-1]['builds']:
                    if len(observations) < 256:
                        observations.append(dict(seconds=round(time.monotonic() - started, 3), builds=builds))
                    else:
                        recording_complete = False
                if builds and not record_builds:
                    raise RuntimeError(f'external build contaminated measurement: {builds}')
                try:
                    process.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    pass
            reader.join(timeout=5)
            if reader.is_alive() or limited.is_set() or process.returncode:
                raise RuntimeError(f'replay failed (exit {process.returncode}); see {log}')
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
            reader.join(timeout=5)
    data = json.loads(report.read_text(encoding='utf-8'))
    checked_mean(data)
    data.update(build_observations=observations, build_recording_complete=recording_complete,
                performance_controlled=recording_complete and not any(row['builds'] for row in observations))
    return data


def self_test():
    import io
    import tempfile
    from unittest.mock import MagicMock, patch

    assert ratio_interval([(10, 5)] * 5) == (0.5, 0.5, 0.5)
    assert ratio_interval([(10, 10)] * 5) == (1, 1, 1)
    assert ratio_interval([(10, 20)] * 5) == (2, 2, 2)
    good = dict(scope='era_command_stream', equivalent=True, repeatable=True,
                passes=[{'pass': 0, 'wall_ms': 500}, {'pass': 1, 'wall_ms': 300}, {'pass': 2, 'wall_ms': 10}])
    assert checked_mean(good) == 10
    assert rendering_fps(good) is None
    frame = {**good, 'scope': 'era_frame_stream', 'frame_count': 1, 'frame_output_sha256': 'a' * 64}
    assert rendering_fps(frame) == 100
    for invalid in ({**frame, 'frame_count': 0}, {**frame, 'frame_output_sha256': ''}):
        try:
            checked_mean(invalid)
        except ValueError:
            pass
        else:
            raise AssertionError('incomplete frame accepted as FPS evidence')
    try:
        checked_mean({**good, 'equivalent': False})
    except ValueError:
        pass
    else:
        raise AssertionError('non-equivalent replay was accepted')
    with tempfile.TemporaryDirectory(prefix='era-replay-policy-') as directory:
        work = Path(directory)
        report = work / 'report.json'
        report.write_text(json.dumps(good), encoding='utf-8')
        for index, (initial, during, record, accepted) in enumerate([
                ([('cl.exe', '1')], [], False, False),
                ([], [('cl.exe', '2')], False, False),
                ([], [('cl.exe', '2')], True, True),
                ([], [], True, True)]):
            process = MagicMock()
            process.stdout = io.BytesIO(b'bounded diagnostic\n')
            process.returncode = 0
            process.poll.side_effect = [None, 0, 0]
            with patch(__name__ + '.active_builds', side_effect=[initial, during]), \
                    patch.object(subprocess, 'Popen', return_value=process) as launch:
                try:
                    data = execute(Path('runtime'), Path('capture'), work, report,
                                   work / f'{index}.log', 3, False, record)
                except RuntimeError:
                    assert not accepted
                    assert launch.called == (not initial)
                else:
                    assert accepted and data['build_recording_complete']
                    assert data['performance_controlled'] == (not initial and not during)
                    assert data['build_observations'][-1]['builds'] == during
    print('ERA replay statistics, equivalence and build policies passed')


def main():
    if sys.argv[1:] == ['--self-test']:
        self_test()
        return 0
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('baseline', 'candidate', 'capture', 'system-modules', 'output'):
        parser.add_argument('--' + name, type=Path, required=True)
    parser.add_argument('--rounds', type=int, default=5)
    parser.add_argument('--passes', type=int, default=6)
    parser.add_argument('--warp', action='store_true')
    parser.add_argument('--record-builds', action='store_true',
                        help='Explicitly allow builds, record their activity and withhold a controlled speed verdict.')
    args = parser.parse_args()
    if not 1 <= args.rounds <= 20 or not 3 <= args.passes <= 128:
        parser.error('rounds must be 1..20 and passes 3..128 (first two are warmup)')
    baseline, candidate, capture, modules, output = (p.resolve() for p in
        (args.baseline, args.candidate, args.capture, args.system_modules, args.output))
    if output.exists() or not output.parent.is_dir():
        parser.error('output must be new and its parent must already exist')
    work = output.with_name(output.stem + '.work')
    hashes = dict(capture=identity(capture), baseline=identity(baseline), candidate=identity(candidate),
                  combase=identity(modules / 'combase.dll'), xg=identity(modules / 'xg_x.dll'))
    builds = active_builds()
    if builds and not args.record_builds:
        raise RuntimeError(f'external build detected; comparison not started: {builds}')
    work.mkdir()
    records, pairs = [], []
    contract = None
    for round_index in range(args.rounds):
        pair = {}
        arms = [('baseline', baseline), ('candidate', candidate)]
        if round_index & 1:
            arms.reverse()
        for name, executable in arms:
            report = work / f'{round_index}-{name}.json'
            log = work / f'{round_index}-{name}.log'
            data = execute(executable, capture, modules, report, log, args.passes, args.warp, args.record_builds)
            current = tuple(data.get(key) for key in ('capture_sha256', 'output_sha256', 'adapter_luid', 'commands', 'memory_checks', 'image_checks', 'scope'))
            current += (data.get('frame_count', 0), data.get('frame_output_sha256', ''), data.get('title_sha256', ''))
            if any(value is None for value in current) or (contract is not None and contract != current):
                raise RuntimeError('A/B arms did not replay the same input/output/hardware contract')
            contract = current
            pair[name] = checked_mean(data)
            records.append(dict(round=round_index, arm=name, report=data))
            report.unlink()
            log.unlink()
        pairs.append((pair['baseline'], pair['candidate']))
        print(f'round {round_index + 1}: baseline={pairs[-1][0]:.3f} candidate={pairs[-1][1]:.3f} ms', flush=True)
    if hashes != dict(capture=identity(capture), baseline=identity(baseline), candidate=identity(candidate),
                      combase=identity(modules / 'combase.dll'), xg=identity(modules / 'xg_x.dll')):
        raise RuntimeError('an immutable input/runtime changed during measurement')
    ratio, low, high = ratio_interval(pairs)
    verdict = 'inconclusive'
    controlled = all(run['report']['performance_controlled'] for run in records)
    if not controlled:
        verdict = 'uncontrolled_build_activity'
    elif args.rounds >= 5 and hashes['baseline'] != hashes['candidate']:
        if high < 1:
            verdict = 'faster'
        elif low > 1:
            verdict = 'slower'
    result = dict(scope=records[0]['report']['scope'], hashes=hashes, equivalent=True, repeatable=True,
                  rendering_replay_fps={arm: [rendering_fps(row['report']) for row in records if row['arm'] == arm]
                                        for arm in ('baseline', 'candidate')},
                  performance_controlled=controlled, build_policy='record' if args.record_builds else 'reject',
                  same_runtime_control=hashes['baseline'] == hashes['candidate'], warmup_passes=2,
                  paired_wall_ratio=ratio, confidence_95=[low, high], verdict=verdict, runs=records,
                  limitation='Restored graphics-stream timing including native uploads. GPU queue span includes producer idle; not GPU busy time, gameplay FPS, audio or simulation certification.')
    pending = output.with_name(output.name + '.pending')
    with pending.open('x', encoding='utf-8') as stream:
        json.dump(result, stream, indent=2)
        stream.flush()
        os.fsync(stream.fileno())
    pending.rename(output)
    work.rmdir()
    print(f'{verdict}: candidate/baseline={ratio:.4f}, 95% [{low:.4f}, {high:.4f}]')
    return 0


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except (RuntimeError, ValueError, OSError, subprocess.SubprocessError) as error:
        print(f'ERA replay comparison refused: {error}', file=sys.stderr)
        raise SystemExit(3)
