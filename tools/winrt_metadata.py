# SPDX-License-Identifier: BSD-3-Clause
"""WinRT metadata reader (ECMA-335) and interface-table generator for the shell provider.

Reads the .winmd files of the user's own console image. The generated table is local
output, like every other artifact derived from console files.
"""
import hashlib
import struct
import uuid

MAX_METHODS, MAX_SLOT = 128, 15  # provider.cpp: max_methods, max_slot
S, G, B = "S", "G", "B"  # string, GUID and blob heap indexes


class T(int):
    """Simple index into one metadata table."""


# Coded indexes: tag bits and the tables they may address.
CODED = {
    "TypeDefOrRef": (2, [2, 1, 27]), "HasConstant": (2, [4, 8, 23]),
    "HasCustomAttribute": (5, [6, 4, 1, 2, 8, 9, 10, 0, 14, 23, 20, 17, 26, 27, 32, 35, 38, 39, 40, 42, 44, 43]),
    "HasFieldMarshal": (1, [4, 8]), "HasDeclSecurity": (2, [2, 6, 32]), "MemberRefParent": (3, [2, 1, 26, 6, 27]),
    "HasSemantics": (1, [23, 20]), "MethodDefOrRef": (1, [6, 10]), "MemberForwarded": (1, [4, 6]),
    "Implementation": (2, [38, 35, 39]), "CustomAttributeType": (3, [99, 99, 6, 10, 99]),
    "ResolutionScope": (2, [0, 26, 35, 1]), "TypeOrMethodDef": (1, [2, 6])}
SCHEMA = {
    0: [2, S, G, G, G], 1: ["ResolutionScope", S, S], 2: [4, S, S, "TypeDefOrRef", T(4), T(6)], 4: [2, S, B],
    6: [4, 2, 2, S, B, T(8)], 8: [2, 2, S], 9: [T(2), "TypeDefOrRef"], 10: ["MemberRefParent", S, B],
    11: [2, "HasConstant", B], 12: ["HasCustomAttribute", "CustomAttributeType", B], 13: ["HasFieldMarshal", B],
    14: [2, "HasDeclSecurity", B], 15: [2, 4, T(2)], 16: [4, T(4)], 17: [B], 18: [T(2), T(20)],
    20: [2, S, "TypeDefOrRef"], 21: [T(2), T(23)], 23: [2, S, B], 24: [2, T(6), "HasSemantics"],
    25: [T(2), "MethodDefOrRef", "MethodDefOrRef"], 26: [S], 27: [B], 28: [2, "MemberForwarded", S, T(26)],
    29: [4, T(4)], 32: [4, 2, 2, 2, 2, 4, B, S, S], 33: [4], 34: [4, 4, 4], 35: [2, 2, 2, 2, 4, B, S, S, B],
    36: [4, T(35)], 37: [4, 4, 4, T(35)], 38: [4, S, B], 39: [4, 4, S, S, "Implementation"],
    40: [4, 4, S, "Implementation"], 41: [T(2), T(2)], 42: [2, 2, "TypeOrMethodDef", S],
    43: ["MethodDefOrRef", B], 44: [T(42), "TypeDefOrRef"]}
PRIMITIVES = {2: "b", 3: "c", 4: "i1", 5: "u1", 6: "i2", 7: "u2", 8: "i4", 9: "u4", 10: "i8", 11: "u8",
              12: "f4", 13: "f8", 14: "s", 28: "o"}


