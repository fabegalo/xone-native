# SPDX-License-Identifier: BSD-3-Clause
"""Local original-XG capture/replay regression, including independently invalid output references."""
import hashlib
import json
import re
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


class Cursor:
    def __init__(self, data):
        self.data, self.offset = data, 0

    def number(self, code='I'):
        value, = struct.unpack_from('<' + code, self.data, self.offset)
        self.offset += struct.calcsize(code)
        return value

    def blob(self):
        size = self.number('Q')
        start = self.offset
        self.offset += size
        assert self.offset <= len(self.data)
        return start, size


def encode_blob(data):
    return struct.pack('<Q', len(data)) + data


def changed_reference(source, mode):
    envelope = Cursor(source)
    envelope.blob()
    size = envelope.number('Q')
    envelope.blob()
    data = bytearray(source[envelope.offset:])
    assert size == len(data)
    c = Cursor(data)
    c.blob()
    assert c.number() in (4, 5)
    c.number()
    for _ in range(4):
        c.blob()
    count = c.number()
    c.offset += count * 32  # regions
    count = c.number()
    c.offset += count * 32  # mappings
    for _ in range(c.number()):
        c.offset += 16
        c.blob()
    for _ in range(c.number()):
        c.blob()  # objects
    kinds, command_offsets = [], []
    for _ in range(c.number()):
        start, size = c.blob()
        assert size >= 4
        kinds.append(struct.unpack_from('<I', data, start)[0])
        command_offsets.append(start)
    assert kinds == [2] + [0] * 43 + [12, 12], 'fixture must capture clear, draws, full copy and boxed copy in order'
    memory_byte = None
    for _ in range(c.number()):
        c.offset += 16
        start, count = c.blob()
        if count:
            memory_byte = start
    assert memory_byte is not None
    assert c.number() > 0
    c.number()
    c.number('Q')
    image_hash, size = c.blob()
    assert size == 64
    if mode == 'operation':
        struct.pack_into('<I', data, command_offsets[0], 0xffffffff)
    elif mode == 'view_reference':
        struct.pack_into('<I', data, command_offsets[0] + 4, 0)
    elif mode == 'copy_reference':
        struct.pack_into('<I', data, command_offsets[-1] + 4, 0)
    elif mode == 'copy_mode':
        struct.pack_into('<I', data, command_offsets[-1] + 60, 2)
    elif mode == 'pixels':
        data[image_hash] = ord('0') if data[image_hash] != ord('0') else ord('1')
    else:
        data[memory_byte] ^= 1
    return (encode_blob(b'XONE_ERA_CAPTURE_1') + struct.pack('<Q', len(data)) +
            encode_blob(hashlib.sha256(data).hexdigest().encode()) + data)


