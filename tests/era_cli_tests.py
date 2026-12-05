# SPDX-License-Identifier: BSD-3-Clause
"""A missing import must stop diagnostics, never return fabricated success."""
import pathlib
import subprocess
import sys
import tempfile

launcher, fixture, loader_tests = map(pathlib.Path, sys.argv[1:])
result = subprocess.run([launcher, "run", fixture, "--warp", "--timeout-ms", "2000"],
                        capture_output=True, text=True, timeout=5)
assert result.returncode == 0 and "title entry returned" in result.stderr, result
data = fixture.read_bytes()
assert data.count(b"kernelx.dll\0") == 1
with tempfile.TemporaryDirectory(prefix="xone-era-cli-") as scratch:
    recording = pathlib.Path(scratch) / "invalid.capture"
    report = pathlib.Path(scratch) / "replay.json"
    recording.write_bytes(b"invalid capture")
    for passes, code in (("0", 2), ("1", 2), ("129", 2), ("invalid", 2), ("2", 1)):
        result = subprocess.run([launcher, "replay", recording, "--system-modules", scratch,
                                 "--report", report, "--passes", passes], capture_output=True, text=True, timeout=5)
        assert result.returncode == code and not report.exists(), result
    result = subprocess.run([launcher, "run", fixture, "--capture-graphics", recording,
                             "--timeout-ms", "2000"], capture_output=True, text=True, timeout=5)
    assert result.returncode == 2 and recording.read_bytes() == b"invalid capture", result
    assert "cannot configure graphics capture" in result.stderr and "title entry returned" not in result.stderr, result
    title = pathlib.Path(scratch) / "missing.exe"
    title.write_bytes(data.replace(b"kernelx.dll\0", b"missing.dll\0"))
    for command in ("check", "run"):
        result = subprocess.run([launcher, command, title], capture_output=True, text=True, timeout=5)
        assert result.returncode == 1, result
        assert "unresolved 2" in result.stdout and "running title" not in result.stdout, result
    for options in (("--stop-on-missing",), ("--stop-on-missing-imports",),
                    ("--stop-on-missing-imports", "--trace-graphics")):
        result = subprocess.run([launcher, "run", title, *options, "--timeout-ms", "2000"],
                                capture_output=True, text=True, timeout=5)
        assert result.returncode == 125, result
        assert "resolved 0, unresolved 2" in result.stdout, result
        assert "unimplemented missing.dll!Sleep" in result.stderr and "; stopped" in result.stderr, result
        assert "raw integer registers (not an ABI signature)" in result.stderr and "thread=" in result.stderr, result
        assert "title entry returned" not in result.stderr, result
result = subprocess.run([loader_tests, "--missing-activation"], capture_output=True, text=True, timeout=5)
assert result.returncode == 125, result
assert "unimplemented activation Xone.Tests.MissingActivation; stopped" in result.stderr, result
result = subprocess.run([loader_tests, "--missing-slot"], capture_output=True, text=True, timeout=5)
assert result.returncode == 125, result
assert "Xone.Tests.MissingSlot" in result.stderr and "raw WinRT integer args 0x11 0x1D" in result.stderr, result
print("era diagnostic CLI: passed")
