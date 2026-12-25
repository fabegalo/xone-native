# SPDX-License-Identifier: BSD-3-Clause
"""Profiles and library from the command line, on an owned console root and package."""
from pathlib import Path
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

PROGRAM, MANIFEST = Path(sys.argv.pop(1)).resolve(), Path(sys.argv.pop(1)).resolve()


def empty_image():
    """The smallest x64 image the catalog accepts: one section, no imports."""
    data = bytearray(0x400)
    data[:2], data[0x3C:0x40] = b"MZ", struct.pack("<I", 0x80)
    struct.pack_into("<4sHHIIIHH", data, 0x80, b"PE\0\0", 0x8664, 1, 0, 0, 0, 240, 0x22)
    struct.pack_into("<HBBIIIIIQIIHHHHHHIIIIHHQQQQII", data, 0x98, 0x20B, 0, 0, 0x200, 0, 0, 0x1000, 0x1000, 0x140000000, 0x1000, 0x200,
                     6, 0, 0, 0, 6, 0, 0, 0x2000, 0x200, 0, 3, 0, 0x100000, 0x1000, 0x100000, 0x1000, 0, 16)
    struct.pack_into("<8sIIIIIIHHI", data, 0x188, b".text", 0x200, 0x1000, 0x200, 0x200, 0, 0, 0, 0, 0x60000020)
    data[0x200] = 0xC3
    return bytes(data)


class LibraryCli(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name).resolve() # macOS keeps its temporary folder behind a link

    def run_cli(self, *arguments):
        result = subprocess.run([PROGRAM, *arguments], env={**os.environ, "XONE_NATIVE_HOME": str(self.root / "console")},
                                capture_output=True, timeout=30, stdin=subprocess.DEVNULL)
        return result.returncode, result.stdout.decode("utf-8"), result.stderr.decode("utf-8")

    def test_profiles_are_created_once_and_selected(self):
        self.assertEqual(self.run_cli("profile", " Jo\u00e3o ")[0], 0)
        self.assertIn("Created", self.run_cli("profile", "Ana")[1])
        self.assertTrue(self.run_cli("profile", "Jo\u00e3o")[1].startswith("Selected"))
        self.assertEqual(self.run_cli("library")[1].splitlines(), ["Profile: Jo\u00e3o (selected)", "Profile: Ana"])
        self.assertEqual(self.run_cli("profile", "  ")[0], 2)

    def test_import_keeps_the_package_in_place_and_adds_it_once(self):
        package = self.root / "Jogos" / "Pacote"
        package.mkdir(parents=True)
        shutil.copy(MANIFEST, package / "AppxManifest.xml")
        (package / "owned.exe").write_bytes(empty_image())
        before = sorted((p.name, p.read_bytes()) for p in package.iterdir())
        code, out, error = self.run_cli("import", str(self.root / "Jogos"))
        if os.name != "nt": # Windows reads the manifest; elsewhere the import says so and changes nothing
            self.assertEqual(code, 1)
            self.assertIn("Windows required", error)
            self.assertFalse((self.root / "console" / "console-state.txt").exists())
            self.assertEqual(before, sorted((p.name, p.read_bytes()) for p in package.iterdir()))
            return
        self.assertEqual(code, 0, error)
        self.assertIn("1 added, 1 found", out)
        self.assertIn("0 added, 1 found", self.run_cli("import", str(self.root / "Jogos"))[1])
        titles = [line for line in self.run_cli("library")[1].splitlines() if line.startswith("Title: Owned activation test")]
        self.assertEqual(len(titles), 1)
        self.assertEqual(before, sorted((p.name, p.read_bytes()) for p in package.iterdir()))

    def test_only_a_known_title_is_played(self):
        self.run_cli("profile", "Ana")
        code, _, error = self.run_cli("play", "Missing")
        self.assertEqual(code, 1)
        self.assertIn("Not in the library", error)

    def test_a_folder_without_packages_changes_nothing(self):
        (self.root / "empty").mkdir()
        code, _, error = self.run_cli("import", str(self.root / "empty"))
        self.assertEqual(code, 1)
        self.assertIn("No usable title packages", error)
        self.assertFalse((self.root / "console" / "console-state.txt").exists())


if __name__ == "__main__":
    unittest.main()
