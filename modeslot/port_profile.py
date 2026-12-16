"""Carry a modeslot profile over to a new MPC build: find every address again and print the new profile block.

usage: python3 -I port_profile.py KNOWN-MPC NEW-MPC "label for the new build"

KNOWN-MPC must have a profile in src/profiles_a64.h or profiles_a32.h (matched by build-id). Nothing is copied on trust:
- a function is found by matching its instructions, with branch targets and address immediates masked, and must match once;
  the places that call or point at it in KNOWN-MPC are found again in NEW-MPC the same way and must agree;
- data addresses are read out of the matching instructions of NEW-MPC;
- the vtables come from NEW-MPC's RTTI, the jump tables from its own switches, the placeholder PNG through its pointer.
Anything that cannot be found, or found two ways with two answers, is reported and the exit status is 1. Then run
check_profile.py on NEW-MPC with the block added, which verifies the result independently. Reads only the two files.
"""
import collections
import re
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import check_profile as cp  # noqa: E402


class Bin:
    def __init__(self, path):
        self.data = open(path, "rb").read()
        d = self.data
        self.bits = 64 if d[4] == 2 else 32
        if self.bits == 64:
            phoff, = struct.unpack_from("<Q", d, 32)
            ent, num = struct.unpack_from("<HH", d, 54)
            self.ph = []
            for i in range(num):
                t, fl, off, va, _p, fsz, msz, _a = struct.unpack_from("<IIQQQQQQ", d, phoff + i * ent)
                self.ph.append((t, fl, off, va, fsz, msz))
        else:
            phoff, = struct.unpack_from("<I", d, 28)
            ent, num = struct.unpack_from("<HH", d, 42)
            self.ph = []
            for i in range(num):
                t, off, va, _p, fsz, msz, fl, _a = struct.unpack_from("<8I", d, phoff + i * ent)
                self.ph.append((t, fl, off, va, fsz, msz))
        t, fl, off, va, fsz, _m = max((p for p in self.ph if p[0] == 1 and p[1] & 1), key=lambda p: p[4])
        self.tva, self.toff = va, off
        n = fsz // 4
        self.w = struct.unpack_from("<%dI" % n, d, off)
        self.masks = self._masks()
        self.masked = struct.pack("<%dI" % n, *[a & m for a, m in zip(self.w, self.masks)])
        self.rel = self._relative()
        nsz = None
        self.build_id = None
        for t, _fl, off, _v, fsz, _m in self.ph:
            if t != 4:
                continue
            b = d[off:off + fsz]
            p = 0
            while p + 12 <= len(b):
                nsz, dsz, typ = struct.unpack_from("<III", b, p)
                name = b[p + 12:p + 12 + nsz].rstrip(b"\0")
                q = p + 12 + ((nsz + 3) & ~3)
                if name == b"GNU" and typ == 3:
                    self.build_id = b[q:q + dsz]
                p = q + ((dsz + 3) & ~3)

    # ---- masks: the bits of an instruction that move when code or data moves
    def _masks(self):
        out = []
        if self.bits == 64:
            page_regs = {}                                   # register -> index of the adrp that set it
            for i, x in enumerate(self.w):
                m = 0xffffffff
                if x & 0x7c000000 == 0x14000000:
                    m = 0xfc000000
                elif x & 0x9f000000 in (0x90000000, 0x10000000):
                    m = 0x9f00001f
                    if x & 0x80000000:
                        page_regs[x & 31] = i
                elif x & 0x3b000000 == 0x18000000 or x & 0xff000010 == 0x54000000 or x & 0x7e000000 == 0x34000000:
                    m = 0xff00001f
                elif x & 0x7e000000 == 0x36000000:
                    m = 0xfff8001f
                elif x & 0xff800000 == 0x91000000 or x & 0x3b000000 == 0x39000000:   # add imm; ldr/str unsigned offset
                    rn = (x >> 5) & 31
                    if rn in page_regs and i - page_regs[rn] <= 8:
                        m = 0xffc003ff
                out.append(m)
        else:
            for x in self.w:
                m = 0xffffffff
                if (x >> 25) & 7 == 5:                       # b / bl
                    m = 0xff000000
                elif x & 0x0f7f0000 == 0x051f0000:           # ldr [pc, #imm]
                    m = 0xff7ff000
                out.append(m)
        return out

    def _relative(self):
        d = self.data
        dyn = next((p for p in self.ph if p[0] == 2), None)
        out = {}
        if not dyn:
            return out
        size = 16 if self.bits == 64 else 8
        tags = {}
        for i in range(0, dyn[4], size):
            t, v = struct.unpack_from("<qQ" if self.bits == 64 else "<iI", d, dyn[2] + i)
            if t == 0:
                break
            tags[t] = v
        if self.bits == 64:
            rel, sz = tags.get(7), tags.get(8)
            off = self.off(rel)
            for i in range(0, sz, 24):
                a, info, add = struct.unpack_from("<QQq", d, off + i)
                if info & 0xffffffff == 1027:
                    out[a] = add
        else:
            rel, sz = tags.get(17), tags.get(18)
            off = self.off(rel)
            for i in range(0, sz, 8):
                a, info = struct.unpack_from("<II", d, off + i)
                if info & 0xff == 23:
                    out[a] = struct.unpack_from("<I", d, self.off(a))[0]
        return out

    def off(self, va):
        for t, _fl, off, v, fsz, _m in self.ph:
            if t == 1 and v <= va < v + fsz:
                return off + va - v
        raise ValueError("address %#x not in the file" % va)

    def va(self, off):
        for t, _fl, o, v, fsz, _m in self.ph:
            if t == 1 and o <= off < o + fsz:
                return v + off - o
        return None

    def read(self, va, n):
        o = self.off(va)
        return self.data[o:o + n]

    def u32(self, va):
        return struct.unpack("<I", self.read(va, 4))[0]

    def idx(self, va):
        return (va - self.tva) // 4

    def addr(self, i):
        return self.tva + 4 * i


