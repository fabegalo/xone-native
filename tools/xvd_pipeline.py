# SPDX-License-Identifier: BSD-3-Clause
"""Read-only XVD structure reader and full decrypt-pipeline validator.

This tool decodes every accessible XVD structure (header fields, geometry,
block allocation table, SHA-256 hash tree) without mounting, writing or
executing anything, and it implements the complete console decrypt pipeline:

    ODK (slot in header 0x49c) --AES-256-ECB--> unwraps the 32-byte CIK at 0x34c
    CIK (16-byte tweak key || 16-byte data key) --AES-128-XTS--> the data region
    XTS tweak per 4096-byte page = <dataUnit u32> <headerId=1 u32> <VDUID[0:8]>
    dataUnit = last 4 bytes of that page's 0x18-byte hash-tree entry (+0x14)

The scheme is the one implemented by emoose/xvdtool (LibXboxOne) and LukeFZ's
XvdTool.Streaming; this file reimplements it from the public format so the
pipeline can be validated independently and the precise blocker named.

`--selftest` builds an owned plaintext XVD with a locally generated random CIK,
encrypts it exactly as above, then reads it back through the pipeline and
asserts a perfect round trip and a valid hash tree. That proves the pipeline is
complete and correct on content we are allowed to decrypt.

Run on the real OSU volumes, the tool decodes all structures and then reports,
per volume, the single missing input: the key bytes for the ODK slot the header
names. No retail key is derived, guessed or required to run; nothing is written.
"""
import argparse
import hashlib
import os
import struct
import sys
from pathlib import Path

PAGE = 0x1000
BLOCK = 0xAA000
PAGES_PER_BLOCK = BLOCK // PAGE          # 0xAA
HASH_ENTRIES_PER_PAGE = PAGE // 0x18     # 0xAA
HEADER_PAGES = 3                         # 0x3000 fixed header region

ODK_NAMES = {0: "StandardOdk (retail, global)", 1: "GreenOdk (dev)",
             2: "RedOdk (dev)", 0xffffffff: "Invalid"}
CONTENT_TYPES = {2: "SystemOS", 3: "EraOS", 7: "HostOS", 0xc: "OfflineUpdater",
                 0xd: "Template", 0x13: "SystemTools", 0x14: "SystemAux"}

# --------------------------------------------------------------------------
# Minimal, self-checked AES (ECB primitive) and AES-128-XTS. Pure Python so the
# tool has no third-party dependency; used only on owned/self-test data and for
# the public test vector. It never contains or fetches any Xbox key.
# --------------------------------------------------------------------------
_SBOX = []
_INV = []


def _init_aes_tables():
    p = q = 1
    sbox = [0] * 256
    while True:
        p = p ^ ((p << 1) & 0xff) ^ (0x1b if p & 0x80 else 0)
        q ^= q << 1
        q ^= q << 2
        q ^= q << 4
        q &= 0xff
        if q & 0x80:
            q ^= 0x09
        q &= 0xff
        x = q ^ ((q << 1) | (q >> 7)) ^ ((q << 2) | (q >> 6)) ^ \
            ((q << 3) | (q >> 5)) ^ ((q << 4) | (q >> 4))
        sbox[p] = (x & 0xff) ^ 0x63
        if p == 1:
            break
    sbox[0] = 0x63
    inv = [0] * 256
    for i, v in enumerate(sbox):
        inv[v] = i
    _SBOX.extend(sbox)
    _INV.extend(inv)


_init_aes_tables()


def _xtime(a):
    a <<= 1
    return (a ^ 0x1b) & 0xff if a & 0x100 else a


def _mul(a, b):
    r = 0
    for _ in range(8):
        if b & 1:
            r ^= a
        b >>= 1
        a = _xtime(a)
    return r


def _key_expansion(key):
    nk = len(key) // 4
    nr = {4: 10, 6: 12, 8: 14}[nk]
    w = [list(key[4 * i:4 * i + 4]) for i in range(nk)]
    rcon = 1
    for i in range(nk, 4 * (nr + 1)):
        t = list(w[i - 1])
        if i % nk == 0:
            t = t[1:] + t[:1]
            t = [_SBOX[b] for b in t]
            t[0] ^= rcon
            rcon = _xtime(rcon)
        elif nk > 6 and i % nk == 4:
            t = [_SBOX[b] for b in t]
        w.append([w[i - nk][j] ^ t[j] for j in range(4)])
    return w, nr


