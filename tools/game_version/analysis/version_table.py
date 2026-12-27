"""Keep src/version/table.txt: values no rule finds, one column per game version.

  version_table.py fill [VERSION ...]      add a column or refresh the proposals (default: every version with an exe)
  version_table.py show VERSION            what is still unconfirmed, and which features wait for it
  version_table.py confirm VERSION ID "how it was checked" [--value N]     after a check in the running game

VERSION is a name from exe.py (10407, 1.4, 1.6) or the name of a new folder in TLOU2_EXE_FOLDER.
Cells: 48 confirmed, 48? proposal (the resolver does not use it), rule (found by rules), - unknown.
The 1.0 column holds the numbers the mod itself uses. A confirmed cell is never changed by `fill`.
"""
import argparse, collections, datetime, json, os, re, struct, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent; ROOT = HERE.parent; RES = ROOT / 'resolver'; RULES = ROOT.parents[1] / 'src/version'; TABLE = RULES / 'table.txt'; BASE = '1.0'
HEAD = ['# Values the resolver has no rule for. Written by analysis/version_table.py; see README.md.',
        '# V name, PE timestamp, image size. T id, then one cell per version: 48 confirmed, 48? proposal (not used), rule = found by rules, - unknown.',
        '# E id, version, where the value comes from or how it was checked. The 1.0 column holds the numbers the mod itself uses.']
USABLE = {'ok', 'weak'}


def number(i): return int(i, 16) if i.startswith('0x') else int(i.rsplit('+', 1)[1])
def text(i, v): return hex(v) if i.startswith('0x') else str(v)


class Table:
    def __init__(s):
        s.versions, s.rows, s.notes = {}, {}, {}
        for l in TABLE.read_text().split('\n') if TABLE.is_file() else []:
            f = l.split('\t')
            if f[0] == 'V': s.versions[f[1]] = (f[2], f[3])
            elif f[0] == 'T': s.rows[f[1]] = dict(zip(s.versions, f[2:], strict=True))
            elif f[0] == 'E': s.notes[f[1], f[2]] = f[3]
    def confirmed(s, i, k): return s.rows.get(i, {}).get(k, '-')[0].isdigit() and not s.rows[i][k].endswith('?')
    def save(s):
        ids = sorted(s.rows, key=lambda i: (not i.startswith('0x'), ':' in i, i.rsplit('+', 1)[0], number(i)))
        out = HEAD + ['\t'.join(['V', k, *v]) for k, v in s.versions.items()]
        out += ['\t'.join(['T', i, *(s.rows[i].get(k, '-') for k in s.versions)]) for i in ids]
        out += ['\t'.join(['E', i, k, s.notes[i, k]]) for i in ids for k in s.versions if (i, k) in s.notes]
        tmp = TABLE.with_suffix('.tmp'); tmp.write_text('\n'.join(out) + '\n'); tmp.replace(TABLE)


def features():
    use = collections.defaultdict(list)
    for n, x in json.loads((ROOT / 'data/features.json').read_text()).items():
        for i in x['addresses'] + x['positions'] + x['fixed_positions']: use[i].append(n)
    return use


def tool():
    exe = RES / 'out/resolver_test'; src = [RULES / 'resolver.cpp', RES / 'main.cpp', RULES / 'resolver.h', RULES / 'image_file.h']
    if not exe.is_file() or exe.stat().st_mtime < max(p.stat().st_mtime for p in src):
        exe.parent.mkdir(exist_ok=True)
        subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++20', '-O2', '-I' + str(RULES.parent), *map(str, src[:2]), '-o', str(exe)], check=True)
    return str(exe)


def dump(path):
    """what the rules alone find in this exe: id -> (status, value, places)"""
    r = subprocess.run([tool(), str(RULES / 'rules.txt'), '-', path, '--dump'], capture_output=True, text=True)
    if r.returncode: raise SystemExit(f'{path}: {r.stdout.strip()}')
    return {f[0]: (f[1], int(f[2]), int(f[3])) for f in (l.split('\t') for l in r.stdout.splitlines())}