class _File:
    def __init__(self, data):
        self.data = b = data
        u16 = lambda o: struct.unpack_from("<H", b, o)[0]
        u32 = lambda o: struct.unpack_from("<I", b, o)[0]
        if b[:2] != b"MZ":
            raise ValueError("not a WinRT metadata image")
        pe = u32(60)
        optional = pe + 24
        directories = optional + (112 if u16(optional) == 0x20B else 96)
        table = optional + u16(pe + 20)
        sections = [struct.unpack_from("<IIII", b, table + 40 * i + 8) for i in range(u16(pe + 6))]
        offset = lambda rva: next(raw + rva - va for size, va, raw_size, raw in sections if va <= rva < va + max(size, raw_size))
        root = offset(u32(offset(u32(directories + 14 * 8)) + 8))
        at = root + 16 + u32(root + 12)
        count = u16(at + 2)
        at += 4
        streams = {}
        for _ in range(count):
            start = u32(at)
            at += 8
            end = b.index(b"\0", at)
            streams[b[at:end].decode()] = root + start
            at += (end - at + 4) // 4 * 4
        self.strings, self.blobs = streams["#Strings"], streams["#Blob"]
        base = streams.get("#~", streams.get("#-"))
        heaps = b[base + 6]
        valid = struct.unpack_from("<Q", b, base + 8)[0]
        at = base + 24
        rows = {}
        for i in range(64):
            if valid >> i & 1:
                rows[i] = u32(at)
                at += 4

        def width(column):
            if isinstance(column, T):
                return 4 if rows.get(int(column), 0) > 65535 else 2
            if isinstance(column, int):
                return column
            if column in (S, G, B):
                return 4 if heaps >> (S, G, B).index(column) & 1 else 2
            bits, tables = CODED[column]
            return 4 if max(rows.get(x, 0) for x in tables) >= 1 << (16 - bits) else 2
        self.tables = {}
        for i in sorted(rows):
            row = struct.Struct("<" + "".join("H" if width(c) == 2 else "I" for c in SCHEMA[i]))
            self.tables[i] = [row.unpack_from(b, at + row.size * k) for k in range(rows[i])]
            at += row.size * rows[i]

    def string(self, index):
        start = self.strings + index
        return self.data[start:self.data.index(b"\0", start)].decode()

    def blob(self, index):
        size, at = _compressed(self.data, self.blobs + index)
        return self.data[at:at + size]


def _compressed(b, at):
    first = b[at]
    if first < 0x80:
        return first, at + 1
    if first < 0xC0:
        return (first & 0x3F) << 8 | b[at + 1], at + 2
    return (first & 0x1F) << 24 | b[at + 1] << 16 | b[at + 2] << 8 | b[at + 3], at + 4