def find(old, new, start, end):
    """Indices j in new where old's instructions [start, end) appear (masked), at the same place relative to j = start."""
    length = end - start
    # anchor: the longest run of whole instructions without a masked bit
    best = (0, 0)
    run = 0
    for i in range(start, end):
        run = run + 1 if old.masks[i] == 0xffffffff else 0
        if run > best[0]:
            best = (run, i - run + 1)
    if not best[0]:
        return []
    n, a = best
    needle = old.masked[4 * a:4 * (a + n)]
    want = old.masked[4 * start:4 * end]
    wm = old.masks[start:end]
    out = []
    p = new.masked.find(needle)
    tried = 0
    while p >= 0 and tried < 200000 and len(out) < 50:
        tried += 1
        if not p % 4:
            j = p // 4 - (a - start)
            if 0 <= j and j + length <= len(new.w):
                # compare under the old instruction's mask: whether the new one's base register came from an adrp must not matter
                if all((new.w[j + k] & wm[k]) == struct.unpack_from("<I", want, 4 * k)[0] for k in range(length)):
                    out.append(j)
        p = new.masked.find(needle, p + 4)
    return out


def locate(old, new, i):
    """The index in new of old's instruction i, from the code around it; None unless exactly one place matches."""
    for before, after in ((16, 16), (8, 24), (24, 8), (4, 40), (0, 32), (32, 1), (12, 12), (0, 16), (16, 1), (8, 8), (6, 6)):
        s, e = max(0, i - before), min(len(old.w), i + after)
        hits = find(old, new, s, e)
        if len(hits) == 1:
            return hits[0] + (i - s)
    return None


def branch_target(b, i):
    x = b.w[i]
    if b.bits == 64:
        if x & 0x7c000000 != 0x14000000:
            return None
        d = x & 0x3ffffff
        return b.addr(i) + 4 * (d - (1 << 26) if d & (1 << 25) else d)
    if (x >> 25) & 7 != 5:
        return None
    d = x & 0xffffff
    return (b.addr(i) + 8 + 4 * (d - (1 << 24) if d & (1 << 23) else d)) & 0xffffffff