def changed_frame_reference(source, mode):
    envelope = Cursor(source)
    envelope.blob()
    envelope.number('Q')
    envelope.blob()
    data = bytearray(source[envelope.offset:])
    c = Cursor(data)
    c.blob()
    schema_at = c.offset
    assert c.number() == 9
    c.number()
    for _ in range(4):
        c.blob()
    boundary = c.offset
    c.offset += 40
    presented_hash, size = c.blob()
    assert size == 64
    count = c.number()
    cpu_regions = []
    for _ in range(count):
        at = c.offset
        address, _, _, flags, _ = struct.unpack_from('<QQQII', data, at)
        if not flags & 1:
            cpu_regions.append((at, address))
        c.offset += 32
    assert cpu_regions, 'frame must retain an ordinary CPU allocation as an opaque identity'
    count = c.number()
    cpu_mappings = []
    for _ in range(count):
        if struct.unpack_from('<Q', data, c.offset)[0] in [address for _, address in cpu_regions]:
            cpu_mappings.append(c.offset)
        c.offset += 32
    initial_patches = []
    for _ in range(c.number()):
        region, offset = c.number('Q'), c.number('Q')
        start, size = c.blob()
        initial_patches.append((region + offset, start, size))
    small_dynamic = unused_dynamic = small_index = None
    buffer_addresses, counter_views = {}, []
    for object_id in range(1, c.number() + 1):
        start, size = c.blob()
        if size >= 44 and struct.unpack_from('<I', data, start)[0] == 0:
            buffer_addresses[object_id] = struct.unpack_from('<Q', data, start + 36)[0]
        if size >= 16 and struct.unpack_from('<II', data, start) == (8, 3):
            counter_id, = struct.unpack_from('<I', data, start + size - 4)
            if counter_id:
                resource_id, = struct.unpack_from('<I', data, start + 8)
                counter_views.append((start, start + size - 4, counter_id, resource_id))
        if size >= 44 and struct.unpack_from('<IIIII', data, start) == (0, 32, 2, 4, 0x10000):
            small_dynamic, = struct.unpack_from('<Q', data, start + 36)
        if size >= 44 and struct.unpack_from('<IIIII', data, start) == (0, 16, 2, 4, 0x10000):
            unused_dynamic, = struct.unpack_from('<Q', data, start + 36)
        if size >= 44 and struct.unpack_from('<IIIII', data, start) == (0, 36, 0, 2, 0):
            small_index, = struct.unpack_from('<Q', data, start + 36)
    assert small_dynamic is not None, 'frame must render with a small dynamic constant snapshot'
    assert unused_dynamic is not None, 'frame must retain a bound constant absent from shader tables'
    assert small_index is not None, 'frame must retain the small native index input'
    assert len(counter_views) == 1, 'frame must retain one shared UAV/canonical-counter binding'
    counter_view, counter_reference, counter_id, counter_resource = counter_views[0]
    counter_address = buffer_addresses[counter_id]
    packets, writes, reads, operations, large_writes = [], [], 0, [], []
    for _ in range(c.number()):
        start, size = c.blob()
        p = Cursor(data)
        p.offset = start
        kind = p.number()
        p.number()
        _, size = p.blob()
        assert size % 24 == 0
        reads += size // 24
        for _ in range(p.number()):
            p.offset += 16
            at, size = p.blob()
            assert size
            writes.append(at)
            if size >= 3072:
                large_writes.append(at)
        for _ in range(p.number()):
            at, _ = p.blob()
            operations.append(at)
        packets.append((start, kind))
    assert reads and writes and operations and packets[-1][1] == 3
    mip_operations = [at for at in operations if struct.unpack_from('<I', data, at)[0] == 10]
    assert len(mip_operations) == 2, 'frame must retain immediate and deferred mip generation'
    lod_operations = [at for at in operations if struct.unpack_from('<I', data, at)[0] == 14]
    assert len(lod_operations) == 2, 'frame must retain immediate and deferred LOD changes'
    updates = [at for at in operations if struct.unpack_from('<I', data, at)[0] == 7]
    assert len(updates) == 4, 'frame must retain texture, alias-buffer and UAV-counter updates'
    labels = [at for at in operations if struct.unpack_from('<I', data, at)[0] == 15]
    assert len(labels) == 4, 'frame must retain CPU and resource-alias labels, immediate and deferred'
    events = [at for at in operations if struct.unpack_from('<I', data, at)[0] == 5]
    assert [struct.unpack_from('<I', data, at + 4)[0] for at in events] == [0x407, 0x80000001] * 2, 'frame must retain both GPU events, immediate and deferred'
    waits = [at for at in operations if struct.unpack_from('<I', data, at)[0] == 8]
    assert len(waits) == 2, 'frame must retain immediate and deferred GPU waits'
    flushes = [at for at in operations if struct.unpack_from('<I', data, at)[0] == 6]
    assert [struct.unpack_from('<I', data, at + 4)[0] for at in flushes] == [0x400000, 0], 'frame must retain both deferred cache flush profiles'
    count_copies = [at for at in operations if struct.unpack_from('<I', data, at)[0] == 11]
    assert len(count_copies) == 1, 'frame must retain the GPU-observed counter value before reset'
    if mode in ('small_dynamic_input', 'unused_dynamic_input', 'small_index_input', 'counter_input'):
        target = {'small_dynamic_input': small_dynamic, 'small_index_input': small_index, 'unused_dynamic_input': unused_dynamic, 'counter_input': counter_address}[mode]
        for address, start, size in initial_patches:
            if address <= target and target + 4 <= address + size:
                if mode == 'small_index_input':
                    struct.pack_into('<3H', data, start + target - address, 0, 0, 0)
                elif mode == 'counter_input':
                    assert struct.unpack_from('<I', data, start + target - address)[0] == 3
                    struct.pack_into('<I', data, start + target - address, 4)
                else:
                    struct.pack_into('<f', data, start + target - address, .875)
                break
        else:
            raise AssertionError('dynamic constant has no recorded input bytes')
    elif mode == 'count_source':
        struct.pack_into('<I', data, count_copies[0] + 12, 0)
    elif mode == 'count_range':
        struct.pack_into('<I', data, count_copies[0] + 8, 0xffffffff)
    elif mode == 'counter_reference':
        struct.pack_into('<I', data, counter_reference, 0)
    elif mode == 'counter_resource':
        struct.pack_into('<I', data, counter_reference, counter_resource)
    elif mode == 'counter_flags':
        struct.pack_into('<I', data, counter_view + 28, 0)
    elif mode == 'counter_schema':
        struct.pack_into('<I', data, schema_at, 7)
    elif mode == 'wait_schema':
        struct.pack_into('<I', data, schema_at, 8)
    elif mode == 'cache_flags':
        struct.pack_into('<I', data, flushes[0] + 4, 0x1)
    elif mode == 'gpu_event':
        struct.pack_into('<I', data, events[0] + 4, 0xffffffff)
    elif mode == 'label_schema':
        struct.pack_into('<I', data, schema_at, 6)
    elif mode == 'cpu_mapping':
        struct.pack_into('<I', data, cpu_mappings[0] + 24, 0)
    elif mode == 'cpu_region_overflow':
        struct.pack_into('<Q', data, cpu_regions[0][0], 0xffffffffffff0000)
    elif mode == 'label_address':
        struct.pack_into('<Q', data, labels[-1] + 4, 0)
    elif mode == 'label_alignment':
        address, = struct.unpack_from('<Q', data, labels[-1] + 4)
        struct.pack_into('<Q', data, labels[-1] + 4, address + 1)
    elif mode == 'label_value':
        struct.pack_into('<I', data, labels[-1] + 12, 0xdeadbeef)
    elif mode == 'update_range':
        struct.pack_into('<I', data, updates[0] + 8, 0xffffffff)
    elif mode == 'update_payload':
        data[updates[0] + 32] ^= 1
    elif mode == 'lod':
        struct.pack_into('<f', data, lod_operations[0] + 24, float('nan'))
    elif mode == 'mip_reference':
        struct.pack_into('<I', data, mip_operations[0] + 4, 0)
    elif mode == 'boundary':
        first, = struct.unpack_from('<Q', data, boundary)
        struct.pack_into('<Q', data, boundary + 8, first + 2)
    elif mode == 'terminal':
        struct.pack_into('<I', data, packets[-1][0], 2)
    elif mode == 'operation':
        struct.pack_into('<I', data, operations[0], 0xffffffff)
    elif mode == 'cpu_write':
        # Constants at the beginning of the changed buffer feed both rendered stripes.
        assert large_writes
        struct.pack_into('<f', data, large_writes[0] + 168 * 16, .875)
    else:
        data[presented_hash] = ord('0') if data[presented_hash] != ord('0') else ord('1')
    return (encode_blob(b'XONE_ERA_CAPTURE_1') + struct.pack('<Q', len(data)) +
            encode_blob(hashlib.sha256(data).hexdigest().encode()) + data)


