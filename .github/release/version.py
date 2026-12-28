"""Match the Native Projects conventional-commit rules before accepting a tag."""
import os
from pathlib import Path
import re
import subprocess

log = subprocess.check_output(["git", "log", "--reverse", "--topo-order", "--format=%s%x1f%b%x1e"],
                              text=True, encoding="utf-8")
major, minor, patch = 0, 0, 0
for record in log.split("\x1e"):
    if "\x1f" not in record:
        continue
    subject, body = record.strip("\n").split("\x1f", 1)
    match = re.match(r"^([a-z]+)(?:\([^)]+\))?(!)?: \S", subject)
    if not match:
        continue
    override = re.search(r"^Release-As: (\d+\.\d+\.\d+)\s*$", body, re.M)
    breaking = match[2] or re.search(r"^BREAKING[ -]CHANGE: ", body, re.M)
    if override:
        new = tuple(map(int, override[1].split(".")))
        assert new > (major, minor, patch)
        major, minor, patch = new
    elif breaking and major:
        major, minor, patch = major + 1, 0, 0
    elif breaking or match[1] == "feat":
        minor, patch = minor + 1, 0
    elif match[1] in ("fix", "perf"):
        patch += 1

base = f"{major}.{minor}.{patch}"
ref = os.environ["GITHUB_REF"]
version = base + "-ci." + os.environ["GITHUB_RUN_NUMBER"]
if ref.startswith("refs/tags/"):
    version = ref.removeprefix("refs/tags/v")
    assert ref == "refs/tags/v" + version
    m = re.fullmatch(re.escape(base) + r"(?:-(preview|alpha|beta|rc)\.[1-9]\d*)?", version)
    assert m and m[1] == 'preview', f"The release version must match {base}"
    channel = {None: "Stable Release", "preview": "Technical Preview", "alpha": "Alpha Release",
               "beta": "Beta Release", "rc": "Release Candidate"}[m[1]]
    for ext in (".md", ".pt-BR.md"):
        notes = Path(f"docs/releases/{version}{ext}").read_text(encoding="utf8")
        assert notes.splitlines()[0] == f"xone-native v{version} — {channel}"
print(version)