def pair_value(b, i):
    """For an adrp at i: [(index of the add/ldr using it, value)] within the next 8 instructions."""
    x = b.w[i]
    if x & 0x9f000000 != 0x90000000:
        return []
    imm = (((x >> 5) & 0x7ffff) << 2) | ((x >> 29) & 3)
    if imm & 0x100000:
        imm -= 0x200000
    page = (b.addr(i) & ~0xfff) + (imm << 12)
    out = []
    for k in range(i + 1, min(i + 9, len(b.w))):
        y = b.w[k]
        if (y >> 5) & 31 != x & 31:
            continue
        if y & 0xff800000 == 0x91000000:
            out.append((k, page + ((y >> 10) & 0xfff)))
        elif y & 0x3b000000 == 0x39000000:
            scale = (y >> 30) + (4 if y & 0x04800000 == 0x04800000 else 0)
            out.append((k, page + (((y >> 10) & 0xfff) << scale)))
    return out


class Porter:
    def __init__(self, old, new):
        self.old, self.new = old, new
        self.problems = []
        self.bl = collections.defaultdict(list)
        for i in range(len(old.w)):
            t = branch_target(old, i)
            if t is not None:
                self.bl[t].append(i)
        self.pairs = None

    def fail(self, name, why):
        self.problems.append("%s: %s" % (name, why))
        return None

    def by_body(self, va):
        i = self.old.idx(va)
        for n in (48, 32, 24, 16, 12, 8):
            hits = find(self.old, self.new, i, i + n)
            if len(hits) == 1:
                return self.new.addr(hits[0]), n
            if len(hits) > 1:
                break
        return None, 0

    def by_callers(self, va, limit=60):
        votes = collections.Counter()
        for i in self.bl.get(va, [])[:limit]:
            j = locate(self.old, self.new, i)
            if j is not None:
                t = branch_target(self.new, j)
                if t is not None:
                    votes[t] += 1
        return votes

    def function(self, name, va):
        body, n = self.by_body(va)
        votes = self.by_callers(va)
        top = votes.most_common(2)
        callers = top[0][0] if top and (len(top) == 1 or top[0][1] > 4 * top[1][1]) else None
        if body and callers and body != callers:
            return self.fail(name, "body says %#x, callers say %s" % (body, {hex(k): v for k, v in votes.items()}))
        got = body or callers
        if not got:
            return self.fail(name, "not found (callers: %s)" % {hex(k): v for k, v in votes.most_common(4)})
        print("  %-18s %#x -> %#x  (%s%s)" % (name, va, got, "body %d" % n if body else "",
                                             " callers %d/%d" % (votes[got], sum(votes.values())) if votes else ""), file=sys.stderr)
        return got

    def at(self, name, va):
        """An instruction address inside a function."""
        j = locate(self.old, self.new, self.old.idx(va))
        if j is None:
            return self.fail(name, "the code around %#x was not found once" % va)
        got = self.new.addr(j)
        print("  %-18s %#x -> %#x  (surrounding code)" % (name, va, got), file=sys.stderr)
        return got

    def data64(self, name, va):
        """A data address of the Gen2 build, through the adrp pairs that form it."""
        if self.pairs is None:
            self.pairs = collections.defaultdict(list)
            for i in range(len(self.old.w)):
                for k, v in pair_value(self.old, i):
                    self.pairs[v].append((i, k))
        votes = collections.Counter()
        for i, k in self.pairs.get(va, [])[:40]:
            j = locate(self.old, self.new, i)
            if j is None:
                continue
            for kk, v in pair_value(self.new, j):
                if kk - j == k - i:
                    votes[v] += 1
        top = votes.most_common(2)
        if not top or (len(top) > 1 and top[0][1] <= 4 * top[1][1]):
            return self.fail(name, "references disagree or none found: %s (%d in the known build)" % (
                {hex(k): v for k, v in votes.items()}, len(self.pairs.get(va, []))))
        print("  %-18s %#x -> %#x  (%d references)" % (name, va, top[0][0], top[0][1]), file=sys.stderr)
        return top[0][0]