class Metadata:
    """types[full name] = kind, methods, impl, guid, act, st, fields. Earlier files win."""

    def __init__(self, paths):
        self.types = {}
        for path in paths:
            self._load(_File(path.read_bytes()))

    def _load(self, m):
        t = m.tables
        typedefs, methods = t[2], t.get(6, [])
        full = lambda space, name: (m.string(space) + "." if space else "") + m.string(name)

        def reference(coded):
            tag, i = coded & 3, (coded >> 2) - 1
            if tag == 0:
                return "t", full(typedefs[i][2], typedefs[i][1])
            if tag == 1:
                return "t", full(t[1][i][2], t[1][i][1])
            return signature(m.blob(t[27][i][0]), [0])

        def number(b, p):
            value, p[0] = _compressed(b, p[0])
            return value

        def signature(b, p):
            e = b[p[0]]
            p[0] += 1
            if e == 1:
                return "p", "v"
            if e in PRIMITIVES:
                return "p", PRIMITIVES[e]
            if e in (0x11, 0x12):
                return reference(number(b, p))
            if e == 0x13:
                return "var", number(b, p)
            if e == 0x15:
                p[0] += 1
                name = reference(number(b, p))[1]
                return "g", name, tuple(signature(b, p) for _ in range(number(b, p)))
            if e == 0x1D:
                return "a", signature(b, p)
            if e == 0x10:
                return "r", signature(b, p)
            if e in (0x1F, 0x20):
                number(b, p)
                return signature(b, p)
            if e in (0x0F, 0x18, 0x19):
                return "p", "u8"
            raise ValueError("unsupported metadata element " + hex(e))

        parent = lambda member: reference((member >> 3) << 2 | {0: 0, 1: 1, 4: 2}[member & 7])[1]
        attributes, defaults = {}, set()
        for owner, kind, value in t.get(12, []):
            i = (kind >> 3) - 1
            if owner & 31 == 3:
                if kind & 7 == 3:
                    name = parent(t[10][i][0])
                else:
                    name = next(full(x[2], x[1]) for j, x in enumerate(typedefs)
                                if x[5] - 1 <= i < (typedefs[j + 1][5] - 1 if j + 1 < len(typedefs) else 1 << 30))
                attributes.setdefault((owner >> 5) - 1, []).append((name.split(".")[-1], m.blob(value)))
            elif owner & 31 == 5 and kind & 7 == 3 and parent(t[10][i][0]).endswith("DefaultAttribute"):
                defaults.add((owner >> 5) - 1)
        implements = {}
        for i, (owner, interface) in enumerate(t.get(9, [])):
            implements.setdefault(owner - 1, []).append((i not in defaults, reference(interface)))
        for i, row in enumerate(typedefs):
            following = typedefs[i + 1] if i + 1 < len(typedefs) else (0, 0, 0, 0, len(t.get(4, [])) + 1, len(methods) + 1)
            base = reference(row[3])[1] if row[3] >> 2 else ""
            kind = "interface" if row[0] & 0x20 else {"System.Enum": "enum", "System.ValueType": "struct",
                                                      "System.MulticastDelegate": "delegate"}.get(base, "class")
            members = []
            for j in range(row[5] - 1, following[5] - 1):
                method = methods[j]
                blob, p = m.blob(method[4]), [1]
                count = number(blob, p)
                result = signature(blob, p)
                parameters = [signature(blob, p) for _ in range(count)]
                last = methods[j + 1][5] if j + 1 < len(methods) else len(t.get(8, [])) + 1
                flags = {t[8][k][1]: t[8][k][0] for k in range(method[5] - 1, last - 1)}
                members.append((m.string(method[3]), result, [(x, flags.get(n + 1, 1)) for n, x in enumerate(parameters)]))
            fields = [signature(m.blob(t[4][j][2]), [1]) for j in range(row[4] - 1, following[4] - 1)
                      if kind != "enum" or not t[4][j][0] & 0x10]
            guid, activatable, static = None, [], []
            for name, value in attributes.get(i, []):
                if name == "GuidAttribute":
                    a, b, c, *d = struct.unpack_from("<IHH8B", value, 2)
                    guid = uuid.UUID(fields=(a, b, c, d[0], d[1], int.from_bytes(bytes(d[2:]), "big")))
                if name in ("ActivatableAttribute", "StaticAttribute", "ComposableAttribute"):
                    size = value[2]
                    text = value[3:3 + size]
                    named = 0 < size < 0xFF and all(32 < x < 127 for x in text) and b"." in text
                    (static if name == "StaticAttribute" else activatable).append(text.decode().split(",")[0] if named else None)
            self.types.setdefault(full(row[2], row[1]), dict(
                kind=kind, methods=members, impl=[x for _, x in sorted(implements.get(i, []), key=lambda z: z[0])],
                guid=guid, act=activatable, st=static, fields=fields))

    def substitute(self, t, arguments):
        if t[0] == "var":
            return arguments[t[1]]
        if t[0] == "g":
            return "g", t[1], tuple(self.substitute(x, arguments) for x in t[2])
        if t[0] in "ar":
            return t[0], self.substitute(t[1], arguments)
        return t

    def _type_signature(self, t):
        if t[0] == "p":
            return {"o": "cinterface(IInspectable)", "s": "string", "c": "c2", "b": "b1"}.get(t[1], t[1])
        if t[0] == "g":
            return "pinterface({%s};%s)" % (self.types[t[1]]["guid"], ";".join(map(self._type_signature, t[2])))
        if t[1] == "System.Guid":
            return "g16"
        d = self.types[t[1]]
        if d["kind"] == "interface":
            return "{%s}" % d["guid"]
        if d["kind"] == "delegate":
            return "delegate({%s})" % d["guid"]
        if d["kind"] == "enum":
            return "enum(%s;%s)" % (t[1], self._type_signature(d["fields"][0]))
        if d["kind"] == "struct":
            return "struct(%s;%s)" % (t[1], ";".join(map(self._type_signature, d["fields"])))
        return "rc(%s;%s)" % (t[1], self._type_signature(d["impl"][0]))

    def iid(self, t):
        """Interface identifier; parameterized instances use the documented WinRT name hash."""
        if t[0] == "t":
            return self.types[t[1]]["guid"]
        space = bytes.fromhex("11f47ad57b7342c0abae878b1e16adee")
        h = bytearray(hashlib.sha1(space + self._type_signature(t).encode()).digest()[:16])
        h[6] = h[6] & 0x0F | 0x50
        h[8] = h[8] & 0x3F | 0x80
        return uuid.UUID(bytes=bytes(h))

    def layout(self, t):
        """(size, alignment) of the ABI value."""
        if t[0] == "p":
            size = {"b": 1, "i1": 1, "u1": 1, "c": 2, "i2": 2, "u2": 2, "i4": 4, "u4": 4, "f4": 4}.get(t[1], 8)
            return size, size
        if t == ("t", "System.Guid"):
            return 16, 4
        d = self.types.get(t[1]) if t[0] == "t" else None
        if d and d["kind"] == "enum":
            return 4, 4
        if not d or d["kind"] != "struct":
            return 8, 8
        offset, alignment = 0, 1
        for field in d["fields"]:
            size, a = self.layout(field)
            offset = (offset + a - 1) // a * a + size
            alignment = max(alignment, a)
        return (offset + alignment - 1) // alignment * alignment, alignment


