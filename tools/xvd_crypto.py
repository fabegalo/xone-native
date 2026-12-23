# SPDX-License-Identifier: BSD-3-Clause
"""Read-only, identity-bound data-unit probes for extracted XVDs.

Optional dependency: cryptography. A trusted caller supplies the effective
AES-XTS key, unit location, tweak and independent plaintext SHA-256 per volume.
No key discovery, license handling, automatic XVD mapping or disk mounting.
CLI output never includes plaintext, key material or tweaks.
"""
import argparse
from dataclasses import dataclass, field
import hashlib
import hmac
import json
from pathlib import Path, PurePosixPath
import subprocess
import sys

from study_update_zip import PROBE_SIZE, digest


@dataclass(frozen=True)
class Unit:
    volume_sha256: str
    offset: int
    size: int
    key: bytes = field(repr=False)
    tweak: bytes = field(repr=False)
    plaintext_sha256: bytes = field(repr=False)


class XtsProvider:
    """A single authorized data unit per volume, not a full disk decoder."""

    def __init__(self, units=()):
        self._units = {}
        for unit in units:
            if (len(unit.volume_sha256) != 64 or
                    bytes.fromhex(unit.volume_sha256).hex() != unit.volume_sha256 or
                    unit.volume_sha256 in self._units or
                    type(unit.size) is not int or unit.size not in (512, 4096) or
                    type(unit.offset) is not int or unit.offset < 0x3000 or unit.offset % unit.size or
                    len(unit.key) not in (32, 64) or len(unit.tweak) != 16 or
                    len(unit.plaintext_sha256) != 32):
                raise ValueError("invalid or duplicate unit binding")
            self._units[unit.volume_sha256] = unit

    def read_verified(self, stream, volume_sha256, length):
        unit = self._units.get(volume_sha256)
        if unit is None:
            return None
        if unit.offset + unit.size > length:
            raise ValueError("unit outside volume")
        stream.seek(unit.offset)
        ciphertext = stream.read(unit.size)
        if len(ciphertext) != unit.size:
            raise ValueError("truncated data unit")
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        context = Cipher(algorithms.AES(unit.key), modes.XTS(unit.tweak)).decryptor()
        clear = context.update(ciphertext) + context.finalize()
        # XTS alone does not authenticate the data or detect a wrong key.
        if not hmac.compare_digest(hashlib.sha256(clear).digest(), unit.plaintext_sha256):
            raise ValueError("plaintext verification failed")
        return clear


def probe(path, reference, inspector, provider):
    with path.open("rb") as stream:
        size = stream.seek(0, 2)
        stream.seek(0)
        prefix = stream.read(PROBE_SIZE)
        if (size != reference["size"] or len(prefix) != PROBE_SIZE or
                hashlib.sha256(prefix).hexdigest() != reference["prefix_sha256"]):
            raise ValueError("unrecognized volume prefix or size")
        result = subprocess.run([str(inspector), "inspect-xvd-header", str(size), "--json"],
                                input=prefix, capture_output=True, check=True, timeout=15)
        info = json.loads(result.stdout)
        if info["kind"] != "xvd" or info != reference["inspection"]:
            raise ValueError("XVD header differs from reference")
        stream.seek(0)
        identity = digest(stream)
        if identity != reference["sha256"]:
            raise ValueError("volume hash mismatch")
        if info["volume_flags"] & 2:
            state = "encryption_disabled_by_header"
        else:
            clear = provider.read_verified(stream, identity, size)
            state = "missing_authorized_unit" if clear is None else "verified_one_unit"
        return dict(volume_sha256=identity, content_type=info["content_type"], state=state)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="directory containing extracted OSU1, OSU2 and OSU3")
    parser.add_argument("--inspector", type=Path, required=True)
    parser.add_argument("--bindings-stdin", action="store_true",
                        help="trusted private pipe with JSON array of Unit fields; bytes as hex")
    args = parser.parse_args()
    try:
        units = []
        if args.bindings_stdin:
            if sys.stdin.isatty():
                raise ValueError("private pipe required")
            raw = sys.stdin.buffer.read(65537)
            if len(raw) > 65536:
                raise ValueError("oversized input")
            for row in json.loads(raw):
                units.append(Unit(row["volume_sha256"], row["offset"], row["size"],
                                  bytes.fromhex(row["key"]), bytes.fromhex(row["tweak"]),
                                  bytes.fromhex(row["plaintext_sha256"])))
        provider = XtsProvider(units)
        project = Path(__file__).resolve().parents[1]
        catalog = json.loads((project / "docs/research/osu-packages.metadata.json").read_text("utf-8-sig"))
        inspector = args.inspector.resolve(strict=True)
        root = args.root.resolve(strict=True)
        rows = []
        for source in catalog["sources"]:
            label = Path(source["source_name"]).stem
            for member in source["files"]:
                name = PurePosixPath(member["path"])
                if name.suffix.lower() != ".xvd":
                    continue
                path = root / label / name
                if not path.resolve(strict=True).is_relative_to(root):
                    raise ValueError("outside input root")
                rows.append(dict(osu=label, member=str(name), **probe(path, member, inspector, provider)))
        if not rows or {u.volume_sha256 for u in units} - {r["volume_sha256"] for r in rows}:
            raise ValueError("empty or unmatched input")
    except (OSError, ImportError, KeyError, TypeError, ValueError, subprocess.SubprocessError,
            RecursionError) as error:
        # Never echo input exceptions containing private binding values.
        print("XVD probe failed:", type(error).__name__, file=sys.stderr)
        return 2
    print(json.dumps(dict(volumes=rows, mounted=False, executed=False), indent=2))
    return int(any(row["state"] == "missing_authorized_unit" for row in rows))


if __name__ == "__main__":
    sys.exit(main())