def groups(b, name, off_to_top):
    """Vtables (address of the first slot) of the class with this RTTI name whose group has this offset-to-top."""
    size = b.bits // 8
    where = collections.defaultdict(list)
    for a, v in b.rel.items():
        where[v].append(a)
    found = set()
    i = b.data.find(name + b"\0")
    while i >= 0:
        na = b.va(i)
        for p in where.get(na, []):                       # the typeinfo's name pointer, one word in
            for q in where.get(p - size, []):             # the vtable's typeinfo pointer
                top = int.from_bytes(b.read(q - size, size), "little", signed=True)
                if top == off_to_top:
                    found.add(q + size)
        i = b.data.find(name + b"\0", i + 1)
    return sorted(found)


def switch64(b, fn, window=0x400):
    """(table, base, limit, default) of the 0x2080 switch inside the function at fn (Gen2)."""
    i0 = b.idx(fn)
    for i in range(i0, i0 + window // 4):
        for k, v in pair_value(b, i):
            # cmp wN, #limit ; b.hi default ; adrp/add table ; adr base ; ldrsh
            # or: cmp wN, #limit ; b.ls TABLE-CODE ; default: ... with the adrp/add at TABLE-CODE
            for c in range(i0, i0 + window // 4):
                cond = b.w[c + 1] & 0xff00001f
                if b.w[c] & 0xff80001f == 0x7100001f and cond in (0x54000008, 0x54000009):
                    lim = (b.w[c] >> 10) & 0xfff
                    d = (b.w[c + 1] >> 5) & 0x7ffff
                    there = b.addr(c + 1) + 4 * (d - (1 << 19) if d & (1 << 18) else d)
                    if cond == 0x54000008 and not c < i < c + 8:
                        continue
                    if cond == 0x54000009 and not 0 <= i - b.idx(there) < 8:
                        continue
                    default = there if cond == 0x54000008 else b.addr(c + 2)
                    for a in range(k, k + 6):
                        y = b.w[a]
                        if y & 0x9f000000 == 0x10000000 and 0x20 <= lim < 0x80:
                            off = (((y >> 5) & 0x7ffff) << 2) | ((y >> 29) & 3)
                            if off & (1 << 20):
                                off -= 1 << 21
                            return v, b.addr(a) + off, lim, default
    return None


def main():
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    old, new, label = Bin(sys.argv[1]), Bin(sys.argv[2]), sys.argv[3]
    prof = next((p for p in cp.profiles() if p["build_id"] == old.build_id), None)
    if not prof:
        raise SystemExit("no profile for the known binary")
    if old.bits != new.bits:
        raise SystemExit("different architectures")
    src = (HERE / "src" / ("profiles_a64.h" if old.bits == 64 else "profiles_a32.h")).read_text()
    block = next(m.group(0) for m in re.finditer(r"    \{\s*\.label = .*?\n    \},", src, re.S)
                 if m.group(0).find(prof["label"]) >= 0)
    P = Porter(old, new)
    vals = {}                        # old address -> new address, applied to the block's text

    def put(name, was, now):
        if now is not None:
            vals[name] = (was, now)

    nwords = 4 if old.bits == 64 else 2
    sites = {}
    for k, st in prof["sites"].items():
        if st:
            now = P.function(k, st[0])
            put(k, st[0], now)
            sites[k] = now
    for k, (a, _f) in prof["fns"].items():
        put(k, a, P.function(k, a))
    put("string_ctor", prof["string_ctor"], P.function("string_ctor", prof["string_ctor"]))
    put("page_holder_get", prof["page_holder_get"], P.at("page_holder_get", prof["page_holder_get"]))
    if prof["page_dtor"] is not None:                  # Gen2 only
        put("page_dtor", prof["page_dtor"], P.function("page_dtor", prof["page_dtor"]))

    comp_off = prof["layout"]["page_component_offset"]
    ptr = old.bits // 8
    comp_off = prof["layout"]["page_component_offset"]
    for key, rtti, top in (("page_vtable", b"14TouchDummyPage", 0), ("wrapper_vtable", b"18TouchPageContainer", -2 * comp_off)):
        o = groups(old, rtti, top)
        if o != [prof[key]]:
            P.fail(key, "RTTI of the known build gives %s, its profile %#x" % ([hex(x) for x in o], prof[key]))
        n = groups(new, rtti, top)
        if len(n) == 1:
            put(key, prof[key], n[0])
        else:
            P.fail(key, "RTTI gives %s" % [hex(x) for x in n])
    comp = groups(new, b"14TouchDummyPage", -comp_off)
    mouse = None
    if len(comp) == 1:
        mouse = [comp[0] + ptr * k for k in (5, 6, 7)]
        got = [new.rel.get(a) for a in mouse]
        if len(set(got)) != 1 or got[0] is None:
            P.fail("mouse_default", "the three slots hold %s" % got)
        else:
            put("mouse_default", prof["mouse_default"], got[0])
        for k in range(3):
            put("mouse%d" % k, prof["mouse_slots"][k], mouse[k])
    else:
        P.fail("mouse_slots", "Component sub-vtable: %s" % [hex(x) for x in comp])
    if "paint" and sites.get("page_paint") and "page_vtable" in vals:
        slot8 = new.rel.get(vals["page_vtable"][1] + 8 * ptr)
        if slot8 != sites["page_paint"]:
            P.fail("page_paint", "slot 8 of TouchDummyPage's vtable is %s" % (hex(slot8) if slot8 else slot8))

    t = prof["tables"]
    if old.bits == 64:
        for kind, fnkey in (("name", "get_mode_name"), ("page", "mode_changed")):
            was = switch64(old, prof["sites"][fnkey][0])
            now = switch64(new, sites[fnkey]) if sites.get(fnkey) else None
            if not was or not now or was[0] != t[kind + "_table"] or was[1] != t[kind + "_table_base"]:
                P.fail(kind + "_table", "switch not read (known %s, new %s)" % (was, now))
                continue
            put(kind + "_table", t[kind + "_table"], now[0])
            put(kind + "_table_base", t[kind + "_table_base"], now[1])
            put(kind + "_default", t[kind + "_default"], now[3])
            vals[kind + "_limit"] = (was[2] + 1, now[2] + 1)
            ent = struct.unpack("<%dh" % (now[2] + 1), new.read(now[0], 2 * (now[2] + 1)))
            free = [0x2080 + i for i, e in enumerate(ent) if now[1] + 4 * e == now[3]]
            print("  %s switch: %d ids, default case for %s" % (kind, now[2] + 1, " ".join("%#x" % f for f in free)), file=sys.stderr)
        # the code reaches the pointer variable through a GOT slot: find that slot again, then follow it
        var = None
        votes = set()
        for slot in [a for a, v in old.rel.items() if v == prof["placeholder_ptr_var"]]:
            n = P.data64("placeholder GOT slot", slot)
            if n is not None:
                votes.add(new.rel.get(n))
        if len(votes) == 1:
            var = votes.pop()
        if var is None:
            P.fail("placeholder_ptr_var", "no single GOT slot leads to it: %s" % votes)
        else:
            png = new.read(new.rel[var], 24)
            blob = new.data[new.off(new.rel[var]):new.off(new.rel[var]) + (1 << 20)]
            end = blob.find(b"IEND")
            if png[:8] != b"\x89PNG\r\n\x1a\n" or png[16:24] != struct.pack(">II", 1280, 800) or end < 0:
                P.fail("placeholder_ptr_var", "%#x does not lead to a 1280x800 PNG" % var)
            else:
                put("placeholder_ptr_var", prof["placeholder_ptr_var"], var)
                put("placeholder_size", prof["placeholder_size"], end + 8)
    else:
        def switch32(b, fn):
            i0 = b.idx(fn)
            for i in range(i0, i0 + 0x400 // 4):
                if b.w[i] & 0xfffffff0 == 0x908ff100 and b.w[i - 1] & 0xfff00000 == 0xe3500000:
                    lim = b.w[i - 1] & 0xfff
                    if 0x20 <= lim < 0x80:
                        return b.addr(i + 2), branch_target(b, i + 1), lim
            return None
        for kind, fnkey in (("name", "get_mode_name"), ("page", "mode_changed")):
            was = switch32(old, prof["sites"][fnkey][0])
            now = switch32(new, sites[fnkey]) if sites.get(fnkey) else None
            if not was or not now or was[0] != t[kind + "_table"]:
                P.fail(kind + "_table", "switch not read (known %s, new %s)" % (was, now))
                continue
            put(kind + "_table", t[kind + "_table"], now[0])
            put(kind + "_default", t[kind + "_default"], now[1])
            vals[kind + "_limit"] = (was[2] + 1, now[2] + 1)
            free = [0x2080 + i for i in range(now[2] + 1) if branch_target(new, new.idx(now[0]) + i) == now[1]]
            print("  %s switch: %d ids, default case for %s" % (kind, now[2] + 1, " ".join("%#x" % f for f in free)), file=sys.stderr)
        # the placeholder pointer: the one relocated word that points at a 1280x800 PNG of the known size
        size = prof["placeholder_size"]

        def placeholder(b):
            out = []
            for a, v in b.rel.items():
                try:
                    h = b.read(v, 24)
                except ValueError:
                    continue
                if h[:8] == b"\x89PNG\r\n\x1a\n" and h[16:24] == struct.pack(">II", 1280, 800):
                    end = b.read(v + size - 8, 4) if len(b.data) > b.off(v) + size else b""
                    if end == b"IEND":
                        out.append(a)
            return out
        o, n = placeholder(old), placeholder(new)
        if prof["placeholder_ptr_var"] in o and len(n) == len(o):
            put("placeholder_ptr_var", prof["placeholder_ptr_var"], sorted(n)[sorted(o).index(prof["placeholder_ptr_var"])])
        else:
            P.fail("placeholder_ptr_var", "known build %s, new %s" % ([hex(x) for x in o], [hex(x) for x in n]))

    # the new block: the known one with every address, entry instruction and the build-id replaced
    out = block
    out = re.sub(r'\.label = ".*?"', '.label = "%s"' % label, out)
    bid = ", ".join("0x%02x" % c for c in new.build_id[:10]) + ",\n                     " + ", ".join("0x%02x" % c for c in new.build_id[10:])
    out = re.sub(r"\.build_id = \{.*?\}", ".build_id = {%s}" % bid, out, flags=re.S)
    repl = {"%#x" % was: "%#x" % now for k, (was, now) in vals.items() if not k.endswith("_limit")}
    out = "\n".join(re.sub(r"0x[0-9a-f]+", lambda m: repl.get(m.group(0), m.group(0)), line.split("//")[0].rstrip()) for line in out.split("\n"))
    for k, st in prof["sites"].items():
        if st and sites.get(k):
            words = ", ".join("0x%08x" % w for w in struct.unpack("<%dI" % nwords, new.read(sites[k], 4 * nwords)))
            out = re.sub(r"(\.%s = \{0x[0-9a-f]+, )\{.*?\}\}" % k, lambda m: m.group(1) + "{" + words + "}}", out)
    for k in list(prof["fns"]) + ["string_ctor"]:
        if k in vals:
            w = "0x%08x" % new.u32(vals[k][1])
            if k == "string_ctor":
                out = re.sub(r"(\.string_ctor_first = )0x[0-9a-f]+", lambda m: m.group(1) + w, out)
            else:
                out = re.sub(r"(\.%s = \{0x[0-9a-f]+, )0x[0-9a-f]+" % k, lambda m: m.group(1) + w, out)
    limits = {vals[k][1] for k in ("name_limit", "page_limit") if k in vals}
    if len(limits) == 1:
        out = re.sub(r"(\.table_len = )0x[0-9a-f]+", lambda m: m.group(1) + "%#x" % limits.pop(), out)
    else:
        P.fail("table_len", "the two switches have %s ids" % sorted(limits))
    # an address of the known build that nothing here replaced would be a silent copy: say so
    if new.build_id != old.build_id:
        found = {"%#x" % now for k, (was, now) in vals.items() if not k.endswith("_limit")}
        for a in sorted(set(re.findall(r"0x[0-9a-f]{6,8}\b", "\n".join(l.split("//")[0] for l in block.split("\n") if "build_id" not in l)))):
            if len(a) >= 8 and int(a, 16) >= 0x10000000:
                continue                                       # an instruction word
            if a not in repl and a not in found and re.search(a + r"\b", out):
                P.fail("unported", "%s is still the known build's value" % a)
    print(out)
    for p in P.problems:
        print("PROBLEM " + p, file=sys.stderr)
    return 1 if P.problems else 0


if __name__ == "__main__":
    sys.exit(main())
