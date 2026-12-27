"""Test discover.py against fake_game: known layout as 1.0, then as 1.6 with moved positions. Uses a temporary copy; no real game."""
import json, os, shutil, subprocess, sys, tempfile
from pathlib import Path
import discover as d
from exe import MOD, ROOT, copy_to, exe_path

fails = 0
def check(ok, what):
    global fails; fails += not ok; print('  PASS ' if ok else '  FAIL ', what)
info = {k: d.ExeInfo(k) for k in ('1.0', '1.6')}; a = info['1.0'].exe; a.index(); b = info['1.6'].exe; b.index()
fns = []   # three functions that exist exactly once in both versions
for f, _ in a.f[5000:]:
    h = a.n[f]
    if len(a.ix[h]) == len(b.ix.get(h, ())) == 1: fns.append((f, b.ix[h][0]))
    if len(fns) == 3: break
LAYOUT = dict(name=40, crouch=5232, jump=656, parents=60, handle=8, spawner=48)
MOVED = LAYOUT | dict(spawner=56, jump=664); RULES = LAYOUT | dict(parents=64, crouch=5240)   # values from the table, values from rules
def without(text, *ids):   # the rules file as if these positions had no rule
    out, keep = [], True
    for l in text.split('\n'):
        if l[:2] in ('A\t', 'O\t', 'R\t'): keep = True
        if keep: out.append(l)
        if l[:2] == 'O\t' and l[2:] in ids: keep = False
    return '\n'.join(out)
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp); work = copy_to(tmp / 'copy'); rules_dir = tmp / 'copy/src/version'; (work / 'data/live-proof.json').unlink(missing_ok=True)
    r = rules_dir / 'rules.txt'; r.write_text(without(r.read_text(), 'EntitySpawner+48', 'FgAnimData+40', 'KickCloneJumpProbes:vt+656'))
    subprocess.run([sys.executable, str(work / 'analysis/version_table.py'), 'fill'], check=True, stdout=subprocess.DEVNULL)
    fake = tmp / 'fake'; subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++20', '-O1', '-Wall', '-Wextra', f'-I{MOD}/src', str(ROOT / 'live/fake_game.cpp'), '-o', str(fake)], check=True)
    env = {**os.environ, 'MEMREAD': str(ROOT / 'live/out/memread')}; table = rules_dir / 'table.txt'
    def play(version, layout, *args, i=0, exe=None):
        x = exe or version; o = {**layout, 'id': 148, 'components': info[x].components, 'players': rva[x], 'nameFn': fns[0][x == '1.6'], 'crouchFn': fns[1][x == '1.6'], 'jumpFn': fns[2][x == '1.6']}
        g = subprocess.Popen([str(fake), exe_path(x), *(f'{k}={v}' for k, v in o.items())], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        try:
            r = subprocess.run([sys.executable, str(work / 'live/discover.py'), version, '--pid', str(g.pid), '--base', g.stdout.readline().strip(), '--samples', '2', '--pause', '0', *args], env=env, capture_output=True, text=True, timeout=100)
        finally: g.stdin.close(); g.wait()
        return r.returncode, r.stdout + r.stderr
    rva = {'1.0': 0x411a510, '1.6': json.loads((ROOT / 'data/reference-1.6.json').read_text())['0x411a510']}
    n = len(d.CHECKS); before = table.read_text()
    code, out = play('1.6', LAYOUT); check(out.count('not proven on 1.0') + out.count('its function changed') == n and '0 of' in out, 'nothing is used before it is proven on 1.0')
    code, out = play('1.0', LAYOUT); check(code == 0 and out.count('PROVEN') == n, f'all {n} checks find the known numbers in 1.0'); shown = out
    proof = (work / 'data/live-proof.json').read_text()
    code, out = play('1.0', LAYOUT | {'spawner': 64}, '--only', 'EntitySpawner+48'); check(code == 1 and 'WRONG  EntitySpawner+48' in out and 'EntitySpawner+48"' not in (work / 'data/live-proof.json').read_text(), 'a check that finds another number in 1.0 is not used')
    (work / 'data/live-proof.json').write_text(proof)
    code, out = play('1.6', LAYOUT); check(out.count('CLEAR') == n and 'MOVED' not in out and table.read_text() == before, 'unchanged positions are found in 1.6, nothing is written without --write')
    code, out = play('1.6', MOVED, '--write'); t = {f[1]: f[-1] for f in (l.split('\t') for l in table.read_text().split('\n')) if f[0] == 'T'}
    want = {'EntitySpawner+48': '56', 'KickCloneJumpProbes:vt+656': '664', 'FgAnimData+40': '40'}
    check(all(t[k] == v for k, v in want.items()), 'moved positions are found and confirmed' + ('' if all(t[k] == v for k, v in want.items()) else f' {({k: t[k] for k in want})}\n{out}'))
    code, out = play('1.6', RULES); check(code == 1 and 'WRONG  Hierarchy+60: the rules find 60' in out and 'WRONG  Player table+5232: the rules find 5232' in out, 'a contradiction with the rules is reported')
    code, out = play('1.6', LAYOUT, '--only', 'EntitySpawner+48'); check(code == 1 and 'already confirmed as 56' in out, 'a contradiction with a confirmed value is reported')
    code, out = play('1.6', LAYOUT, exe='1.0'); check(code != 0 and 'is not 1.6' in out, 'the wrong game version is refused')
    r = subprocess.run([env['MEMREAD'], 'no-such-game.exe'], capture_output=True, text=True); check(r.returncode == 1 and r.stdout.startswith('error'), 'a game that is not running gives an error')
    if shown.count('PROVEN') != n: print(shown)
print('LIVE TEST', 'FAILED' if fails else 'PASSED'); sys.exit(fails != 0)
