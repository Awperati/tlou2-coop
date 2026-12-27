"""Write data/dependencies.tsv: everything in the mod that depends on the game version, with purpose, file and how sure we are.

Run after rebuild.sh. "certain": two kinds of rules agree in that version, or three places in code. "likely": found, but on less.
Nothing here is tested in the game.
"""
import collections, json, re
from pathlib import Path
from version_table import dump, features, ROOT
from exe import RULES, exe_path
D=ROOT/'data'; read=lambda n: json.loads((D/n).read_text()); ADDR,USES,use=read('addresses.json'),read('positions.json'),features()
hooks=dict(l.split('\t') for l in (ROOT/'hooks/targets.txt').read_text().splitlines()); V=('1.0','10407','1.4','1.6'); R={k:dump(str(exe_path(k))) for k in V}
files=read('rules.json'); kinds=collections.defaultdict(set); cur=None
for l in (RULES/'rules.txt').read_text().splitlines():
    f=l.split('\t'); cur=f[1] if f[0] in 'AO' else cur
    if f[0] not in 'AOR': kinds[cur].add(f[0])
out=['# kind\tid\tpurpose\tfiles\trules\t'+'\t'.join(V)]; n=collections.Counter()
def cell(k,i,pos):
    s,v,c=R[k].get(i,('missing',0,0))
    if s not in('ok','weak'): r='unknown'
    else: r=('certain ' if (c>=3 if pos else s=='ok' and len(kinds[i])>1) else 'likely ')+(str(v) if pos else hex(v))+(' moved' if pos and v!=int(i.rsplit('+',1)[1]) else '')
    n['position' if pos else 'address',k,r.split()[0]]+=1; return r
for a,o in ADDR.items():
    if a not in kinds: continue
    ru=o['rules']; name=(ru.get('name') or {}).get('name') or str(ru.get('text') or '')[:120]; what=('hook: '+hooks[a]+'; ' if a in hooks else '')+(name+'; ' if name else '')+'used for: '+', '.join(use.get(a,['?']))
    out.append('\t'.join(['address',a,what.replace('\t',' ').replace('\n',' '),files[a]['file'],''.join(sorted(kinds[a])),*(cell(k,a,False) for k in V)]))
for p in sorted(use):
    if '+' in p: out.append('\t'.join(['position',p,'used for: '+', '.join(use[p]),', '.join(sorted({u[0] for u in USES.get(p.rsplit('+',1)[1],[])})),''.join(sorted(kinds[p])),*(cell(k,p,True) for k in V)]))
for c,w in(('1','clock, controller slots'),('6','level manager'),('16','character manager'),('19','process manager')): out.append('\t'.join(['component',c,w,'game_bridge.cpp, fiber_hook.cpp','check_components.py',*['same number']*4]))
(D/'dependencies.tsv').write_text('\n'.join(out)+'\n'); print(len(out)-1,'entries'); print(*sorted(f'{k[0]} {k[1]} {k[2]}: {v}' for k,v in n.items()),sep='\n')
