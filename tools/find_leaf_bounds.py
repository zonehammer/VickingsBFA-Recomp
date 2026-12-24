#!/usr/bin/env python3
"""Work out the real bounds of functions without .pdata that the analyser cut into pieces.

Usage: find_leaf_bounds.py <plain.xex> <switch_tables.toml> <generated/ppc> > functions.txt

Takes every function of the generated code that has an "// ERROR" line (a branch or switch
case outside its bounds), and follows the control flow from the start of the .pdata gap it
is in: conditional branches, switch cases and plain branches that aren't calls to another
function. Prints one config `functions` entry per real function. The exception data in the 8 bytes
before a .pdata function is never taken for code (an entry there would hide that function).
"""
import bisect, glob, os, re, struct, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from find_jump_tables import Image

img = Image(sys.argv[1])
switches = {}
for block in open(sys.argv[2]).read().split("[[switch]]")[1:]:
    base = int(re.search(r"base = 0x([0-9A-F]+)", block)[1], 16)
    switches[base] = [int(x, 16) for x in re.findall(r"0x([0-9A-F]+)", block[block.index("default"):].split("]")[0])]

# Every address that is called (bl) or stored in the image's data: the start of a function.
starts = {b for b, _ in img.funcs}
for lo, n in img.code_sections:
    for a in range(lo, lo + n - 3, 4):
        w = img.u32(a)
        if w >> 26 == 18 and w & 1:
            o = w & 0x3FFFFFC
            starts.add(a + (o - 0x4000000 if o & 0x2000000 else o) if not w & 2 else o)
code = [(lo, lo + n) for lo, n in img.code_sections]
labels = {x for v in switches.values() for x in v}
for name, (lo, n) in img.sections.items():
    if name in (".rdata", ".data"):
        for (v,) in struct.iter_unpack(">I", img.d[lo - 0x82000000:lo - 0x82000000 + n // 4 * 4]):
            if v % 4 == 0 and any(x <= v < y for x, y in code) and v not in labels:
                starts.add(v)

bad = set()
for path in glob.glob(os.path.join(sys.argv[3], "ppc_recomp.*.cpp")):
    cur = None
    for line in open(path):
        m = re.match(r"PPC_FUNC_IMPL\(__imp__sub_([0-9A-F]+)\)", line)
        if m:
            cur = int(m[1], 16)
        elif "// ERROR" in line:
            bad.add(cur)

ends = sorted(b + n for b, n in img.funcs)
begins = sorted(b for b, _ in img.funcs)


def gap_of(a):
    i, j = bisect.bisect_right(ends, a), bisect.bisect_right(begins, a)
    sec = next(s for s in code if s[0] <= a < s[1])
    return max(ends[i - 1] if i else 0, sec[0]), min(begins[j] if j < len(begins) else sec[1], sec[1])


def extent(s, hi):
    """The end of the function that starts at s."""
    seen, todo, end = set(), [s], s
    while todo:
        a = todo.pop()
        while s <= a < hi and a not in seen:
            seen.add(a)
            end = max(end, a + 4)
            w = img.u32(a)
            op = w >> 26
            if op == 16:
                o = w & 0xFFFC
                t = a + (o - 0x10000 if o & 0x8000 else o)
                if not w & 1 and s <= t < hi:
                    todo.append(t)
                if not w & 1 and (w >> 21) & 0x14 == 0x14:   # branch always
                    break
            elif op == 18 and not w & 1:
                o = w & 0x3FFFFFC
                t = a + (o - 0x4000000 if o & 0x2000000 else o)
                if s <= t < hi and (t not in starts or t == s):
                    todo.append(t)
                break
            elif w == 0x4E800420:                            # bctr
                todo += [x for x in switches.get(a, []) if s <= x < hi]
                break
            elif w == 0x4E800020 or w == 0:                  # blr; padding
                break
            a += 4
    return end


out, notes = {}, []
for g in sorted({gap_of(b) for b in bad}):
    s, hi = g
    in_gap = sorted(b for b in bad if s <= b < hi)
    if hi in begins and hi - 8 in in_gap:                    # exception data, not code
        in_gap.remove(hi - 8)
        notes.append(f"{hi - 8:08X}: exception data of {hi:08X}, left alone")
        hi -= 8
    while s < hi and in_gap:
        if img.u32(s) == 0:
            s += 4
            continue
        e = extent(s, hi)
        hits = [b for b in in_gap if s <= b < e]
        if hits:
            out[s] = e - s
            inner = [x for x in starts if s < x < e]
            if inner:
                notes.append(f"{s:08X}-{e:08X}: also called or pointed to inside, at " + ", ".join(f"{x:08X}" for x in sorted(inner)))
        in_gap = [b for b in in_gap if b >= e]
        s = e
for s, n in sorted(out.items()):
    print(f"    {{ address = 0x{s:08X}, size = 0x{n:X} }},")
print(f"{len(bad)} functions with errors -> {len(out)} entries", *notes, sep="\n", file=sys.stderr)