def _name(t):
    names = {"s": "String", "o": "Object", "b": "Boolean", "i4": "Int32", "u4": "UInt32", "i8": "Int64", "u8": "UInt64",
             "f4": "Single", "f8": "Double", "u1": "UInt8", "c": "Char16", "i2": "Int16", "u2": "UInt16"}
    if t[0] == "p":
        return names.get(t[1], t[1])
    return t[1] + ("<" + ", ".join(map(_name, t[2])) + ">" if t[0] == "g" else "")


def provider_table(db, wanted):
    """Rows read by src/systemos/shell/provider.cpp, plus the class names they cover."""
    interfaces, types, queue = {}, {}, []

    def interface(t):
        if t not in interfaces:
            interfaces[t] = len(interfaces)
            queue.append(t)
        return interfaces[t]

    def closure(t, seen):
        if t in seen:
            return seen
        d = db.types[t[1]]
        if d["kind"] == "interface":
            seen.append(t)
        for i in d["impl"]:
            closure(db.substitute(i, t[2]) if t[0] == "g" else i, seen)
        return seen

    def object_type(t):
        if t not in types:
            faces = closure(t, [])
            if not faces:
                return -1
            types[t] = len(types), [interface(x) for x in faces]
        return types[t][0]

    def output(t):  # kind, size, type
        if t[0] == "p":
            return (2, 8, -1) if t[1] == "s" else (0, db.layout(t)[0], -1)
        if t[0] == "g":
            nullable = t[1] in ("Windows.Foundation.IReference`1", "Windows.Foundation.IReferenceArray`1")
            return (0, 8, -1) if nullable else (1, 8, object_type(t))
        if t[1] == "Windows.Foundation.EventRegistrationToken":
            return 4, 8, -1
        d = db.types.get(t[1])
        if d and d["kind"] in ("class", "interface") and t[1].startswith(("Windows.Xbox.", "Windows.Foundation.IAsync")):
            return 1, 8, object_type(t)
        return 0, db.layout(t)[0], -1

    classes = []
    for name in wanted:
        d = db.types.get(name)
        if d and d["kind"] == "class":
            faces = [interface(("t", x)) for x in dict.fromkeys(d["st"] + [a for a in d["act"] if a])]
            classes.append((name, object_type(("t", name)) if d["impl"] else -1, faces))
    rows = []
    for t in queue:  # grows while members reference further interfaces
        special = (1 if t[1] == "Windows.Foundation.IAsyncInfo" else 2 if t[1].startswith("Windows.Foundation.IAsync") else
                   3 if t[1].startswith("Windows.Foundation.Collections.I") else 0)
        rows.append(f"I\t{db.iid(t)}\t{special}\t{_name(t)}")
        for name, result, parameters in db.types[t[1]]["methods"]:
            slot, outs = 1, []
            for p, flags in parameters:
                p = db.substitute(p, t[2]) if t[0] == "g" else p
                if p[0] == "r" and p[1][0] == "a":
                    outs.append((slot, 3, 8, -1))
                elif p[0] == "r" and flags & 2:
                    outs.append((slot,) + output(p[1]))
                slot += 2 if p[0] == "a" or (p[0] == "r" and p[1][0] == "a") else 1
            result = db.substitute(result, t[2]) if t[0] == "g" else result
            if result[0] == "a":
                outs.append((slot, 3, 8, -1))
            elif result != ("p", "v"):
                outs.append((slot,) + output(result))
            if len(db.types[t[1]]["methods"]) > MAX_METHODS or any(s + (kind == 3) > MAX_SLOT for s, kind, *_ in outs):
                raise ValueError("provider limits exceeded by " + _name(t))
            rows.append("\t".join(["M", name] + [",".join(map(str, x)) for x in outs]))
    rows += ["T\t%s\t%s" % (",".join(map(str, faces)), _name(t)) for t, (_, faces) in types.items()]
    rows += ["C\t%d\t%s\t%s" % (instance, ",".join(map(str, faces)), name) for name, instance, faces in classes]
    return "\n".join(rows) + "\n", [name for name, _, _ in classes]
