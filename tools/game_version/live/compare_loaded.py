"""Compare the running game with its exe file and run the resolver on what is loaded. Reads memory only.

  compare_loaded.py EXE [--module tlou-ii.exe] [--pid N] [--out FILE]

Copies the code and read-only data of the loaded game, takes back the changes Windows made for the load address, lists what still
differs from the file (hooks), and resolves all rules on the loaded copy. The copy is game code: it is deleted at the end.
"""
import argparse, os, re, struct, subprocess, sys, tempfile
from pathlib import Path
import discover as d
RES = d.ROOT / 'resolver'

p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument('exe'); p.add_argument('--module', default='tlou-ii.exe'); p.add_argument('--pid', type=int); p.add_argument('--norules', action='store_true'); a = p.parse_args()
f = bytearray(Path(a.exe).read_bytes()); u16 = lambda o: struct.unpack_from('<H', f, o)[0]; u32 = lambda o: struct.unpack_from('<I', f, o)[0]
pe = u32(0x3C); opt = pe + 24; base0 = struct.unpack_from('<Q', f, opt + 24)[0]
S = [(f[o:o + 8].rstrip(b'\0').decode(), u32(o + 12), min(u32(o + 8), u32(o + 16)), u32(o + 20)) for i in range(u16(pe + 6)) for o in [opt + u16(pe + 20) + 40 * i]]
raw = lambda rva: next((r + rva - v for _, v, n, r in S if v <= rva < v + n), None)
m = d.Memory(a.module, a.pid)
head = m.read(m.base, 0x1000)
if head is None or head[pe:pe + 24] != bytes(f[pe:pe + 24]): raise SystemExit('the running program is not this exe file')
delta = m.base - base0; mem = {}; missing = 0
for name, v, n, r in S:
    if name not in ('.text', '.rdata', '.pdata'): continue
    b = bytearray()
    for o in range(0, n, d.PAGE):   # .text can have pages that were never loaded: those stay as in the file
        q = m.read(m.base + v + o, min(d.PAGE, n - o)); m.fresh()
        if q is None: q = bytes(f[r + o:r + o + min(d.PAGE, n - o)]); missing += 1
        b += q
    mem[name] = (v, r, b)
m.close()
at, end = u32(opt + 112 + 40), 0; end = at + u32(opt + 112 + 44)
while at < end:   # base relocations
    o = raw(at); page, size = u32(o), u32(o + 4)
    for k in range(8, size, 2):
        e = u16(o + k)
        if e >> 12 == 10:
            x = page + (e & 4095)
            for v, r, b in mem.values():
                if v <= x and x + 8 <= v + len(b): struct.pack_into('<Q', b, x - v, (struct.unpack_from('<Q', b, x - v)[0] - delta) % 2**64)
    at += size
print(f'pid {m.pid}, loaded at {m.base:#x}, {missing} pages not readable')
iat = (u32(opt + 112 + 96), u32(opt + 112 + 100)); total = 0
for name, (v, r, b) in mem.items():
    old = bytes(f[r:r + len(b)]); L = []; i = 0
    if b != old:
        for o in range(0, len(b), 256):
            if b[o:o + 256] != old[o:o + 256]: L += [v + o + j for j in range(min(256, len(b) - o)) if b[o + j] != old[o + j]]
    L = [x for x in L if not iat[0] <= x < sum(iat)]; runs = []
    for x in L:
        if runs and x - runs[-1][1] < 16: runs[-1][1] = x
        else: runs.append([x, x])
    print(f'{name}: {len(b)} bytes, {len(L)} differ from the file in {len(runs)} places')
    for x, y in runs[:80]: print(f'  {x:#x}: {old[x - v:y - v + 1].hex()} -> {bytes(b[x - v:y - v + 1]).hex()}')
    f[r:r + len(b)] = b
if a.norules: sys.exit()
with tempfile.NamedTemporaryFile(suffix='.bin') as t:
    t.write(f); t.flush()
    dump = lambda x: {l.split('\t')[0]: l.split('\t')[1:3] for l in subprocess.run([str(RES / 'out/resolver_test'), str(d.vt.RULES / 'rules.txt'), str(d.vt.TABLE), x, '--dump'], capture_output=True, text=True, check=True).stdout.splitlines()}
    live, file = dump(t.name), dump(a.exe)
diff = [(k, file[k], live[k]) for k in file if file[k][1] != live[k][1] or file[k][0] != live[k][0]]
print(f'resolver: {len(live)} values, {len(diff)} different from the file'); [print('  ', *x) for x in diff]
fixed = [k for k in live if k.startswith('0x') and int(live[k][1]) != int(k, 16)]
print(f'against the 1.0 numbers: {len(fixed)} addresses different', fixed[:40] if len(fixed) < 60 else '(not 1.0)')
