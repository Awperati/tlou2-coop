"""Find the game code that uses an open value: a debugger watches the value in the running game 1.0.

  trace.py [--only TEXT] [--seconds N] [--write] [--pid N] [--base HEX]
  trace.py --at ADDRESS --id TYPE+POSITION      watch an address you found yourself (hex, in the running game)

Always 1.0: there the number is known, so an instruction that uses exactly this number on this object is proof. With --write the place goes
into data/found-places.tsv; analysis/rebuild.sh makes a rule of it, which then works in every version. Never writes game memory.
Attaching stops the game for a moment, and every access costs time, so it can stutter. Run live/build.sh first.
"""
import argparse, bisect, os, subprocess, sys
import discover as d
from exe import load, leaves, prim
PLACES = d.ROOT / 'data/found-places.tsv'


def meshes(g):
    for p in g.processes():
        c = g.m.ptr(p + g.value('Process+432')); a, n = (g.m.ptr(c + g.value('DrawControl+8')), g.m.u32(c + g.value('DrawControl+20'))) if c else (None, 0)
        yield from (a + 912 * i for i in range(min(n or 0, 64)) if a)
EXTRA = {'MeshEntry+24': (meshes, 'change the outfit or weapon, or open the photo mode')}
def objects(i):
    if i in EXTRA: return EXTRA[i]
    c = next((c for c in d.CHECKS if c['id'] == i), None); return c and ((lambda g: (o[0] if isinstance(o, tuple) else o for o in c['objects'](g))), c['hint'])


def trace(m, exe, seconds, at):
    """[(watch, count, instruction, displacement, sure, access, text)], summary"""
    name = os.environ.get('TRACE') or str(d.HERE / 'out' / ('trace.exe' if 'microsoft' in os.uname().release.lower() else 'trace'))
    if name.endswith('.exe'): exe = subprocess.run(['wslpath', '-w', exe], capture_output=True, text=True, check=True).stdout.strip()
    # never kill it: only its own end removes the watchpoints
    p = subprocess.Popen([name, str(m.pid), f'{m.base:x}', exe, str(seconds), *(f'{a:x},4' for a in at)], stdout=subprocess.PIPE, text=True, start_new_session=True)
    while True:
        try: out = p.communicate()[0]; break
        except KeyboardInterrupt: print('ending the debugger ...'); p.terminate() if not name.endswith('.exe') else None
    f = [l.split('\t') for l in out.splitlines()]
    if not f or f[0][0] != 'ok' or f[-1][0] != 'done': raise SystemExit('trace: ' + (' '.join(f[-1][1:]) if f else 'no answer'))
    return [(int(x[1]), int(x[2]), int(x[3], 16), int(x[4]), x[5] == 'sure', x[6], x[7]) for x in f if x[0] == 'hit'], f[-1][1:]


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--pid', type=int); p.add_argument('--base', type=lambda v: int(v, 16)); p.add_argument('--module', default='tlou-ii.exe'); p.add_argument('--seconds', type=int, default=20)
    p.add_argument('--only', default=''); p.add_argument('--at', type=lambda v: int(v, 16)); p.add_argument('--id'); p.add_argument('--write', action='store_true'); a = p.parse_args()
    if (a.at is None) != (a.id is None) or a.id and not a.id.rpartition('+')[2].isdigit(): p.error('--at and --id TYPE+POSITION belong together')
    exe = d.ExeInfo('1.0'); m = d.Memory(a.module, a.pid, a.base); g = d.Game('1.0', m, exe)
    A = load('1.0'); prim(A); F = sorted(A.f + leaves(A)); starts = [b for b, _ in F]; missing = 0   # the same functions as in find_position_rules.py
    known = {tuple(l.split('\t')[:3]) for l in PLACES.read_text().split('\n')}
    for i in [a.id] if a.id else [i for i in g.t.rows if a.only in i and not i.startswith('0x')]:
        find = ((lambda _: [a.at - d.vt.number(i)]), '') if a.id else objects(i); n = d.vt.number(i)
        if not find: missing += 1; print(f'OPEN   {i}: no way to reach the object; find its address yourself and use --at'); continue
        at = [o + n for o in dict.fromkeys(find[0](g)) if (o + n) % 4 == 0][:4]
        if not at: missing += 1; print(f'OPEN   {i}: no object found; {find[1]}'); continue
        print(f'{i}: watching {len(at)} objects for up to {a.seconds} s ...', flush=True)
        hits, (total, unknown, outside, why) = trace(m, exe.path, a.seconds, at); m.fresh(); new = []
        for w, count, ad, disp, sure, access, text in sorted(hits, key=lambda h: -h[1]):
            f = bisect.bisect_right(starts, ad) - 1; inside = f >= 0 and ad < F[f][1]; good = disp == n and inside
            if disp == n and not inside: print('  note: the next one uses the right number in a later part of a function; add it to found-places.tsv by hand, with its bytes')
            line = (i, hex(starts[f]), hex(ad)) if inside else None
            print(f"  {'FOUND' if good else 'other'}  {ad:#x} {text}  [{access}, {count}x{'' if sure else ', own address overwritten'}]" + ('' if good else '  different number or no function'))
            if good and line not in known: known.add(line); new.append(line)
        print(f'  {total} accesses, {unknown} not assigned, {outside} outside the game code (for example by the mod); {why}')
        if not any(h[3] == n for h in hits): missing += 1; print(f'OPEN   {i}: nothing usable seen; {find[1]}')
        elif a.write and new:
            with open(PLACES, 'a') as f: f.writelines('\t'.join((*l, 'debugger')) + '\n' for l in new)
            print(f'  {len(new)} places written; now run analysis/rebuild.sh')
        if why == 'the game ended': break
    m.close(); return missing != 0


if __name__ == '__main__': sys.exit(main())
