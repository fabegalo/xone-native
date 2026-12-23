# SPDX-License-Identifier: BSD-3-Clause
"""Preparation of the original dashboard without console files: package proof, manifest
routes and the generated provider table, loaded by the real provider DLL. The metadata
comes from this Windows installation."""
import base64
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import unittest.mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import systemos_shell as shell  # noqa: E402
from winrt_metadata import Metadata, provider_table  # noqa: E402

PROVIDER = Path(sys.argv.pop(1)).resolve()
CLASSES = ["Windows.Foundation.Uri", "Windows.Foundation.Collections.PropertySet"]

# Runs in a child process: the provider reads the files next to it once and never unloads.
CLIENT = r'''
import ctypes, sys
provider, combase, ole = ctypes.WinDLL(sys.argv[1]), ctypes.WinDLL("combase"), ctypes.WinDLL("ole32")
combase.RoInitialize(1)
P = ctypes.c_void_p
def text(value):
    h = P(); combase.WindowsCreateString(value, len(value), ctypes.byref(h)); return h
def factory(name):
    out = P(); return provider.DllGetActivationFactory(text(name), ctypes.byref(out)) & 0xffffffff, out
def method(pointer, slot, *types):
    table = ctypes.cast(ctypes.cast(pointer, ctypes.POINTER(P))[0], ctypes.POINTER(P))
    return ctypes.WINFUNCTYPE(ctypes.c_ulong, P, *types)(table[slot])
for name in sys.argv[2:]:
    hr, out = factory(name); print(name, hex(hr))
hr, out = factory("Windows.Foundation.Collections.PropertySet")
item = P(); print("activate", hex(method(out, 6, P)(out, ctypes.byref(item))))
print("unknown", hex(factory("Windows.Xbox.Missing")[0]))
hr, server = factory("Windows.Xbox.XboxUI.Chrome.ApplicationManagementServer")
print("launch server", hex(hr), server.value)
'''


def block_hashes(data):
    return [base64.b64encode(hashlib.sha256(data[i:i + 65536]).digest()).decode() for i in range(0, len(data), 65536)]