def field_data(k, ids):
    """how often each number is used at the same place in this version, and where it moved"""
    uses, moves = ROOT / f'data/field-uses-{k}.json', ROOT / f'data/fields-{k}.json'
    need = {f'field+{number(i)}' for i in ids if '+' in i}
    if not uses.is_file() or not moves.is_file() or need - set(json.loads(uses.read_text())):
        print(f'{k}: comparing all functions with {BASE} ...', flush=True)
        subprocess.run([sys.executable, str(HERE / 'compare_fields.py'), k], check=True, stdout=subprocess.DEVNULL)
    shift = collections.defaultdict(dict)
    for e in json.loads(moves.read_text()): shift[f"{e['kind']}+{e['from']}"][e['to']] = len(e['functions'])
    return json.loads(uses.read_text()), shift


def propose_position(i, rule, uses, shift):
    n = number(i); status, value, places = rule
    if status == 'too few sources': return value, f'read from {places} place{"s" * (places > 1)} in the code'
    key = f"{'vcall' if ':vt+' in i or ' table+' in i else 'field'}+{n}"; same, moved = uses.get(key, 0), shift.get(key, {})
    if n < 256: return n, f'same number as in {BASE}; too common to compare'
    if not same and not moved: return n, f'same number as in {BASE}; no comparable use found'
    to = max(moved, key=moved.get, default=None)
    if to is not None and moved[to] > same: return to, f'moved from {n} in {moved[to]} functions, unchanged in {same} places'
    return n, f'unchanged in {same} places of all object types' + (f', but moved to {to} in {moved[to]} functions' if moved else ', moved nowhere')


def propose_addresses(k, ids):
    from check_rules import reference
    from exe import Exe, exe_path
    A, B, votes = Exe(exe_path(BASE)), Exe(exe_path(k)), {}
    A.index(); B.index(); want = {int(i, 16): (A.off2sec(int(i, 16)), '') for i in ids}
    found = reference(A, B, want, votes); out = {}
    for i in ids:
        c = votes.get(int(i, 16))
        if i in found: out[i] = found[i], f'{c[found[i]]} of {sum(c.values())} points from identical functions and names lead here' if c else 'only function nearby that starts with the same code'
    return out


