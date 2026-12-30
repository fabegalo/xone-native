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

`--selftest` builds an owned DYNAMIC XVD (a real block allocation table with one
allocated block and one unallocated hole) with a locally generated random CIK
and ODK, encrypts it exactly as above, then reads it back through the whole
pipeline: multi-level hash tree, CIK unwrap, BAT translation (logical drive page
-> physical page) and a per-page decrypt round trip. That proves the pipeline is
complete and correct on content we are allowed to decrypt. The same multi-level
hash tree verifies the real OSU volumes (it hashes ciphertext, so it needs no
key); only the ODK-gated decrypt stays blocked.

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


# Hash-tree math, reimplemented verbatim from emoose/xvdtool LibXboxOne
# (XvdMath.CalculateHashBlockNumForBlockNum / CalculateNumberHashPages). The
# upper levels are stored first (the top page is hash block 0); level-0 entries
# for a page follow after them, which is why a naive contiguous offset was wrong
# on real multi-level trees.
_LEVEL_BLOCKS = {1: 0x70E4, 2: 0x4AF768, 3: 0x31C84B10}


def _num_hash_pages(hashed):
    """(tree_pages, level_count) for a hashed-page count (data integrity on)."""
    pages = (hashed + HASH_ENTRIES_PER_PAGE - 1) // HASH_ENTRIES_PER_PAGE
    levels = 1
    if pages > 1:
        res, lvl = 2, 1
        while res > 1:
            res = (hashed + _LEVEL_BLOCKS[lvl] - 1) // _LEVEL_BLOCKS[lvl]
            levels += 1
            pages += res
            lvl += 1
    return pages, levels


