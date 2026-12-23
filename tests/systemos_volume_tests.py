# SPDX-License-Identifier: BSD-3-Clause
"""Exercise the external DiscUtils fixture and existing native bootstrap together."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import appmodel_fixture

repo = Path(__file__).resolve().parents[1]
build, external = (Path(arg).resolve() for arg in sys.argv[1:3])
component = build / "bootstrap_component_ok.exe"
component_sha = hashlib.sha256(component.read_bytes()).hexdigest()


def profile(sha, path="shell/component.exe", identity=component_sha):
    return (f'xboxone-systemos-v1\nprofile "owned-ntfs" "fixture-1" synthetic "{sha}"\n'
            'entry "component"\n'
            f'artifact "component" "fixture-1" "{path}" "{identity}" executable "owned NTFS fixture"\n'
            'bind "component" "kernel32.dll" "host:kernel32" "owned Win32 test component"\n')


def attempt(image, manifest, code, run=False):
    args = [sys.executable, "-B", repo / "tools/systemos_volume.py", "--system-xvd", image,
            "--inspector", build / "xone-native.exe", "--bootstrap", build / "xboxone-systemos.exe",
            "--extractor", external / "XvdTool.Streaming.exe", "--profile", manifest]
    if run:
        args.append("--run")
    proc = subprocess.run(args, capture_output=True, timeout=75)
    assert proc.returncode == code, (proc.returncode, proc.stdout[:1500], proc.stderr[:800])
    return json.loads(proc.stdout)


with tempfile.TemporaryDirectory(prefix="xone-ntfs-test-") as folder:
    root = Path(folder)
    app = root / "owned-app"
    appmodel_fixture.layout(app, build / "appmodel_component.exe")
    template = appmodel_fixture.profile(app, native_imports=True).read_text(encoding="utf-8")
    subprocess.run(["dotnet", external / "OwnedXvdFixture.dll", root, component, app],
                   check=True, timeout=60, stdout=subprocess.PIPE)
    manifest = root / "host.profile"
    for name in ("fixed.xvd", "hashed-fixed.xvd", "dynamic.xvd"):
        image = root / name
        sha = hashlib.sha256(image.read_bytes()).hexdigest()
        manifest.write_text(profile(sha), encoding="utf-8")
        prepared = attempt(image, manifest, 0)
        assert prepared["volumes"][0]["provider"] == "libxboxone-plaintext"
        assert prepared["stage"] == "prepared" and prepared["bootstrap"]["process_id"] == 0
        result = attempt(image, manifest, 0, run=True)
        boot = result["bootstrap"]
        assert result["ntfs_read"] and boot["entry_sha256"] == component_sha
        assert boot["stage"] == "exited" and boot["exit_code"] == 0 and boot["primary_thread_resumed"]
        assert hashlib.sha256(image.read_bytes()).hexdigest() == sha
        print(name, component_sha, boot["stage"], boot["exit_code"], flush=True)
    manifest.write_text(template.replace(app.as_posix() + "/", "app/").replace("a"*64, sha, 1),
                        encoding="utf-8")
    packaged = attempt(image, manifest, 0)["bootstrap"]
    assert packaged["execution_model"] == "appmodel" and packaged["stage"] == "prepared"
    assert packaged["packages"][0]["name"] == "XboxOneNative.OwnedLifecycleTest"
    assert packaged["process_id"] == 0 and not packaged["activation_events"]
    assert not packaged["dashboard_boot_verified"] and not packaged["authentic_frames_observed"]
    print("AppModel package and resources prepared from dynamic NTFS without deployment.")
    for invalid in (profile("0"*64), profile(sha, "../component.exe"),
                    profile(sha, component.as_posix()), profile(sha, "missing.exe")):
        manifest.write_text(invalid, encoding="utf-8")
        assert attempt(image, manifest, 2, run=True)["bootstrap"] is None
    manifest.write_text(profile(sha, identity="0"*64), encoding="utf-8")
    blocked = attempt(image, manifest, 1, run=True)
    assert blocked["stage"] == "blocked" and blocked["bootstrap"]["process_id"] == 0
    print("Source, traversal, absolute path, missing artifact and PE mismatch rejected.")