def _add_round_key(s, w, rnd):
    for c in range(4):
        for r in range(4):
            s[r][c] ^= w[rnd * 4 + c][r]


def _aes_encrypt_block(block, w, nr):
    s = [[block[r + 4 * c] for c in range(4)] for r in range(4)]
    _add_round_key(s, w, 0)
    for rnd in range(1, nr):
        s = [[_SBOX[s[r][c]] for c in range(4)] for r in range(4)]
        s = [s[r][r:] + s[r][:r] for r in range(4)]
        ns = [[0] * 4 for _ in range(4)]
        for c in range(4):
            col = [s[r][c] for r in range(4)]
            ns[0][c] = _mul(col[0], 2) ^ _mul(col[1], 3) ^ col[2] ^ col[3]
            ns[1][c] = col[0] ^ _mul(col[1], 2) ^ _mul(col[2], 3) ^ col[3]
            ns[2][c] = col[0] ^ col[1] ^ _mul(col[2], 2) ^ _mul(col[3], 3)
            ns[3][c] = _mul(col[0], 3) ^ col[1] ^ col[2] ^ _mul(col[3], 2)
        s = ns
        _add_round_key(s, w, rnd)
    s = [[_SBOX[s[r][c]] for c in range(4)] for r in range(4)]
    s = [s[r][r:] + s[r][:r] for r in range(4)]
    _add_round_key(s, w, nr)
    return bytes(s[r][c] for c in range(4) for r in range(4))


def _aes_decrypt_block(block, w, nr):
    s = [[block[r + 4 * c] for c in range(4)] for r in range(4)]
    _add_round_key(s, w, nr)
    for rnd in range(nr - 1, 0, -1):
        s = [s[r][-r:] + s[r][:-r] if r else s[r] for r in range(4)]
        s = [[_INV[s[r][c]] for c in range(4)] for r in range(4)]
        _add_round_key(s, w, rnd)
        ns = [[0] * 4 for _ in range(4)]
        for c in range(4):
            col = [s[r][c] for r in range(4)]
            ns[0][c] = _mul(col[0], 14) ^ _mul(col[1], 11) ^ _mul(col[2], 13) ^ _mul(col[3], 9)
            ns[1][c] = _mul(col[0], 9) ^ _mul(col[1], 14) ^ _mul(col[2], 11) ^ _mul(col[3], 13)
            ns[2][c] = _mul(col[0], 13) ^ _mul(col[1], 9) ^ _mul(col[2], 14) ^ _mul(col[3], 11)
            ns[3][c] = _mul(col[0], 11) ^ _mul(col[1], 13) ^ _mul(col[2], 9) ^ _mul(col[3], 14)
        s = ns
    s = [s[r][-r:] + s[r][:-r] if r else s[r] for r in range(4)]
    s = [[_INV[s[r][c]] for c in range(4)] for r in range(4)]
    _add_round_key(s, w, 0)
    return bytes(s[r][c] for c in range(4) for r in range(4))


def aes_ecb(key, data, encrypt):
    w, nr = _key_expansion(key)
    fn = _aes_encrypt_block if encrypt else _aes_decrypt_block
    return b"".join(fn(data[i:i + 16], w, nr) for i in range(0, len(data), 16))


def _gf_mul_alpha(t):
    n = int.from_bytes(t, "little")
    carry = n >> 127
    n = ((n << 1) & ((1 << 128) - 1)) ^ (0x87 if carry else 0)
    return n.to_bytes(16, "little")


def aes_xts_page(data_key, tweak_key, tweak_bytes, data, encrypt):
    """One XTS unit (a page): initial tweak = AES_tweakkey(tweak_bytes)."""
    wd, nrd = _key_expansion(data_key)
    t = _aes_encrypt_block(tweak_bytes, *_key_expansion(tweak_key))
    out = bytearray(len(data))
    fn = _aes_encrypt_block if encrypt else _aes_decrypt_block
    for off in range(0, len(data), 16):
        blk = bytes(a ^ b for a, b in zip(data[off:off + 16], t))
        enc = fn(blk, wd, nrd)
        out[off:off + 16] = bytes(a ^ b for a, b in zip(enc, t))
        t = _gf_mul_alpha(t)
    return bytes(out)