def _hash_block_num(block_num, level, hashed, levels):
    """(hash_block, entry_in_block) for a page index at a tree level."""
    def exp(n):
        return 0xAA ** n
    entry = block_num % 0xAA if level == 0 else (block_num // exp(level)) % 0xAA
    if level == 3:
        return 0, entry
    result = block_num // exp(level + 1)
    rem = levels - (level + 1)
    if level == 0 and rem > 0:
        result += (hashed + exp(2) - 1) // exp(2)
        rem -= 1
    if level in (0, 1) and rem > 0:
        result += (hashed + exp(3) - 1) // exp(3)
        rem -= 1
    if rem > 0:
        result += (hashed + exp(4) - 1) // exp(4)
    return result, entry


def geometry(hdr, file_size):
    emb = _pages(hdr["embedded_length"])
    up = _pages(hdr["user_data_length"])
    xvc = _pages(hdr["xvc_data_length"])
    dynp = _pages(hdr["dynamic_header_length"])
    drive_pages = hdr["drive_size"] // PAGE
    hashed = up + xvc + drive_pages
    if hdr["data_integrity"]:
        tree_pages, levels = _num_hash_pages(hashed)
    else:
        tree_pages, levels = 0, 0
    # MutableDataLength (MDU, between embedded XVD and the hash tree) is not
    # exposed by this reader; it is 0 for the OSU volumes and the self-test.
    hash_off = (HEADER_PAGES + emb) * PAGE
    user_off = hash_off + tree_pages * PAGE
    xvc_off = user_off + up * PAGE
    dyn_off = xvc_off + xvc * PAGE
    drive_off = dyn_off + dynp * PAGE
    stored = (file_size - user_off) // PAGE if file_size > user_off else 0
    return dict(hash_offset=hash_off, tree_pages=tree_pages, levels=levels,
                user_offset=user_off, xvc_offset=xvc_off, dyn_offset=dyn_off,
                drive_offset=drive_off, user_pages=up, xvc_pages=xvc,
                dyn_pages=dynp, hashed_pages=hashed, drive_pages=drive_pages,
                stored_pages=stored,
                dyn_phys_index=(dyn_off - user_off) // PAGE)


def hash_entry_offset(geo, page_index, level=0):
    """Byte offset of a page's hash-tree entry (physical page index from the
    start of the hashed region at user_offset)."""
    hb, en = _hash_block_num(page_index, level, geo["hashed_pages"], geo["levels"])
    return geo["hash_offset"] + hb * PAGE + en * 0x18


def read_hash_tree_unit(f, geo, page_index):
    f.seek(hash_entry_offset(geo, page_index))
    e = f.read(0x18)
    return e[:0x14], struct.unpack_from("<I", e, 0x14)[0]  # (sha20, dataUnit)


def verify_hash_tree(f, geo, hdr, limit=None):
    """Verify level-0 hashes of the physically stored pages against the tree,
    and the top page against header 0x240. Key-independent (hashes ciphertext),
    so it validates real encrypted volumes too. Returns (checked_pages, ok)."""
    if not hdr["data_integrity"]:
        return 0, None
    stored = geo["stored_pages"]
    checked = 0
    indices = range(stored) if limit is None else range(0, stored, max(1, stored // limit))
    for i in indices:
        want, _ = read_hash_tree_unit(f, geo, i)
        f.seek(geo["user_offset"] + i * PAGE)
        page = f.read(PAGE)
        if len(page) < PAGE:
            break
        if hashlib.sha256(page).digest()[:0x14] != want:
            return checked, False
        checked += 1
    # The top page is hash block 0; the header stores its full SHA-256.
    f.seek(geo["hash_offset"])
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


def decrypt_page(f, geo, hdr, cik, phys_index):
    """Decrypt one physically stored page (index from user_offset). The per-page
    XTS data unit is the u32 at that page's hash-tree entry +0x14 (page index
    when integrity is off). cik = 32 bytes (tweak16 || data16)."""
    tweak_key, data_key = cik[:16], cik[16:]
    # A wrong key makes the (encrypted) BAT decrypt to garbage, which can point
    # past the stored region; treat an out-of-range page as unreadable.
    if phys_index < 0 or phys_index >= geo["stored_pages"]:
        return b""
    if hdr["data_integrity"]:
        _, data_unit = read_hash_tree_unit(f, geo, phys_index)
    else:
        data_unit = phys_index
    f.seek(geo["user_offset"] + phys_index * PAGE)
    page = f.read(PAGE)
    if len(page) < PAGE:
        return b""
    tweak = struct.pack("<II", data_unit, 1) + hdr["vduid"][:8]
    return aes_xts_page(data_key, tweak_key, tweak, page, encrypt=False)


def read_bat(f, geo, hdr, cik):
    """Decrypt the dynamic-header region and return the raw BAT bytes. The BAT is
    inside the encrypted section, so it needs the valid CIK (one more reason a
    real volume cannot be mapped without the genuine key)."""
    out = bytearray()
    for p in range(geo["dyn_phys_index"], geo["dyn_phys_index"] + geo["dyn_pages"]):
        out += decrypt_page(f, geo, hdr, cik, p)
    return bytes(out)


def logical_drive_page(f, geo, hdr, cik, bat, logical_page):
    """Plaintext of a logical drive page via BAT translation. A BAT entry is the
    starting page (relative to user_offset) of that 0xAA-page block, or
    0xFFFFFFFF for an unallocated hole (reads back as zeros)."""
    block, in_block = divmod(logical_page, PAGES_PER_BLOCK)
    if (block + 1) * 4 > len(bat):
        return bytes(PAGE)
    start = struct.unpack_from("<I", bat, block * 4)[0]
    if start == 0xFFFFFFFF:
        return bytes(PAGE)
    return decrypt_page(f, geo, hdr, cik, start + in_block)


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
            tree_pages=geo["tree_pages"], stored_pages=geo["stored_pages"],
            key_material_all_zero=(hdr["key_material"] == bytes(0x20)),
        )
        # The hash tree hashes the stored (ciphertext) pages, so it verifies
        # without any key, for fixed and dynamic volumes alike. On a ~1.5 GB
        # volume, sample rather than hash every page.
        if hdr["data_integrity"]:
            limit = None if geo["stored_pages"] <= 6000 else 600
            checked, ok = verify_hash_tree(f, geo, hdr, limit=limit)
            row["hash_tree_checked_pages"] = checked
            row["hash_tree_sampled"] = limit is not None
            row["hash_tree_ok"] = ok
        if not hdr["encrypted"]:
            row["stage"] = "readable_plaintext"
            return row
        odk = _load_odk(odk_dir, hdr["odk_keyslot"]) if odk_dir else None
        if odk is None:
            # Every structure is decoded and the integrity tree verifies; the one
            # missing input is the ODK bytes. The BAT itself is inside the
            # encrypted region, so even logical mapping is gated by this key.
            row["stage"] = "blocked_missing_odk"
            row["needs"] = "32-byte ODK bytes for slot %d (%s); not present on this PC" % (
                hdr["odk_keyslot"], row["odk"])
            return row
        # A key was supplied: unwrap the CIK, read the BAT, map a logical drive
        # page and sniff its container. A genuine key yields a real filesystem;
        # a wrong/synthetic one yields random bytes.
        cik = unwrap_cik(hdr, odk)
        row["cik_unwrapped"] = True
        bat = read_bat(f, geo, hdr, cik)
        boot = logical_drive_page(f, geo, hdr, cik, bat, 0)
        row["stage"] = "decrypted_with_supplied_odk"
        row["container"] = sniff_container(boot)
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
def _build_tree(enc_pages, hashed, levels):
    """Build the hash tree exactly as the reader expects: upper levels first
    (top page is hash block 0), each stored page's level-0 entry = sha256[:0x14]
    || dataUnit(u32=page index). Returns (tree_bytes, top_hash)."""
    counts = [(hashed + 0xAA ** (j + 1) - 1) // 0xAA ** (j + 1) for j in range(levels)]
    tree_pages = sum(counts)
    start = [sum(counts[k] for k in range(j + 1, levels)) for j in range(levels)]
    tree = bytearray(tree_pages * PAGE)
    for i, ep in enumerate(enc_pages):             # level 0
        off = (start[0] + i // 0xAA) * PAGE + (i % 0xAA) * 0x18
        tree[off:off + 0x14] = hashlib.sha256(ep).digest()[:0x14]
        struct.pack_into("<I", tree, off + 0x14, i)
    for j in range(1, levels):                     # parents hash child pages
        for p in range(counts[j - 1]):
            page = bytes(tree[(start[j - 1] + p) * PAGE:(start[j - 1] + p + 1) * PAGE])
            off = (start[j] + p // 0xAA) * PAGE + (p % 0xAA) * 0x18
            tree[off:off + 0x14] = hashlib.sha256(page).digest()[:0x14]
    return bytes(tree), hashlib.sha256(bytes(tree[:PAGE])).digest()


def _build_and_roundtrip():
    """Build an owned DYNAMIC XVD with a real BAT (one allocated block, one
    unallocated hole), encrypt it exactly as the console does, then read it back
    through the whole pipeline: hash tree, CIK unwrap, BAT translation and a
    per-page decrypt round trip. No real key is used or needed."""
    rng = os.urandom
    drive_blocks = 2                                  # block 0 allocated, block 1 a hole
    drive_pages = drive_blocks * PAGES_PER_BLOCK
    drive_size = drive_pages * PAGE
    bat_len = drive_blocks * 4
    dyn_pages = _pages(bat_len)
    hashed = drive_pages                              # user = xvc = 0
    tree_pages, levels = _num_hash_pages(hashed)

    header = bytearray(0x3000)
    header[0x200:0x208] = b"msft-xvd"
    struct.pack_into("<I", header, 0x20c, 3)
    struct.pack_into("<I", header, 0x208, 0)          # encrypted, integrity on
    struct.pack_into("<Q", header, 0x218, drive_size)
    struct.pack_into("<I", header, 0x280, 1)          # dynamic
    struct.pack_into("<I", header, 0x284, 2)          # SystemOS-type
    struct.pack_into("<I", header, 0x294, bat_len)    # dynamic header (BAT) length
    struct.pack_into("<I", header, 0x298, BLOCK)
    vduid = rng(16)
    header[0x220:0x230] = vduid
    struct.pack_into("<I", header, 0x49c, 0)          # slot 0
    odk = rng(0x20)
    cik = rng(0x20)
    header[0x34c:0x36c] = aes_ecb(odk, cik, encrypt=True)

    # Physical stored layout from user_offset: [BAT page(s)] [block 0's 0xAA pages].
    # BAT entries are start pages relative to user_offset; block 1 is a hole.
    first_dynamic_page = dyn_pages
    bat = bytearray(dyn_pages * PAGE)
    struct.pack_into("<I", bat, 0, first_dynamic_page)  # block 0 -> allocated
    struct.pack_into("<I", bat, 4, 0xFFFFFFFF)          # block 1 -> hole

    boot = bytearray(PAGE)                              # logical drive page 0
    boot[3:0x0b] = b"NTFS    "
    boot[0x1fe:0x200] = b"\x55\xaa"
    marker = rng(PAGE)                                 # logical drive page 5
    block0 = [bytes(boot), rng(PAGE), rng(PAGE), rng(PAGE), rng(PAGE), bytes(marker)]
    block0 += [rng(PAGE) for _ in range(PAGES_PER_BLOCK - len(block0))]
    plain_pages = [bytes(bat)] + block0                # physical order

    tweak_key, data_key = cik[:16], cik[16:]
    enc_pages = []
    for i, pg in enumerate(plain_pages):
        tweak = struct.pack("<II", i, 1) + vduid[:8]   # dataUnit = physical index
        enc_pages.append(aes_xts_page(data_key, tweak_key, tweak, pg, encrypt=True))

    tree, top = _build_tree(enc_pages, hashed, levels)
    header[0x240:0x260] = top
    img = bytes(header) + tree + b"".join(enc_pages)

    scratch = Path(os.environ.get("XONE_SELFTEST_DIR", ".")) / ("xvd-selftest-%d.bin" % os.getpid())
    scratch.write_bytes(img)
    try:
        with open(scratch, "rb") as f:
            hdr = decode_header(f.read(0x3000))
            geo = geometry(hdr, len(img))
            checked, ok = verify_hash_tree(f, geo, hdr)
            recovered = unwrap_cik(hdr, odk)
            read_bat_bytes = read_bat(f, geo, hdr, recovered)
            lp0 = logical_drive_page(f, geo, hdr, recovered, read_bat_bytes, 0)
            lp5 = logical_drive_page(f, geo, hdr, recovered, read_bat_bytes, 5)
            hole = logical_drive_page(f, geo, hdr, recovered, read_bat_bytes,
                                      PAGES_PER_BLOCK)   # first page of block 1
        results = dict(
            volume="dynamic", tree_pages=tree_pages, levels=levels,
            stored_pages=geo["stored_pages"],
            hash_tree_checked=checked, hash_tree_ok=ok,
            cik_unwrap_ok=(recovered == cik),
            bat_read_ok=(read_bat_bytes[:8] == bytes(bat[:8])),
            bat_translation_ok=(lp0 == bytes(boot) and lp5 == bytes(marker)),
            hole_reads_zero=(hole == bytes(PAGE)),
            container_via_bat=sniff_container(lp0),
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
        ok = (vec and rt["hash_tree_ok"] and rt["cik_unwrap_ok"] and rt["bat_read_ok"]
              and rt["bat_translation_ok"] and rt["hole_reads_zero"]
              and rt["container_via_bat"] == "ntfs")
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
