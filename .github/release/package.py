"""Package and exercise the installed Windows x64 files, outside the build."""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess as sp
import tempfile
from zipfile import ZipFile, ZIP_DEFLATED

project = "xone-native"
root = Path(".local/distribution").resolve()
out = Path(".local/artifacts").resolve()
out.mkdir(exist_ok=False)
version = os.environ["PROJECT_VERSION"]
archive = out / f"{project}-{version}-windows-x64.zip"
required = ["LICENSE", "README.md", "README.pt-BR.md", "msvcp140.dll", "vcruntime140.dll",
            project + ".exe", "xone-launcher.exe", "xone-era.exe", "xone-era-tls.dll", "xone-era-tls-1.dll",
            "xone-era-tls-2.dll", "tools/python/python.exe", "tools/python/LICENSE.txt",
            "tools/era_runtime.py", "tools/systemos_shell.py", "tools/winrt_metadata.py",
            "shell/xone_shell_provider.dll"]
for item in required:
    if not (root / item).is_file() or not (root / item).stat().st_size:
        raise ValueError(f"Missing file: {item}")


def digest(file):
    with file.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


files = {}
for file in sorted(root.rglob("*")):
    name = file.relative_to(root).as_posix()
    if file.is_symlink() or file.is_junction():
        raise ValueError(name)
    if not file.is_file():
        continue
    if file.suffix.lower() in {".xbe", ".xvd", ".xvc", ".iso", ".pdb", ".pyc", ".rom", ".dmp"}:
        raise ValueError(name)
    if file.suffix.lower() in {".exe", ".dll", ".pyd"}:
        with file.open("rb") as f:
            assert f.read(2) == b"MZ", name
            f.seek(60)
            f.seek(struct.unpack("<I", f.read(4))[0])
            assert f.read(6) == b"PE\0\0\x64\x86", name
    files[name] = digest(file)
manifest = {"project": project, "version": version, "target": "windows-x64",
            "commit": os.environ["GITHUB_SHA"], "ref": os.environ["GITHUB_REF"],
            "run": os.environ["GITHUB_RUN_ID"], "sha256": files}
with ZipFile(archive, "x", ZIP_DEFLATED, compresslevel=5) as z:
    for name in files:
        z.write(root / name, name)
    z.writestr("package.json", json.dumps(manifest, indent=2))
with tempfile.TemporaryDirectory(prefix="Native clean ") as new:
    dest = Path(new) / "Console x64"
    with ZipFile(archive) as z:
        z.extractall(dest)
    assert json.loads((dest / "package.json").read_text()) == manifest
    assert {p.relative_to(dest).as_posix(): digest(p) for p in dest.rglob("*")
            if p.is_file() and p != dest / "package.json"} == files
    env = dict(os.environ, PYTHONHOME="missing", PYTHONPATH="missing",
               PATH=os.path.join(os.environ["SystemRoot"], "System32"),
               XONE_NATIVE_HOME=str(Path(new) / "profile"))

    def invoke(name, *args, stdin=""):
        result = sp.run([dest / name, *args], cwd=new, env=env, timeout=120,
                        input=stdin.encode(), stdout=sp.PIPE, stderr=sp.STDOUT)
        if result.returncode:
            raise RuntimeError((name, result.returncode, result.stdout[-2000:]))
        return result.stdout.decode("utf-8", "replace")

    assert invoke(project + ".exe", "--version").strip() == version
    invoke("xone-launcher.exe", "--check")
    assert "usage:" in invoke("tools/python/python.exe", "-I", "-B",
                              str(dest / "tools/systemos_shell.py"), "--help")
    invoke("tools/python/python.exe", "-I", "-B", str(dest / "tools/era_runtime.py"), "--probe")
    invoke("xone-native.exe", "profile", "Preview")
    assert Path(env["XONE_NATIVE_HOME"]).is_dir()
(archive.parent / (archive.name + ".sha256")).write_text(digest(archive) + "  " + archive.name + "\n")
print(f"Verified {archive.name}, {len(files)} files")
