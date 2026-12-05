# SPDX-License-Identifier: BSD-3-Clause
"""Local original-XG capture/replay regression, including independently invalid output references."""
import hashlib
import json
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


def changed_reference(source, pixels):
    envelope = Cursor(source)
    envelope.blob()
    size = envelope.number('Q')
    envelope.blob()
    data = bytearray(source[envelope.offset:])
    assert size == len(data)
    c = Cursor(data)
    c.blob()
    assert c.number() == 4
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
    for _ in range(c.number()):
        c.blob()  # commands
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
    if pixels:
        data[image_hash] = ord('0') if data[image_hash] != ord('0') else ord('1')
    else:
        data[memory_byte] ^= 1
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
            for pixels in (False, True):
                bad = work / f'bad-{pixels}.capture'
                report = work / f'bad-{pixels}.json'
                bad.write_bytes(changed_reference(capture.read_bytes(), pixels))
                run([runtime, 'replay', bad, '--system-modules', modules, '--report', report, '--passes', '2'], False)
                assert not report.exists(), 'invalid output reference published a success report'
        assert log_path.stat().st_size < 2 * 1024 * 1024
    print('Capture replay: real GPU/WARP exact memory and pixels; modified memory/pixel references refused')


if __name__ == '__main__':
    main()