def main():
    loader, runtime, modules, scratch = map(lambda p: Path(p).resolve(), sys.argv[1:])
    # Synthetic output only; originals are read-only. Keep the failure log in the caller's scratch.
    with tempfile.TemporaryDirectory(prefix='era-capture-test-', dir=scratch) as temp:
        work = Path(temp)
        capture = work / 'fixture.capture'
        log_path = scratch / 'era-capture-regression.log'
        with log_path.open('wb') as log:
            def run(args, accepted=True):
                result = subprocess.run(list(map(str, args)), stdout=log, stderr=subprocess.STDOUT, timeout=120)
                assert (result.returncode == 0) == accepted, (result.returncode, log_path)

            run([loader, '--xg-graphics', modules / 'combase.dll', modules / 'xg_x.dll', '--capture', capture])
            for warp in (False, True):
                report = work / f'{warp}.json'
                run([runtime, 'replay', capture, '--system-modules', modules, '--report', report, '--passes', '4'] + (['--warp'] if warp else []))
                data = json.loads(report.read_text())
                assert data['equivalent'] and data['repeatable'] and data['memory_checks'] and data['image_checks']
            for mode in ('memory', 'pixels', 'operation', 'view_reference', 'copy_reference', 'copy_mode'):
                bad = work / f'bad-{mode}.capture'
                report = work / f'bad-{mode}.json'
                bad.write_bytes(changed_reference(capture.read_bytes(), mode))
                run([runtime, 'replay', bad, '--system-modules', modules, '--report', report, '--passes', '2'], False)
                assert not report.exists(), 'invalid output reference published a success report'
            frame = work / 'frame.capture'
            run([loader, '--xg-graphics', modules / 'combase.dll', modules / 'xg_x.dll', '--capture-frame', frame])
            log.flush()
            assert re.search(r'constant_ingress_reads=[1-9][0-9]*', log_path.read_text(errors='replace')), 'capture did not validate actual immutable constant ingress'
            assert re.search(r'constant_unused_bindings=[1-9][0-9]*', log_path.read_text(errors='replace')), 'capture did not prove bound constants absent from shader tables'
            assert re.search(r'buffer_ingress_reads=[1-9][0-9]*', log_path.read_text(errors='replace')), 'capture did not verify actual immutable native index input'
            for warp in (False, True):
                report = work / f'frame-{warp}.json'
                run([runtime, 'replay', frame, '--system-modules', modules, '--report', report, '--passes', '4'] + (['--warp'] if warp else []))
                data = json.loads(report.read_text())
                assert data['scope'] == 'era_frame_stream' and data['frame_count'] == 1
                assert data['equivalent'] and data['repeatable'] and data['rendering_replay_fps'] > 0
                assert not data['title_sha256'] and len(data['frame_output_sha256']) == 64
            for mode in ('boundary', 'terminal', 'operation', 'cpu_write', 'presented_pixels', 'mip_reference', 'lod', 'update_range', 'update_payload', 'label_address', 'label_alignment', 'label_value', 'label_schema', 'cpu_mapping', 'cpu_region_overflow', 'small_dynamic_input', 'small_index_input', 'gpu_event', 'wait_schema', 'cache_flags', 'counter_input', 'counter_reference', 'counter_resource', 'counter_flags', 'counter_schema', 'count_source', 'count_range'):
                bad, report = work / f'frame-bad-{mode}.capture', work / f'frame-bad-{mode}.json'
                bad.write_bytes(changed_frame_reference(frame.read_bytes(), mode))
                run([runtime, 'replay', bad, '--system-modules', modules, '--report', report, '--passes', '2'], False)
                assert not report.exists(), 'incomplete or incorrect frame published a success report'
            unused = work / 'unused-input.capture'
            unused.write_bytes(changed_frame_reference(frame.read_bytes(), 'unused_dynamic_input'))
            for warp in (False, True):
                report = work / f'unused-{warp}.json'
                run([runtime, 'replay', unused, '--system-modules', modules, '--report', report, '--passes', '2'] + (['--warp'] if warp else []))
                data = json.loads(report.read_text())
                assert data['equivalent'] and data['repeatable'], 'unused binding changed GPU output'
        assert log_path.stat().st_size < 2 * 1024 * 1024
    print('Capture replay: adjacent-Present frames, canonical UAV counters/count copies, GPU events, GPU waits/cache flushes, immutable ingress, CPU/resource-alias labels, exact GPU/WARP pixels; 33 invalid references refused')


if __name__ == '__main__':
    main()
