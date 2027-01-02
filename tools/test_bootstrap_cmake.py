# SPDX-License-Identifier: BSD-3-Clause
"""Prove the bootstrap rejects an invalid offline input before extraction."""
import tempfile
import unittest
from pathlib import Path

import bootstrap_cmake as kit


class BootstrapTests(unittest.TestCase):
    def test_reject_archive(self):
        with tempfile.TemporaryDirectory() as cache:
            path = Path(cache) / f"cmake-{kit.VERSION}-{kit.host_asset()}"
            path.write_bytes(b"invalid zip or tar")
            with self.assertRaisesRegex(RuntimeError, "SHA-256 mismatch"):
                kit.ensure_cmake(cache)
            self.assertEqual(list(path.parent.iterdir()), [path])


if __name__ == "__main__":
    unittest.main()