class Preparation(unittest.TestCase):
    def test_restores_only_what_the_block_map_proves(self):
        original = bytearray(Path(sys.executable).read_bytes())
        pe = struct.unpack_from("<I", original, 60)[0]
        struct.pack_into("<I", original, pe + 88, 0)
        struct.pack_into("<I", original, pe + 88, (shell._checksum(original) + len(original)) & 0xFFFFFFFF)
        original, hashes = bytes(original), block_hashes(original)
        self.assertIs(shell.restore_file(original, hashes), original)
        stamped = bytearray(original)
        struct.pack_into("<I", stamped, pe + 88, 0x1234)
        self.assertEqual(shell.restore_file(bytes(stamped), hashes), original)
        stamped[-1] ^= 1
        self.assertIsNone(shell.restore_file(bytes(stamped), hashes))
        self.assertIsNone(shell.restore_file(b"other", block_hashes(b"asset")))

    def test_package_manifest_routes(self):
        console = "".join(f'  <PackageDependency Name="{name}" MinVersion="1.0.0.0" />\n' for name in shell.CONSOLE_FRAMEWORKS)
        text = (f'<Package>\n  <Identity Publisher="{shell.MICROSOFT}" />\n  <PackageDependency Name="F" Publisher="{shell.MICROSOFT}" />\n{console}'
                '    <wincap:Capability Name="x" />\n    <Capability Name="internetClient" />\n    <uap:Capability Name="videosLibrary" />\n'
                '    <Capability Name="internetClientServer" />\n    <DeviceCapability Name="microphone" />\n'
                '    <Application>\n      <Extensions>\n        <uap:Extension Category="windows.protocol" />\n      </Extensions>\n    </Application>\n'
                '  <Extensions>\n  </Extensions>\n</Package>')
        result = shell.package_manifest(text, {"a.dll": ["Windows.Xbox.A"]}, ["<Extension>merged</Extension>"])
        self.assertIn(f'<Identity Publisher="{shell.MICROSOFT}"', result)
        self.assertIn(f'Name="F" Publisher="{shell.MICROSOFT}"', result)
        self.assertIn("<Extension>merged</Extension>", result)
        for removed in ("wincap", "internetClient", "microphone", "videosLibrary", "windows.protocol", *shell.CONSOLE_FRAMEWORKS):
            self.assertNotIn(removed, result)
        self.assertIn('<Path>a.dll</Path><ActivatableClass ActivatableClassId="Windows.Xbox.A"', result)
        with self.assertRaises(ValueError):
            shell.package_manifest("<Package/>", {})

    def test_launch_server_copy_changes_only_two_import_names(self):
        original = b"\0".join((b"MZ code", *shell.SERVER_CONTRACTS, b"api-ms-win-core-com-l1-1-0.dll", b"end"))
        with self.assertRaises(SystemExit):
            shell.launch_server_library(original)  # another build
        with unittest.mock.patch.object(shell, "SERVER_HASH", hashlib.sha256(original).hexdigest()):
            copy = shell.launch_server_library(original)
        self.assertEqual(len(copy), len(original))
        self.assertEqual([part for part in copy.split(b"\0") if part],
                         [b"MZ code", shell.PROVIDER.encode(), shell.PROVIDER.encode(), b"api-ms-win-core-com-l1-1-0.dll", b"end"])

    def test_compositor_folder_accepts_only_the_supported_build(self):
        metadata = Metadata([Path(os.environ["SystemRoot"]) / "System32/WinMetadata/Windows.Foundation.winmd"])
        for name in ("Windows.Internal.Known", "Windows.UI.Known", "Windows.Xbox.XboxUI.Chrome.Own"):
            metadata.types[name] = {"kind": "class"}
        named = "\0".join(("Windows.Internal.Known", "Windows.Internal.Unknown", "Windows.UI.Known", "Windows.Xbox.XboxUI.Chrome.Own"))
        self.assertEqual(shell.compositor_classes(named.encode("utf-16le"), metadata), ["Windows.Internal.Known"])
        with tempfile.TemporaryDirectory() as folder:
            system32, target = Path(folder) / "system32", Path(folder) / "compositor"
            system32.mkdir()
            for name in ("core.dll", "cursor_over.png", "unrelated.png", *shell.ORIGINAL_SUPPORT):
                (system32 / name).write_bytes(name.encode())
            libraries = {"renamed.dll": ("core.dll", hashlib.sha256(b"core.dll").hexdigest())}
            with unittest.mock.patch.object(shell, "COMPOSITOR_LIBRARIES", libraries):
                (system32 / "system.tsv").write_text("row")
                shell.compositor(system32, b"server", metadata, system32 / "system.tsv", target)
                self.assertEqual((target / "renamed.dll").read_bytes(), b"core.dll")
                self.assertEqual((target / shell.SERVER_LIBRARY).read_bytes(), b"server")
                self.assertEqual([p.name for p in (target / "img").iterdir()], ["cursor_over.png"])
                self.assertEqual((target / "catalog/system.tsv").read_text(), "row")
                (system32 / "core.dll").write_bytes(b"another build")
                with self.assertRaises(SystemExit):
                    shell.compositor(system32, b"server", metadata, system32 / "system.tsv", Path(folder) / "other")

    def test_framework_joins_the_dashboard_without_replacing_it(self):
        with tempfile.TemporaryDirectory() as folder:
            framework, target = Path(folder) / "framework", Path(folder) / "dashboard"
            framework.mkdir(), target.mkdir()
            server = '<Extension Category="windows.activatableClass.inProcessServer"><Path>new.dll</Path></Extension>'
            (framework / "AppxManifest.xml").write_text(f"<Package><Extensions>{server}</Extensions></Package>")
            for name in ("resources.pri", "same.png", "new.dll"):
                (framework / name).write_text(name)
            (target / "same.png").write_text("same.png")
            self.assertEqual(shell.merge_framework(framework, target), [server])
            self.assertEqual(sorted(p.name for p in target.iterdir()), ["new.dll", "same.png"])
            (framework / "same.png").write_text("other")
            with self.assertRaises(SystemExit):
                shell.merge_framework(framework, target)

    def test_provider_serves_the_generated_table(self):
        metadata = Metadata([Path(os.environ["SystemRoot"]) / "System32/WinMetadata/Windows.Foundation.winmd"])
        table, provided = provider_table(metadata, CLASSES + ["Windows.Foundation.Missing"])
        self.assertEqual(provided, CLASSES)
        self.assertIn("I\t9e365e57-48b2-4160-956f-c7385120bbfc\t0\tWindows.Foundation.IUriRuntimeClass", table)
        # IMap<String, Object>: identifier of a parameterized interface, as published in windows.foundation.collections.h
        self.assertIn("I\t1b0d3570-0877-5ec2-8a2c-3b9539506aca\t3\t", table)
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            (folder / "catalog").mkdir()
            (folder / "temp").mkdir()
            shutil.copy(PROVIDER, folder)
            game = ["Game_1!App", "Game_1", "Game_1_x", "Game", "P", "D", "", "", "", "", "0", "1", "", "", "1", "0", "0", "0", "1"]
            (folder / "catalog/games.tsv").write_text("\t".join(game) + "\n")
            (folder / "catalog/system.tsv").write_text("")
            results = {}
            for name, content in (("valid", table), ("invalid", table.replace("\t1,", "\t99,", 1))):
                (folder / "provider.tbl").write_text(content + "O\tOriginal.Class\n", newline="\n")
                run = subprocess.run([sys.executable, "-c", CLIENT, str(folder / PROVIDER.name), *CLASSES, "Original.Class"], capture_output=True, text=True,
                                     timeout=30, env=dict(os.environ, TEMP=str(folder / "temp"), TMP=str(folder / "temp")))
                results[name] = run.stdout.splitlines()
            self.assertEqual(results["valid"], [c + " 0x0" for c in CLASSES] + ["Original.Class 0x80040111",
                "activate 0x0", "unknown 0x80040111", "launch server 0x8007007e None"], run.stderr)  # never a substitute for the original
            self.assertEqual(results["invalid"][0], CLASSES[0] + " 0x8007000d")  # a damaged table is refused as a whole


if __name__ == "__main__":
    unittest.main()