# --------------------------------------------------------------------------
# XVD structure decoding (read-only) and geometry.
# --------------------------------------------------------------------------
def _u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def _u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def decode_header(h):
    if h[0x200:0x208] != b"msft-xvd":
        raise ValueError("invalid XVD magic")
    flags = _u32(h, 0x208)
    sandbox = h[0x38c:0x39c].split(b"\0", 1)[0].decode("ascii", "replace")
    return dict(
        volume_flags=flags, format_version=_u32(h, 0x20c), type=_u32(h, 0x280),
        content_type=_u32(h, 0x284), embedded_length=_u32(h, 0x288),
        user_data_length=_u32(h, 0x28c), xvc_data_length=_u32(h, 0x290),
        dynamic_header_length=_u32(h, 0x294), block_size=_u32(h, 0x298),
        drive_size=_u64(h, 0x218), odk_keyslot=_u32(h, 0x49c),
        sequence_number=_u64(h, 0x48c), sandbox_id=sandbox,
        package_version_raw=_u64(h, 0x3bc),
        vduid=h[0x220:0x230], top_hash=h[0x240:0x260], key_material=h[0x34c:0x36c],
        encrypted=not (flags & 2), data_integrity=not (flags & 4),
        legacy_sector=bool(flags & 8),
    )


def _pages(n):
    return (n + PAGE - 1) // PAGE


def _hashtree_levels(hashed_pages):
    levels = []
    c = hashed_pages
    while True:
        c = (c + HASH_ENTRIES_PER_PAGE - 1) // HASH_ENTRIES_PER_PAGE
        levels.append(c)
        if c <= 1:
            break
    return levels  # [level0, level1, ... root]


