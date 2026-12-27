"""Find open values of src/version/table.txt in the running game. Reads memory only.

  discover.py 1.0                 prove the checks: each must find the number the mod is known to use
  discover.py 1.6 [--write]       use the proven checks; --write confirms clear results in the table

A check tries every position in a range of an object, not only the proposed one. A result is clear if exactly one
position fits in at least 90 % of the objects and every other one in less than half.
Without --write nothing in the table changes. Options: --pid N, --base HEX, --samples N, --pause SECONDS, --only TEXT.
"""
import argparse, collections, hashlib, inspect, json, os, struct, subprocess, sys, time
from pathlib import Path

HERE = Path(__file__).resolve().parent; ROOT = HERE.parent; sys.path.insert(0, str(ROOT / 'analysis'))
import version_table as vt
PROOF = ROOT / 'data/live-proof.json'; PAGE = 4096
JOINTS = ('l_clavicle', 'r_clavicle', 'l_shoulder', 'r_shoulder', 'spined')


def fnv(s):
    h = 0xcbf29ce484222325
    for c in s.encode(): h = ((h ^ c) * 0x100000001b3) & (2**64 - 1)
    return h


class Memory:
    def __init__(s, module, pid=None, base=None):
        name = os.environ.get('MEMREAD') or str(HERE / 'out' / ('memread.exe' if 'microsoft' in os.uname().release.lower() else 'memread'))
        if not Path(name).is_file(): raise SystemExit(f'{name} is missing; run live/build.sh')
        s.p = subprocess.Popen([name, module, *([str(pid)] if pid else [])], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        first = s.p.stdout.readline().split()
        if first[:1] != ['ok']: raise SystemExit('Cannot read the game: ' + (' '.join(first[1:]) or 'no answer from memread'))
        s.pid = int(first[1]); s.base = base or int(first[2], 16); s.pages = {}
        if not s.base: raise SystemExit('The game module was not found in this process')
    def fresh(s): s.pages.clear()
    def close(s): s.p.stdin.close(); s.p.wait()
    def page(s, n):
        if n not in s.pages:
            s.p.stdin.write(f'{n * PAGE:x},{PAGE:x}\n'); s.p.stdin.flush(); r = s.p.stdout.readline().strip()
            if not r: raise SystemExit('memread stopped; is the game still running?')
            s.pages[n] = None if r == '-' else bytes.fromhex(r)
        return s.pages[n]
    def read(s, at, n):
        if not 0x10000 <= at < 1 << 47: return None
        out = b''
        while len(out) < n:
            p = s.page((at + len(out)) // PAGE)
            if p is None: return None
            o = (at + len(out)) % PAGE; out += p[o:o + n - len(out)]
        return out
    def num(s, at, f):
        b = s.read(at, struct.calcsize('<' + f)); return struct.unpack('<' + f, b)[0] if b else None
    def u8(s, at): return s.num(at, 'B')
    def u16(s, at): return s.num(at, 'H')
    def u32(s, at): return s.num(at, 'I')
    def u64(s, at): return s.num(at, 'Q')
    def ptr(s, at):
        v = s.u64(at); return v if v and 0x10000 <= v < 1 << 47 else None
    def text(s, at):
        b = b''
        while len(b) < 256:
            n = min(64, PAGE - (at + len(b)) % PAGE); c = s.read(at + len(b), n)
            if c is None: return None
            if 0 in c: b += c[:c.index(0)]; break
            b += c
        return b.decode() if len(b) >= 2 and all(32 <= c < 127 for c in b) else None


class Game:
    """Objects that can be reached from fixed starting points by reading only."""
    def __init__(s, version, m, exe):
        s.m, s.t = m, vt.Table(); s.path = exe.path; s.size = struct.unpack('<I', m.read(m.base + s.pe() + 80, 4))[0]
        ident = tuple(hex(m.u32(m.base + s.pe() + o)) for o in (8, 80))
        if s.t.versions.get(version) != ident: raise SystemExit(f'The running game is not {version}: identity {ident}, the table says {s.t.versions.get(version)}')
        s.version, s.found = version, {}
        r = subprocess.run([vt.tool(), str(vt.RULES / 'rules.txt'), str(vt.TABLE), s.path, '--dump'], capture_output=True, text=True, check=True)
        s.values = {f[0]: int(f[2]) for f in (l.split('\t') for l in r.stdout.splitlines()) if f[1] in ('ok', 'weak', 'table')}
        s.components = exe.components
    def pe(s): return s.m.u32(s.m.base + 0x3c)
    def value(s, i):
        """found in this run, else by rule or confirmed, else the proposal"""
        if i in s.found: return s.found[i]
        if i in s.values: return s.values[i]
        cell = s.t.rows.get(i, {}).get(s.version, '-').rstrip('?'); return int(cell, 0) if cell[0].isdigit() else vt.number(i)
    def at(s, address): return s.m.base + s.values[address]
    def inside(s, p): return p is not None and s.m.base <= p < s.m.base + s.size
    def process(s, node):
        """a live process behind a handle node: its class table lies in the exe or is at least a list of functions of the exe"""
        p = node and s.m.ptr(node + s.value('HandleNode+8')); v = p and s.m.ptr(p)
        return p if v and s.inside(s.m.ptr(v)) and s.m.u32(p + s.value('Process+148')) else None
    def players(s):
        tab = s.at('0x411a510')
        for i in range(4):
            if p := s.process(s.m.ptr(tab + 16 * i)): yield tab + 16 * i, p
    def spawners(s, limit=300):
        table = s.components and s.m.ptr(s.m.base + s.components + 6 * 8); n = 0   # component 6 is the level manager
        count, arr = (s.m.u32(table + s.value('LevelMgr+424')), s.m.ptr(table + s.value('LevelMgr+432'))) if table else (0, 0)
        for i in range(min(count or 0, 8192) if arr else 0):
            lv = s.m.ptr(arr + 8 * i); tab = lv and s.m.ptr(lv + s.value('Level+256'))
            if not tab: continue
            c, a = s.m.u32(tab + s.value('SpawnerTable+16')), s.m.ptr(tab + s.value('SpawnerTable+8'))
            for j in range(c if a and c and c <= 20000 else 0):
                if n < limit and (sp := s.m.ptr(a + 8 * j)): n += 1; yield sp
    def handles(s):
        yield from s.players()
        for sp in s.spawners():
            h = sp + s.value('EntitySpawner+96')
            if p := s.process(s.m.ptr(h)): yield h, p
    def processes(s): return {p: h for h, p in s.handles()}
    def anim(s): return {f for p in s.processes() if (f := s.m.ptr(p + s.value('Process+448')))}
    def skeletons(s): return {k for f in s.anim() if (k := s.m.ptr(f + s.value('FgAnimData+40'))) and s.names(s.m.ptr(k + s.value('Skeleton+104')))}
    def names(s, t):
        """joint names: entries {hash, text} from the start; [] if this is not such a table"""
        out = []
        while t and len(out) < 4096:
            h, p = s.m.u64(t + 16 * len(out)), s.m.ptr(t + 16 * len(out) + 8); x = p and s.m.text(p)
            if not x or h not in (fnv(x), fnv(x.lower())): break
            out.append(x.lower())
        return out if sum(j in out for j in JOINTS) >= 3 else []
    def joints(s, skel): return s.names(s.m.ptr(skel + s.value('Skeleton+104')))
    def segments(s, h, number, offset, n):
        """segments follow each other without a gap and cover all joints"""
        k, o = s.m.u8(h + number), s.m.u32(h + offset); at = 0
        if not k or k > 64 or not o or o > 1 << 24: return False
        for i in range(k):
            first, count = s.m.u16(h + o + 32 * i), s.m.u16(h + o + 32 * i + 16)
            if first != at or not count: return False
            at += count
        return at == n
    def parents(s, h, offset, names):
        """every joint comes after its parent, and the shoulders hang on the collarbones"""
        x = s.m.u32(h + offset); r = s.m.u32(h + x + 20) if x and x < 1 << 24 else None
        if not r or r > 1 << 24: return False
        p = [s.m.num(h + x + r + 16 * i + 4, 'i') for i in range(len(names))]
        return all(v is not None and v < i for i, v in enumerate(p)) and any(names[p[names.index(a)]] == b for a, b in (('l_shoulder', 'l_clavicle'), ('r_shoulder', 'r_clavicle')) if a in names and p[names.index(a)] >= 0)


# --- checks: name, objects needed, what to do in the game, objects, positions to try, test(game, object, position), what the test shows
CHECKS = []
def check(i, need, hint, objects, tries, why):
    def add(f): CHECKS.append(dict(id=i, need=need, hint=hint, objects=objects, tries=tries, why=why, test=f)); return f
    return add
NEAR = 'load a section with enemies or companions nearby'
def text_hash(g, at, h):
    x = g.m.ptr(at) and g.m.text(g.m.ptr(at)); return bool(x and h and h in (fnv(x), fnv(x.lower())))


@check('process handle+8', 3, NEAR, lambda g: list(g.handles()), range(0, 32, 4), 'equals the id stored in the process itself')
def _(g, o, at): return g.m.u32(o[0] + at) == g.m.u32(o[1] + g.value('Process+148'))
@check('EntitySpawner+48', 5, NEAR, lambda g: list(g.spawners()), range(0, 0x180, 8), 'leads to a text whose hash is the stored name hash')
def _(g, o, at): return text_hash(g, o + at, g.m.u64(o + g.value('EntitySpawner+88')))
@check('EntitySpawner+120', 5, NEAR, lambda g: [s for s in g.spawners() if g.m.u64(s + g.value('EntitySpawner+112'))], range(0, 0x180, 8), 'leads to a text whose hash is the stored archetype hash')
def _(g, o, at): return text_hash(g, o + at, g.m.u64(o + g.value('EntitySpawner+112')))
@check('FgAnimData+40', 2, NEAR, lambda g: list(g.anim()), range(0, 0x100, 8), 'leads to an object with a table of joint names')
def _(g, o, at): k = g.m.ptr(o + at); return bool(k) and any(g.names(g.m.ptr(k + x)) for x in range(0, 0x100, 8))
@check('Skeleton+104', 2, NEAR, lambda g: list({k for f in g.anim() if (k := g.m.ptr(f + g.value('FgAnimData+40')))}), range(0, 0x100, 8), 'leads to the table of joint names, each with its hash')
def _(g, o, at): return bool(g.names(g.m.ptr(o + at)))
@check('Skeleton+68', 2, NEAR, lambda g: list(g.skeletons()), range(0, 0x100, 4), 'equals the number of joint names')
def _(g, o, at): return g.m.u32(o + at) == len(g.joints(o))
@check('Skeleton+80', 2, NEAR, lambda g: list(g.skeletons()), range(0, 0x100, 8), 'leads to an object with matching segments and parents')
def _(g, o, at):
    h, n = g.m.ptr(o + at), g.joints(o)
    return bool(h) and (g.segments(h, g.value('Hierarchy+22'), g.value('Hierarchy+44'), len(n)) or g.parents(h, g.value('Hierarchy+60'), n))
def hier(g): return [(h, tuple(g.joints(k))) for k in g.skeletons() if (h := g.m.ptr(k + g.value('Skeleton+80')))]
@check('Hierarchy+22', 2, NEAR, hier, range(0, 0x60), 'number of segments that cover all joints')
def _(g, o, at): return g.segments(o[0], at, g.value('Hierarchy+44'), len(o[1]))
@check('Hierarchy+44', 2, NEAR, hier, range(0, 0x60, 4), 'leads to segments that cover all joints')
def _(g, o, at): return g.segments(o[0], g.value('Hierarchy+22'), at, len(o[1]))
@check('Hierarchy+60', 2, NEAR, hier, range(0, 0x60, 4), 'leads to the parents of the joints')
def _(g, o, at): return g.parents(o[0], at, o[1])
@check('Hierarchy+40', 2, NEAR, hier, range(0, 0x60, 4), 'leads to one rotation matrix per joint')
def _(g, o, at):
    x = g.m.u32(o[0] + at)
    if not x or x > 1 << 24: return False
    for i in range(len(o[1])):
        b = g.m.read(o[0] + x + 48 * i, 48)
        if not b: return False
        f = struct.unpack('<12f', b)
        if any(not 0.98 < sum(v * v for v in f[r:r + 3]) < 1.02 for r in (0, 4, 8)): return False
    return True
# Entries of class tables: 1.0 records which function sits there; elsewhere the same code must be found in exactly one entry.
def tables(objects): return lambda g: list({v: o for o in objects(g) if (v := g.m.ptr(o))}.items())
def slot(g, o, at):
    f = g.m.ptr(o[0] + at); return g.inside(f) and f - g.m.base in g.functions
check('ProcessVt+40', 2, NEAR, tables(lambda g: g.processes()), range(0, 0x400, 8), 'holds the same function as in 1.0')(slot)
check('Player table+5232', 1, 'load any save', tables(lambda g: [p for _, p in g.players()]), range(0, 0x2000, 8), 'holds the same function as in 1.0')(slot)
check('KickCloneJumpProbes:vt+656', 1, 'load any save', tables(lambda g: [j for _, p in g.players() if (j := g.m.ptr(p + g.value('Player+12224')))]), range(0, 0x600, 8), 'holds the same function as in 1.0')(slot)


def version_of_check(c):   # a changed check has to be proven again
    return hashlib.sha256((inspect.getsource(c['test']) + repr((c['tries'], c['need']))).encode()).hexdigest()[:16]


def run(g, c, samples, pause):
    good, seen, objects = collections.Counter(), 0, set()
    for n in range(samples):
        if n: time.sleep(pause)
        g.m.fresh()
        for o in c['objects'](g):
            fits = [at for at in c['tries'] if c['test'](g, o, at)]
            seen += 1; objects.add(o); good.update(fits)
    if len(objects) < c['need']: return None, len(objects), f"only {len(objects)} of {c['need']} objects; {c['hint']}"
    best = [at for at in good if good[at] >= 0.9 * seen]
    rivals = [at for at in good if at not in best and good[at] >= 0.5 * seen]
    if len(best) == 1 and not rivals: return best[0], len(objects), ''
    return None, len(objects), f'no position fits ({len(objects)} objects)' if not best else f'several positions fit: {sorted(best + rivals)}'


class ExeInfo:
    def __init__(s, version):
        from exe import Exe, exe_path
        s.path = exe_path(version); s.exe = Exe(s.path); hits = s.exe.pat('8B C1 48 8D 0D ?? ?? ?? ?? 48 8B 04 C1 C3 CC CC 44 8B C9 48 8D 0D')   # as in the mod's offsets.ini
        targets = {h + 9 + struct.unpack_from('<i', s.exe.t, h + 5 - s.exe.tva)[0] for h in hits}
        s.components = targets.pop() if len(targets) == 1 else None
    def translate(s, functions):
        """functions of 1.0 -> the same code here, if there is exactly one"""
        from exe import Exe, exe_path
        a = Exe(exe_path(vt.BASE)); a.index(); s.exe.index(); out = {}
        for f in functions:
            h = a.n.get(f)
            if h is not None and len(a.ix[h]) == len(s.exe.ix.get(h, ())) == 1: out[f] = s.exe.ix[h][0]
        return out


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('version'); p.add_argument('--pid', type=int); p.add_argument('--base', type=lambda v: int(v, 16)); p.add_argument('--module', default='tlou-ii.exe')
    p.add_argument('--samples', type=int, default=3); p.add_argument('--pause', type=float, default=1); p.add_argument('--only', default=''); p.add_argument('--write', action='store_true')
    a = p.parse_args(); exe = ExeInfo(a.version); proof = json.loads(PROOF.read_text()) if PROOF.is_file() else {}; base = a.version == vt.BASE
    if base and a.write: raise SystemExit('1.0 holds the known numbers; there is nothing to confirm')
    chosen = [c for c in CHECKS if a.only in c['id']]; vtables = [c for c in chosen if c['test'] is slot]
    same = {} if base or not vtables else exe.translate({f for c in vtables for f in proof.get(c['id'], {}).get('functions', [])})
    m = Memory(a.module, a.pid, a.base); g = Game(a.version, m, exe); clear = failed = 0
    if not exe.components: print('note: the list of game components was not found; spawners cannot be reached')
    for c in chosen:
        i = c['id']; old = proof.get(i, {}); proven = old.get('check') == version_of_check(c); g.functions = set()
        if c['test'] is slot:
            if base:   # take the function from the known entry; it must not appear in any other entry
                g.functions = {f - m.base for v, _ in c['objects'](g) if g.inside(f := m.ptr(v + vt.number(i)))}
            else:
                known = old.get('functions', []); g.functions = {same[f] for f in known if f in same}
                if proven and not g.functions: print(f'OPEN   {i}: its function changed or is not unique'); continue
        if not base and not proven: print(f'OPEN   {i}: this check is not proven on 1.0 yet'); continue
        at, n, why = run(g, c, a.samples, a.pause)
        if base:
            ok = at == vt.number(i)
            if at is not None and not ok: failed += 1; proof.pop(i, None); print(f'WRONG  {i}: the check finds {at}; do not use it')
            elif not ok: print(f'OPEN   {i}: {why}')
            else: clear += 1; proof[i] = {'check': version_of_check(c), 'objects': n, **({'functions': sorted(g.functions)} if g.functions else {})}; print(f'PROVEN {i} ({n} objects)')
            continue
        if at is None: print(f'OPEN   {i}: {why}'); continue
        clear += 1; g.found[i] = at; moved = at != vt.number(i); cell = g.t.rows.get(i, {}).get(a.version, '-')
        print(f"CLEAR  {i} = {at} ({n} objects: {c['why']}){f'; MOVED from {vt.number(i)}' if moved else ''}")
        if cell[0].isdigit() and not cell.endswith('?') and int(cell, 0) != at: failed += 1; print(f'WRONG  {i}: already confirmed as {cell}; check by hand')
        elif i in g.values and not cell[0].isdigit() and g.values[i] != at: failed += 1; print(f'WRONG  {i}: the rules find {g.values[i]} in the code; check by hand')
        elif a.write and i in g.t.rows and (cell == '-' or cell.endswith('?')): vt.confirm(a.version, i, f"running game: {c['why']}, {n} objects", at)
    m.close()
    if base: PROOF.write_text(json.dumps(proof, indent=1) + '\n')
    print(f'{clear} of {len(chosen)} checks clear' + ('' if a.write or base else '; nothing written, use --write to confirm'))
    return failed != 0


if __name__ == '__main__': sys.exit(main())