def fill(names):
    from exe import FOLDERS, exe_path
    t = Table(); use = features(); known = list(dict.fromkeys([BASE, *t.versions, *(names or FOLDERS)])); paths = {k: exe_path(k) for k in known}
    for k, p in paths.items():
        with open(p, 'rb') as f: h = f.read(4096)
        pe, = struct.unpack_from('<I', h, 0x3c); ident = tuple(hex(struct.unpack_from('<I', h, pe + o)[0]) for o in (8, 80))
        if t.versions.get(k, ident) != ident: raise SystemExit(f'{k}: this is a different exe than the one in the table')
        if (other := next((o for o, v in t.versions.items() if v == ident and o != k), None)): raise SystemExit(f'{k}: same exe as {other}')
        t.versions[k] = ident
    tool()
    with ThreadPoolExecutor(4) as pool: found = dict(zip(known, pool.map(dump, paths.values())))
    missing = ('missing', 0, 0); every = sorted(set(use) | {i for d in found.values() for i in d})
    gap = {k: [i for i in every if found[k].get(i, missing)[0] not in USABLE] for k in known}
    # helper addresses only serve as starting points and have no use of their own
    rows = {i for k in known for i in gap[k] if i in use or not i.startswith('0x')} | {i for i in t.rows if any(t.confirmed(i, k) for k in known if k != BASE)}
    t.rows = {i: {**t.rows.get(i, {}), BASE: text(i, number(i))} for i in rows}
    with ThreadPoolExecutor(2) as pool:   # each comparison already uses several processes
        data = dict(zip(known, pool.map(lambda k: field_data(k, gap[k]) if k != BASE and k in (names or known) else ({}, {}), known)))
    for k in known:
        if k == BASE: continue
        fresh = k in (names or known); ids = [i for i in sorted(rows) if i in set(gap[k])]
        uses, shift = data[k]
        address = propose_addresses(k, [i for i in ids if i.startswith('0x')]) if fresh and any(i.startswith('0x') for i in ids) else {}
        for i in sorted(rows):
            rule = found[k].get(i, missing)
            if t.confirmed(i, k):
                if rule[0] not in {'missing', 'conflict'} and rule[1] != int(t.rows[i][k], 0): print(f'WARNING {k} {i}: confirmed as {t.rows[i][k]}, but the code says {rule[1]}')
                continue
            if i not in ids: t.rows[i][k] = 'rule'; t.notes.pop((i, k), None); continue
            if not fresh: t.rows[i].setdefault(k, '-'); continue
            value, why = address.get(i, (None, 'nothing found')) if i.startswith('0x') else propose_position(i, rule, uses, shift)
            t.rows[i][k] = '-' if value is None else text(i, value) + '?'; t.notes[i, k] = why
    t.notes = {(i, k): v for (i, k), v in t.notes.items() if i in t.rows}
    t.save()
    for k in known[1:]:
        c = collections.Counter('rule' if r[k] == 'rule' else 'unknown' if r[k] == '-' else 'proposed' if r[k].endswith('?') else 'confirmed' for r in t.rows.values())
        moved = [f'{i}={r[k]}' for i, r in sorted(t.rows.items()) if not i.startswith('0x') and r[k][0].isdigit() and r[k].rstrip('?') != r[BASE]]
        print(f'{k}: {dict(c)}' + (f'; changed: {", ".join(moved)}' if moved else ''))


def show(k):
    t = Table(); use = features()
    if k not in t.versions: raise SystemExit(f'{k} is not in the table; run fill first')
    rest = sorted((i for i, r in t.rows.items() if r.get(k, '-') == '-' or r[k].endswith('?')), key=lambda i: (-len(use[i]), i))
    for i in rest: print(f"{i:34} {t.rows[i][k]:>10}  {t.notes.get((i, k), '')}  [{', '.join(use[i]) or 'no feature'}]")
    wait = collections.Counter(n for i in rest for n in use[i])
    print(f'{len(rest)} unconfirmed. Features by number of open values:', ', '.join(f'{n} {c}' for n, c in sorted(wait.items(), key=lambda z: z[1])) or 'none')


def confirm(k, i, how, value):
    t = Table()
    if k == BASE or k not in t.versions: raise SystemExit(f'{k}: no column to confirm')
    if i not in t.rows: raise SystemExit(f'{i}: not in the table')
    if not how.strip() or re.search(r'[\t\n\r]', how): raise SystemExit('Say in one line how it was checked')
    cell = t.rows[i][k]
    if value is None:
        if not cell.endswith('?'): raise SystemExit(f'{i} is "{cell}" in {k}; give --value to set it')
        value = int(cell[:-1], 0)
    t.rows[i][k] = text(i, value); t.notes[i, k] = f'{datetime.date.today()} {how.strip()}'; t.save()
    print(f'{k} {i} = {t.rows[i][k]}')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter); s = p.add_subparsers(dest='do', required=True)
    s.add_parser('fill').add_argument('version', nargs='*'); s.add_parser('show').add_argument('version')
    c = s.add_parser('confirm'); c.add_argument('version'); c.add_argument('id'); c.add_argument('how'); c.add_argument('--value', type=lambda v: int(v, 0))
    a = p.parse_args()
    fill(a.version) if a.do == 'fill' else show(a.version) if a.do == 'show' else confirm(a.version, a.id, a.how, a.value)
