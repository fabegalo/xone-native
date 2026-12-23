# SPDX-License-Identifier: BSD-3-Clause
"""Prepare SystemOS from one extracted OSU or a pinned readable SystemOS XVD.

The external extractor is a separate process. The host profile is trusted input,
never discovered on the guest disk. Its artifact paths are relative to the NTFS
root and its source_sha256 is the complete system.xvd digest.
"""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from study_update_zip import digest
from systemos_preflight import SYSTEM_VOLUMES


def inspect_volume(path, inspector):
    report = json.loads(subprocess.check_output(
        [inspector, "inspect", path, "--json"], timeout=30))
    if report["kind"] != "xvd" or report["format_version"] != 3:
        raise ValueError("expected XVD version 3")
    with path.open("rb") as stream:
        sha = digest(stream)
    result = dict(member=path.name, sha256=sha, content_type=report["content_type"],
                  revision=f'{report["package_version_raw"]:016x}',
                  encrypted=not bool(report["volume_flags"] & 2))
    if result["encrypted"]:
        result["layout"] = json.loads(subprocess.check_output(
            [inspector, "verify-xvd-metadata", path], timeout=60))
    return result


def inspect_osu(folder, inspector):
    # Pin the system set by actual content, not by the directory label.
    catalog = Path(__file__).resolve().parents[1] / "docs/research/osu-packages.metadata.json"
    sources = json.loads(catalog.read_text("utf-8-sig"))["sources"]
    update = folder / "$SystemUpdate"
    volumes = []
    for name, (kind, role, _) in SYSTEM_VOLUMES.items():
        path = update / name
        if not path.exists():
            continue
        if path.resolve().parent != update.resolve() or not path.is_file():
            raise ValueError("redirected or invalid OSU input")
        volume = inspect_volume(path, inspector)
        if volume["content_type"] != kind:
            raise ValueError("unexpected system volume role")
        volumes.append(dict(volume, role=role))
    actual = {v["member"]: v["sha256"] for v in volumes}
    if "system.xvd" not in actual or len({v["revision"] for v in volumes}) != 1:
        raise ValueError("missing boot volume or mixed SystemOS revisions")
    matches = []
    for source in sources:
        expected = {Path(item["path"]).name.lower(): item["sha256"] for item in source["files"]
                    if Path(item["path"]).name.lower() in SYSTEM_VOLUMES}
        if expected == actual:
            matches.append(source["source_name"])
    if not matches:
        raise ValueError("incomplete or unrecognized OSU system volume set")
    return update / "system.xvd", volumes, matches


def boot(args):
    inspector = args.inspector.resolve(strict=True)
    if args.osu:
        source, volumes, matches = inspect_osu(args.osu.resolve(strict=True), inspector)
    else:
        source = args.system_xvd.resolve(strict=True)
        volumes = [inspect_volume(source, inspector)]
        if volumes[0]["content_type"] != 2:
            raise ValueError("expected a SystemOS boot volume")
        matches = []
    report = dict(volumes=volumes, matching_system_sets=matches,
                  publisher_verified=False, ntfs_read=False, bootstrap=None)
    if args.extractor:
        tool = args.extractor.resolve(strict=True)
        for volume in volumes:
            path = source.parent / volume["member"]
            info = json.loads(subprocess.check_output(
                [tool, "systemos-provider", path], timeout=120))
            if (info.get("schema") != 1 or info.get("disk_opened") is not False or
                    any(info.get(k) != volume[k] for k in ("sha256", "encrypted", "content_type"))):
                raise ValueError("extractor and native inspector disagree on source")
            if volume["encrypted"] and info.get("sector_bytes") != volume["layout"]["sector_bytes"]:
                raise ValueError("inconsistent sector size")
            volume["provider"] = info["provider"]
    if any(v["encrypted"] and not v.get("provider") for v in volumes):
        return 1, dict(report, stage="blocked", reason="encrypted_systemos_storage")
    if len(volumes) != 1:
        return 1, dict(report, stage="blocked", reason="multi_volume_export_unavailable")
    if args.extractor and not volumes[0]["provider"]:
        return 1, dict(report, stage="blocked", reason="unsupported_systemos_disk")
    if not (args.extractor and args.profile and args.bootstrap):
        raise ValueError("readable input needs --extractor, --profile and --bootstrap")
    profile = args.profile.resolve(strict=True)
    bootstrap = args.bootstrap.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="xone-volume-") as scratch:
        export = Path(scratch) / "ntfs"
        extraction = subprocess.run([tool, "extract", source, "-o", export],
                                     capture_output=True, timeout=180)
        if extraction.returncode or not export.is_dir():
            return 1, dict(report, stage="blocked", reason="ntfs_export_failed",
                           extractor_exit=extraction.returncode)
        report["ntfs_read"] = True
        command = "run-volume" if args.run else "prepare-volume"
        proc = subprocess.run([bootstrap, command, profile, source, export],
                              capture_output=True, timeout=60)
        if proc.returncode not in (0, 1):
            return 2, dict(report, stage="invalid", reason=proc.stderr.decode(errors="replace").strip())
        result = json.loads(proc.stdout)
        if result["source_sha256"] != volumes[0]["sha256"]:
            raise ValueError("bootstrap input changed")
        return proc.returncode, dict(report, stage=result["stage"], bootstrap=result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--osu", type=Path, help="one folder containing $SystemUpdate")
    source.add_argument("--system-xvd", type=Path)
    parser.add_argument("--inspector", required=True, type=Path)
    parser.add_argument("--bootstrap", type=Path)
    parser.add_argument("--extractor", type=Path)
    parser.add_argument("--profile", type=Path, help="externally audited bootstrap profile")
    parser.add_argument("--run", action="store_true", help="explicitly run the pinned profile after preparation")
    try:
        status, report = boot(parser.parse_args())
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        status, report = 2, dict(stage="invalid", reason=str(exc))
    print(json.dumps(report, indent=2))
    return status


if __name__ == "__main__":
    sys.exit(main())
