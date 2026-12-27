"""Compare field positions in paired functions: compare_fields.py 10407|1.4|1.6. Needs Capstone.

Also lists every number in the mod source that looks like a position and shifts somewhere in that version.
"""
import sys, difflib, bisect as bs, multiprocessing as mp
import capstone
from exe import *

k=sys.argv[1]
A=Exe(exe_path('1.0')); B=Exe(exe_path(k)); A.index(); B.index()
M={l[0]:B.ix[h][0] for h,l in A.ix.items() if h in B.ix and len(l)==len(B.ix[h])==1}
# keep an order-preserving chain, then pair what lies between anchors
an=[]; last=-1
srt=sorted(M.items())
tails=[];idx=[];prev=[None]*len(srt)
for i,(a,b) in enumerate(srt):
    j=bs.bisect_left(tails,b)
    if j==len(tails): tails.append(b); idx.append(i)
    else: tails[j]=b; idx[j]=i
    prev[i]=idx[j-1] if j else None
i=idx[-1]; ch=[]
while i is not None: ch.append(srt[i]); i=prev[i]
ch.reverse(); ea,eb=dict(A.f),dict(B.f); pairs=[]; amb=0
for (a0,b0),(a1,b1) in zip(ch,ch[1:]):
    ga=A.st[bs.bisect_right(A.st,a0):bs.bisect_left(A.st,a1)]; gb=B.st[bs.bisect_right(B.st,b0):bs.bisect_left(B.st,b1)]
    if len(ga)==len(gb): pairs+=zip(ga,gb)
    elif ga and gb:
        sm=difflib.SequenceMatcher(None,[A.n[x] for x in ga],[B.n[x] for x in gb],False)
        for t,i,j,x,y in sm.get_opcodes():
            if j-i==y-x: pairs+=zip(ga[i:j],gb[x:y])
            else: amb+=max(j-i,y-x)
same=[a for a,b in ch]+[a for a,b in pairs if A.n[a]==B.n[b]]; diff=[(a,b) for a,b in pairs if A.n[a]!=B.n[b] and M.get(a,b)==b]
RX=re.compile(r'\[(r(?!sp|ip|bp)\w+)(?: \+ r\w+(?:\*\d)?)? \+ (0x[0-9a-f]+)\]'); NUM=re.compile(r'0x[0-9a-f]+|\b\d+\b')
def dis(md,x,b,e): return [(m,o) for _,_,m,o in md.disasm_lite(x.t[b-x.tva:e-x.tva],b)]
def work(z):
    sm,df=z; md=capstone.Cs(3,8); md.skipdata=True; use=collections.Counter(); chg=collections.defaultdict(list); imm=collections.defaultdict(list); keep=collections.Counter(); real=0
    for a in sm:
        for m,o in dis(md,A,a,ea[a]):
            if '+ 0x' in o:
                q=RX.search(o)
                if q: use[(m=='call' or m=='jmp',int(q[2],16))]+=1
    for a,b in df:
        x,y=dis(md,A,a,ea[a]),dis(md,B,b,eb[b])
        nx=[m+NUM.sub('N',re.sub(r'\b(r\w\w?|e\w\w|r\d+[dwb]?|[abcd][lx]|[sd]il?|bp?l)\b','R',o)) for m,o in x]; ny=[m+NUM.sub('N',re.sub(r'\b(r\w\w?|e\w\w|r\d+[dwb]?|[abcd][lx]|[sd]il?|bp?l)\b','R',o)) for m,o in y]
        if nx==ny: al=zip(x,y)
        else:
            if len(nx)*len(ny)>3e7: continue
            al=[p for t,i,j,u,v in difflib.SequenceMatcher(None,nx,ny,False).get_opcodes() if t=='equal' for p in zip(x[i:j],y[u:v])]
        d=0
        for (m,o),(_,p) in al:
            if o==p: 
                q=RX.search(o)
                if q: keep[(m=='call' or m=='jmp',int(q[2],16))]+=1
                continue
            q,r=RX.search(o),RX.search(p)
            if q and r:
                key=(m=='call' or m=='jmp',int(q[2],16)); v=int(r[2],16)
                if v!=key[1]: chg[(key,v)].append(a); d=1
                else: keep[key]+=1
            elif m in('add','imul','sub','lea') and 'rsp' not in o and 'rip' not in o:
                u,w=NUM.findall(o)[-1:],NUM.findall(p)[-1:]
                if u!=w and u and w and 0x80<=int(u[0],0)<0x20000 and int(w[0],0)<0x20000: imm[(m,int(u[0],0),int(w[0],0))].append(a)
        real+=d
    return use,dict(chg),dict(imm),keep,real
n=5; 
with mp.get_context('fork').Pool(n) as p: R_=p.map(work,[(same[i::n*4],diff[i::n*4]) for i in range(n*4)],chunksize=1)
use,keep=collections.Counter(),collections.Counter(); chg=collections.defaultdict(list); imm=collections.defaultdict(list); real=0
for u,c,i,q,r in R_:
    use+=u; keep+=q; real+=r
    for x,y in c.items(): chg[x]+=y
    for x,y in i.items(): imm[x]+=y
print('#',k,'functions',len(A.f),'same',len(same),'paired different',len(diff),'unpaired',len(A.f)-len(same)-len(diff),'with changed field numbers',real)
save(f'fields-{k}.json',[{'kind':'vcall' if q else 'field','from':o,'to':v,'functions':[hex(f) for f in sorted(set(l))],'unchanged_uses':use[(q,o)]+keep[(q,o)]} for ((q,o),v),l in sorted(chg.items(),key=lambda z:-len(set(z[1])))])
save(f'field-uses-{k}.json',{f'{"vcall" if q else "field"}+{v}':use[(q,v)]+keep[(q,v)] for q in(False,True) for v in sorted({int(p.rsplit('+',1)[1]) for x in read('features.json').values() for p in x['positions']+x['fixed_positions']}|{int(p.rsplit('+',1)[1]) for p in read('position-rules.json')['positions']})})
sh=collections.defaultdict(collections.Counter)
for (key,v),l in chg.items():
    if key[1]<0x100000: sh[key][v]+=len(set(l))
pos=collections.defaultdict(list)
for f in sorted(glob.glob(REPO+'src/mod/*')+glob.glob(REPO+'src/vm/*')):
    for i,l in enumerate(open(f,errors='replace'),1):
        c=re.sub(r'"[^"]*"','""',l.split('//')[0])
        if not re.search(r'Read|reinterpret_cast|Write|memcpy|\b(p|b|np|proc|player|npc|ctl|ctx|vt|mgr)\b *\+',c): continue
        for m in re.finditer(r'(\w+(?:\(\w*\))?\)?|\)) ?\+ ?(0x[0-9A-Fa-f]+|\d+)(?:u|ull)?\b(?! ?\*)',c):
            if 8<=int(m[2],0)<0x20000: pos[int(m[2],0)].append(f'{f[len(REPO):]}:{i}')
print('positions in mod code',len(pos))
for v in sorted(pos):
    for q in(False,True):
        if (q,v) in sh: print('  ','vcall' if q else 'field',v,'unchanged uses',use[(q,v)]+keep[(q,v)],'shifts',dict(sh[(q,v)].most_common(3)),pos[v][:2])
print('large positions (>=1000), shifts:',{v:dict(sh.get((False,v),{})) for v in sorted(pos) if v>=1000})
