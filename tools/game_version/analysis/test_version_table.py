"""Test version_table.py in a temporary copy: 1.6 plays an unknown new version. Needs the same settings as the other scripts."""
import json, os, shutil, subprocess, sys, tempfile
from pathlib import Path
from exe import ROOT, copy_to, FOLDERS, exe_path

fails = 0
def check(ok, what):
    global fails; fails += not ok; print('  PASS ' if ok else '  FAIL ', what)
def without(text, *ids):   # the rules file as if these positions had no rule
    out, keep = [], True
    for l in text.split('\n'):
        if l[:2] in ('A\t', 'O\t', 'R\t'): keep = True
        if keep: out.append(l)
        if l[:2] == 'O\t' and l[2:] in ids: keep = False
    return '\n'.join(out)
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp); work = copy_to(tmp / 'copy'); rules_dir = tmp / 'copy/src/version'
    for name, k in ((FOLDERS['1.0'], '1.0'), ('new-game', '1.6'), ('twin', '1.0')):
        (tmp / 'exes' / name).mkdir(parents=True); (tmp / 'exes' / name / 'tlou-ii.exe').symlink_to(exe_path(k))
    env = {**os.environ, 'TLOU2_EXE_FOLDER': str(tmp / 'exes'), 'PYTHONDONTWRITEBYTECODE': '1'}; table = rules_dir / 'table.txt'
    def run(*a, exact=True):
        r = subprocess.run([sys.executable, str(work / 'analysis/version_table.py'), *a], env=env, capture_output=True, text=True)
        if exact and r.returncode: raise SystemExit(r.stdout + r.stderr)
        return r
    def cells(): return {f[1]: f[2:] for f in (l.split('\t') for l in table.read_text().split('\n')) if f[0] == 'T'}
    # Without any address rule every address must be proposed; the rules of the real run give the expected answers.
    rules = rules_dir / 'rules.txt'; full = rules.read_text(); known = json.loads((ROOT / 'data/reference-1.6.json').read_text())
    out, keep = [], True
    for l in full.split('\n'):
        if l[:2] in ('A\t', 'O\t', 'R\t'): keep = l[0] != 'A'
        if keep: out.append(l)
    table.unlink(missing_ok=True); rules.write_text('\n'.join(out)); run('fill', 'new-game'); c = cells()
    got = {i: v for i, v in c.items() if i.startswith('0x')}
    wrong = [i for i, v in got.items() if v[1] != '-' and int(v[1].rstrip('?'), 16) != known[i]]; none = [i for i, v in got.items() if v[1] == '-']
    ids = {i for l in full.split('\n') if l[:2] == 'R\t' for i in l.split('\t')[2:] if i.startswith('0x')}   # every address a feature uses
    check(ids and set(got) == ids and not wrong, f'new version without address rules: {len(got) - len(none)} of {len(got)} addresses proposed, {len(wrong)} wrong, {len(none)} unknown')
    check(all(v[1] == '-' or v[1].endswith('?') for v in c.values()), 'nothing is confirmed by the script itself')
    # With the rules: only the gaps stay; a confirmed cell survives another fill.
    i = 'EntitySpawner+48'; rules.write_text(without(full, i, 'FgAnimData+40')); run('fill', 'new-game'); c = cells(); check(not any(i.startswith('0x') for i in c), 'addresses with rules leave the table')
    check(c[i] == ['48', '48?'], 'a position without a rule is proposed')
    check(run('confirm', 'new-game', i, ' ', exact=False).returncode != 0 and run('confirm', '1.0', i, 'x', exact=False).returncode != 0, 'confirming needs an explanation and never touches 1.0')
    run('confirm', 'new-game', i, 'test: text starts with npc-'); run('confirm', 'new-game', 'FgAnimData+40', 'test: wrong on purpose', '--value', '48')
    rules.write_text(without(full, i))
    r = run('fill'  , 'new-game'); c = cells(); check(c[i] == ['48', '48'] and 'test: text starts with npc-' in table.read_text(), 'a confirmed value and its reason survive another fill')
    check('WARNING new-game FgAnimData+40' in r.stdout, 'a confirmed value that contradicts the code gives a warning')
    r = subprocess.run([str(work / 'resolver/out/resolver_test'), str(rules), str(table), exe_path('1.6'), '--dump'], capture_output=True, text=True).stdout
    check(f'{i}\ttable\t48' in r and 'FgAnimData+40\tconflict' in r and 'MeshEntry+24\tin the table, not confirmed' in r, 'the resolver uses only the confirmed value')
    check('same exe as' in run('fill', 'twin', exact=False).stderr, 'the same exe under another name is refused')
print('TABLE TEST', 'FAILED' if fails else 'PASSED'); sys.exit(fails != 0)