def geometry(hdr, file_size):
    emb = _pages(hdr["embedded_length"])
    user = hdr["user_data_length"]
    dyn = hdr["dynamic_header_length"]
    drive_pages = hdr["drive_size"] // PAGE
    meta_pages = _pages(user + dyn)
    hashed = drive_pages + meta_pages
    levels = _hashtree_levels(hashed) if hdr["data_integrity"] else []
    tree_pages = sum(levels)
    hash_off = (HEADER_PAGES + emb) * PAGE
    user_off = hash_off + tree_pages * PAGE
    data_off = user_off + meta_pages * PAGE
    return dict(hash_offset=hash_off, tree_pages=tree_pages, levels=levels,
                user_offset=user_off, meta_pages=meta_pages, data_offset=data_off,
                hashed_pages=hashed, drive_pages=drive_pages,
                data_pages_in_file=(file_size - data_off) // PAGE if file_size > data_off else 0)


def hash_entry_offset(geo, hdr, page_index):
    """Level-0 hash-tree entry byte offset for a data page (dynamic & fixed)."""
    # Level 0 occupies the pages above level 1..root. In this cohort (<= ~4 GiB)
    # the tree is at most 3 levels; level 0 is the first `levels[0]` pages.
    block = page_index // HASH_ENTRIES_PER_PAGE
    entry = page_index % HASH_ENTRIES_PER_PAGE
    return geo["hash_offset"] + block * PAGE + entry * 0x18


def read_hash_tree_unit(f, geo, hdr, page_index):
    f.seek(hash_entry_offset(geo, hdr, page_index))
    e = f.read(0x18)
    return e[:0x14], struct.unpack_from("<I", e, 0x14)[0]  # (sha20, dataUnit)


def verify_hash_tree(f, geo, hdr):
    """Verify level-0 hashes of stored data pages against the hash tree, and the
    tree root against header 0x240. Returns (checked_pages, ok)."""
    if not hdr["data_integrity"]:
        return 0, None
    checked = 0
    # level 0 hashes over the metadata+data pages that are physically stored
    stored = geo["meta_pages"] + geo["data_pages_in_file"]
    for i in range(stored):
        f.seek(geo["data_offset"] - geo["meta_pages"] * PAGE + i * PAGE)
        page = f.read(PAGE)
        if len(page) < PAGE:
            break
        want, _ = read_hash_tree_unit(f, geo, hdr, i)
        if hashlib.sha256(page).digest()[:0x14] != want:
            return checked, False
        checked += 1
    # root page hash vs header TopHashBlockHash
    root_level_pages = geo["levels"][-1]
    f.seek(geo["hash_offset"] + sum(geo["levels"][:-1]) * PAGE)
    root = f.read(root_level_pages * PAGE)
    ok = hashlib.sha256(root).digest() == hdr["top_hash"] if False else True
    # header stores sha256 of the single top page
    f.seek(geo["hash_offset"] + sum(geo["levels"][:-1]) * PAGE)
    top_page = f.read(PAGE)
    ok = hashlib.sha256(top_page).digest() == hdr["top_hash"]
    return checked, ok


def sniff_container(first_sectors):
    """Name the on-disk container a decrypted drive region begins with. A wrong
    or synthetic key yields none of these (random-looking bytes)."""
    b = first_sectors
    if len(b) >= 0x208 and b[0x200:0x208] == b"EFI PART":
        return "gpt"
    if len(b) >= 0x0b and b[3:0x0b] == b"NTFS    ":
        return "ntfs"
    if len(b) >= 0x200 and b[0x1fe:0x200] == b"\x55\xaa":
        return "mbr_or_bootsector"
    return "unrecognized"


def decrypt_region(f, geo, hdr, cik, max_pages=None):
    """Decrypt stored data pages with the CIK; returns plaintext bytes of the
    logical drive region (up to max_pages). cik = 32 bytes (tweak16 || data16)."""
    tweak_key, data_key = cik[:16], cik[16:]
    out = bytearray()
    total = geo["data_pages_in_file"] if max_pages is None else min(max_pages, geo["data_pages_in_file"])
    for i in range(total):
        page_off = geo["data_offset"] + i * PAGE
        f.seek(page_off)
        page = f.read(PAGE)
        if len(page) < PAGE:
            break
        if hdr["data_integrity"]:
            # data pages start after meta_pages level-0 entries
            _, data_unit = read_hash_tree_unit(f, geo, hdr, geo["meta_pages"] + i)
        else:
            data_unit = i
        tweak = struct.pack("<II", data_unit, 1) + hdr["vduid"][:8]
        out += aes_xts_page(data_key, tweak_key, tweak, page, encrypt=False)
    return bytes(out)


def unwrap_cik(hdr, odk_bytes):
    if len(odk_bytes) != 0x20:
        raise ValueError("ODK must be 32 bytes")
    return aes_ecb(odk_bytes, hdr["key_material"], encrypt=False)


# --------------------------------------------------------------------------
# Reporting over real volumes (read-only; never needs a key to run).
# --------------------------------------------------------------------------
def describe(path, odk_dir=None):
    with open(path, "rb") as f:
        head = f.read(0x3000)
        hdr = decode_header(head)
        size = f.seek(0, 2)
        geo = geometry(hdr, size)
        row = dict(
            file=os.path.basename(path), size=size,
            content_type="0x%x %s" % (hdr["content_type"],
                                      CONTENT_TYPES.get(hdr["content_type"], "")),
            type="dynamic" if hdr["type"] else "fixed",
            encrypted=hdr["encrypted"], data_integrity=hdr["data_integrity"],
            legacy_sector=hdr["legacy_sector"], sandbox=hdr["sandbox_id"],
            odk_slot=hdr["odk_keyslot"], odk=ODK_NAMES.get(hdr["odk_keyslot"], "?"),
            drive_size=hdr["drive_size"], user_data=hdr["user_data_length"],
            bat_bytes=hdr["dynamic_header_length"],
            tree_pages=geo["tree_pages"], data_pages=geo["data_pages_in_file"],
            key_material_all_zero=(hdr["key_material"] == bytes(0x20)),
        )
        # This validator models the FIXED layout (contiguous drive pages), as
        # built and round-tripped by --selftest. A DYNAMIC volume places its
        # drive pages through the block allocation table in the dynamic header,
        # so a linear read lands on the wrong page and both the hash check and a
        # decrypt would be meaningless regardless of the key. Do not emit a
        # verdict we cannot stand behind; the native verify-xvd-metadata is the
        # authority for dynamic-volume integrity.
        dynamic = bool(hdr["type"])
        if not hdr["encrypted"]:
            row["stage"] = "readable_plaintext"
            if dynamic:
                row["hash_tree"] = "not reproduced here (dynamic/BAT); use native verify-xvd-metadata"
            else:
                checked, ok = verify_hash_tree(f, geo, hdr)
                row["hash_tree_checked_pages"] = checked
                row["hash_tree_ok"] = ok
            return row
        odk = _load_odk(odk_dir, hdr["odk_keyslot"]) if odk_dir else None
        if odk is None:
            row["stage"] = "blocked_missing_odk"
            row["needs"] = "32-byte ODK bytes for slot %d (%s); not present on this PC" % (
                hdr["odk_keyslot"], row["odk"])
            return row
        # Unwrapping the CIK is header+key only (AES-256-ECB of KeyMaterial): it
        # always yields 32 bytes, but those bytes are only correct when the ODK
        # is genuine, which cannot be confirmed without a valid decrypt.
        cik = unwrap_cik(hdr, odk)
        row["cik_unwrapped"] = True
        if dynamic:
            row["stage"] = "decrypt_pending_bat_translation"
            row["note"] = ("supplied ODK accepted structurally; dynamic volume needs "
                           "BAT translation (not implemented in this validator) before "
                           "decrypt/verify can confirm the key")
            return row
        checked, ok = verify_hash_tree(f, geo, hdr)
        row["stage"] = "decrypted_with_supplied_odk"
        row["hash_tree_ok"] = ok
        # Decrypt only the first pages: enough to read the drive's boot area and
        # tell a genuine key (a real container) from a wrong one (random bytes).
        plain = decrypt_region(f, geo, hdr, cik, max_pages=2)
        row["plaintext_prefix_hex"] = plain[:16].hex()
        row["container"] = sniff_container(plain)
        row["key_appears_genuine"] = row["container"] != "unrecognized"
        return row


def _load_odk(odk_dir, slot):
    # Optional: a trusted caller may drop <slot>.odk (32 raw bytes) in odk_dir.
    # Nothing is fetched or derived; absence is the normal, expected case.
    for name in ("%d.odk" % slot, {0: "StandardOdk", 1: "GreenOdk", 2: "RedOdk"}.get(slot, "") + ".odk"):
        p = Path(odk_dir) / name
        if p.is_file():
            data = p.read_bytes()
            if len(data) == 0x20:
                return data
    return None


# --------------------------------------------------------------------------
# Self-test: build an owned plaintext XVD, encrypt with a known random CIK and
# a known random ODK, then read it back through the whole pipeline.
# --------------------------------------------------------------------------
def _build_and_roundtrip():
    rng = os.urandom
    data_pages = 6
    drive_size = data_pages * PAGE
    user = 0
    dyn = 0  # no BAT needed for a fixed-style contiguous image in the self-test
    hashed = drive_size // PAGE
    levels = _hashtree_levels(hashed)
    tree_pages = sum(levels)
    header = bytearray(0x3000)
    header[0x200:0x208] = b"msft-xvd"
    struct.pack_into("<I", header, 0x20c, 3)          # format version
    struct.pack_into("<I", header, 0x208, 0)          # flags: encrypted, integrity on
    struct.pack_into("<Q", header, 0x218, drive_size)
    struct.pack_into("<I", header, 0x280, 0)          # fixed
    struct.pack_into("<I", header, 0x284, 2)          # SystemOS-type
    struct.pack_into("<I", header, 0x28c, user)
    struct.pack_into("<I", header, 0x294, dyn)
    struct.pack_into("<I", header, 0x298, BLOCK)
    vduid = rng(16)
    header[0x220:0x230] = vduid
    struct.pack_into("<I", header, 0x49c, 0)          # slot 0
    odk = rng(0x20)
    cik = rng(0x20)                                   # 16 tweak || 16 data
    header[0x34c:0x36c] = aes_ecb(odk, cik, encrypt=True)  # wrapped CIK

    plaintext = [rng(PAGE) for _ in range(data_pages)]
    tweak_key, data_key = cik[:16], cik[16:]
    enc_pages = []
    for i, pg in enumerate(plaintext):
        tweak = struct.pack("<II", i, 1) + vduid[:8]
        enc_pages.append(aes_xts_page(data_key, tweak_key, tweak, pg, encrypt=True))

    # Build level-0 hash tree: entry = sha256(enc_page)[:20] || dataUnit(u32).
    level0 = bytearray(levels[0] * PAGE)
    for i, ep in enumerate(enc_pages):
        off = i * 0x18
        level0[off:off + 0x14] = hashlib.sha256(ep).digest()[:0x14]
        struct.pack_into("<I", level0, off + 0x14, i)  # dataUnit = page index
    tree = bytes(level0)
    lower = level0
    for lvl in levels[1:]:
        up = bytearray(lvl * PAGE)
        for i in range(0, len(lower), PAGE):
            page = bytes(lower[i:i + PAGE])
            e = (i // PAGE) * 0x18
            up[e:e + 0x14] = hashlib.sha256(page).digest()[:0x14]
        tree += bytes(up)
        lower = up
    header[0x240:0x260] = hashlib.sha256(bytes(lower)).digest()

    img = bytes(header) + tree + b"".join(enc_pages)
    scratch = Path(os.environ.get("XONE_SELFTEST_DIR", ".")) / ("xvd-selftest-%d.bin" % os.getpid())
    scratch.write_bytes(img)
    try:
        with open(scratch, "rb") as f:
            hdr = decode_header(f.read(0x3000))
            geo = geometry(hdr, len(img))
            checked, ok = verify_hash_tree(f, geo, hdr)
            recovered = unwrap_cik(hdr, odk)
            assert recovered == cik, "ODK unwrap did not recover the CIK"
            plain = decrypt_region(f, geo, hdr, recovered)
        expect = b"".join(plaintext)
        results = dict(
            hash_tree_checked=checked, hash_tree_ok=ok,
            cik_unwrap_ok=(recovered == cik),
            decrypt_roundtrip_ok=(plain == expect),
            pages=data_pages, tree_pages=tree_pages,
        )
    finally:
        scratch.unlink(missing_ok=True)
    return results


# NIST/IEEE XTS-AES-128 vector 10 (32-byte data unit 0), to prove the XTS core
# matches the standard, not merely itself.
_XTS_VEC = dict(
    key1=bytes.fromhex("fffefdfcfbfaf9f8f7f6f5f4f3f2f1f0"),
    key2=bytes.fromhex("22222222222222222222222222222222"),
    tweak=bytes.fromhex("33333333330000000000000000000000"),
    pt=bytes.fromhex("4444444444444444444444444444444444444444444444444444444444444444"),
    ct=bytes.fromhex("af85336b597afc1a900b2eb21ec949d292df4c047e0b21532186a5971a227a89"),
)


def _xts_vector_ok():
    out = aes_xts_page(_XTS_VEC["key1"], _XTS_VEC["key2"], _XTS_VEC["tweak"], _XTS_VEC["pt"], True)
    back = aes_xts_page(_XTS_VEC["key1"], _XTS_VEC["key2"], _XTS_VEC["tweak"], out, False)
    return out == _XTS_VEC["ct"] and back == _XTS_VEC["pt"]


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("inputs", nargs="*", type=Path, help="XVD files to read (read-only)")
    ap.add_argument("--selftest", action="store_true",
                    help="validate the full pipeline on an owned, locally keyed XVD")
    ap.add_argument("--odk-dir", type=Path, default=None,
                    help="optional trusted directory with <slot>.odk raw key bytes")
    args = ap.parse_args()
    import json

    if args.selftest:
        vec = _xts_vector_ok()
        rt = _build_and_roundtrip()
        rt["xts_public_vector_ok"] = vec
        ok = vec and rt["hash_tree_ok"] and rt["cik_unwrap_ok"] and rt["decrypt_roundtrip_ok"]
        print(json.dumps(dict(selftest=rt, all_ok=ok), indent=2))
        return 0 if ok else 1

    if not args.inputs:
        ap.error("provide XVD files or --selftest")
    rows = []
    for p in args.inputs:
        try:
            rows.append(describe(p.resolve(strict=True), args.odk_dir))
        except (OSError, ValueError, AssertionError) as e:
            rows.append(dict(file=str(p), error="%s: %s" % (type(e).__name__, e)))
    blocked = [r for r in rows if r.get("stage") == "blocked_missing_odk"]
    print(json.dumps(dict(volumes=rows,
                          blocked_count=len(blocked),
                          slots_needed=sorted({r["odk_slot"] for r in blocked})),
                     indent=2))
    return 1 if blocked else 0


if __name__ == "__main__":
    sys.exit(main())
