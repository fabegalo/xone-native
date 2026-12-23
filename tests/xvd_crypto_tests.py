# SPDX-License-Identifier: BSD-3-Clause
"""Synthetic XVD and AES-XTS checks. No firmware or private keys needed."""
from dataclasses import replace
import hashlib
import io
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from xvd_crypto import PROBE_SIZE, Unit, XtsProvider, probe

INSPECTOR = Path(sys.argv.pop(1)).resolve()


class ProviderTests(unittest.TestCase):
    def setUp(self):
        self.data = bytes(range(256)) * 2
        self.unit = Unit("aa"*32, 0x3000, 512, bytes(range(32)), bytes(16),
                         hashlib.sha256(self.data).digest())

    def test_missing_binding_never_reads(self):
        self.assertIsNone(XtsProvider([self.unit]).read_verified(None, "bb"*32, 0))

    def test_invalid_bindings(self):
        for change in (dict(offset=0), dict(offset=0x3001), dict(size=0),
                       dict(tweak=b""), dict(key=b""), dict(plaintext_sha256=b"")):
            with self.assertRaises(ValueError):
                XtsProvider([replace(self.unit, **change)])
        with self.assertRaises(ValueError):
            XtsProvider([self.unit, self.unit])
        self.assertNotIn("key=", repr(self.unit))

    def test_bounds(self):
        provider = XtsProvider([self.unit])
        for length in (0x3100, 0x3200):
            with self.assertRaises(ValueError):
                provider.read_verified(io.BytesIO(bytes(0x31ff)), self.unit.volume_sha256, length)

    def test_crypto_and_identity(self):
        try:
            from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        except ImportError:
            self.skipTest("optional cryptography dependency unavailable")
        for size, key_size in ((512, 32), (4096, 64)):
            clear = self.data * (size // 512)
            # IEEE P1619 XTS-AES vector 4 for the 512-byte case.
            key = (bytes.fromhex("2718281828459045235360287471352631415926535897932384626433832795")
                   if size == 512 else bytes(range(key_size)))
            unit = replace(self.unit, size=size, key=key,
                           plaintext_sha256=hashlib.sha256(clear).digest())
            cipher = Cipher(algorithms.AES(unit.key), modes.XTS(unit.tweak)).encryptor()
            blob = bytearray(0x3000)
            blob[0x200:0x208] = b"msft-xvd"
            struct.pack_into("<II", blob, 0x208, 1, 3)
            struct.pack_into("<I", blob, 0x284, 2)
            blob.extend(cipher.update(clear) + cipher.finalize())
            if size == 512:
                self.assertEqual(blob[0x3000:0x3020].hex(),
                                 "27a7479befa1d476489f308cd4cfa6e2a96e4bbe3208ff25287dd3819616e89c")
            unit = replace(unit, volume_sha256=hashlib.sha256(blob).hexdigest())
            reference = dict(size=len(blob), sha256=unit.volume_sha256,
                             prefix_sha256=hashlib.sha256(blob[:PROBE_SIZE]).hexdigest(),
                             inspection=json.loads(subprocess.check_output(
                                 [INSPECTOR, "inspect-xvd-header", str(len(blob)), "--json"],
                                 input=blob[:PROBE_SIZE])))
            provider = XtsProvider([unit])
            self.assertEqual(provider.read_verified(io.BytesIO(blob), unit.volume_sha256, len(blob)), clear)
            for bad in (replace(unit, key=unit.key[::-1]), replace(unit, tweak=bytes(range(16))),
                        replace(unit, plaintext_sha256=bytes(32))):
                with self.assertRaisesRegex(ValueError, "plaintext verification"):
                    XtsProvider([bad]).read_verified(io.BytesIO(blob), unit.volume_sha256, len(blob))
            with tempfile.TemporaryDirectory() as folder:
                path = Path(folder) / "system.xvd"
                path.write_bytes(blob)
                self.assertEqual(probe(path, reference, INSPECTOR, provider)["state"], "verified_one_unit")
                self.assertEqual(probe(path, reference, INSPECTOR, XtsProvider())["state"],
                                 "missing_authorized_unit")
                self.assertEqual(path.read_bytes(), blob)
                blob[-1] ^= 1
                path.write_bytes(blob)
                with self.assertRaisesRegex(ValueError, "volume hash mismatch"):
                    probe(path, reference, INSPECTOR, provider)


if __name__ == "__main__":
    unittest.main()
