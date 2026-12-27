"""Which object does each register hold? Straight-line data flow through every function of one exe.

Writes a pickle: for each function the field uses, the calls with their arguments, and what it returns, all written as
('arg', n) / ('ret', function) / ('at', value, offset) = loaded from value+offset / ('sub', value, offset) = the address value+offset / ('glob', rva) /
('comp', n) = game component n.
"""
import capstone, multiprocessing as mp, pickle, sys
from exe import *
R64='rax rbx rcx rdx rsi rdi rbp rsp r8 r9 r10 r11 r12 r13 r14 r15'.split(); FULL={r:r for r in R64}
for r in R64[:8]: FULL['e'+r[1:]]=r; FULL[r[1:]]=r; FULL[r[1:]+'l' if r[1:] in('si','di','bp','sp') else r[1]+'l']=r; FULL[r[1]+'h']=r
for r in R64[8:]:
    for x in 'dwb': FULL[r+x]=r
VOL='rax rcx rdx r8 r9 r10 r11'.split(); ARGS='rcx rdx r8 r9'.split()
MEM=re.compile(r'\[(\w+)(?: \+ (r\w+)(?:\*(\d))?)?(?: ([+-]) (0x[0-9a-f]+|\d+))?\]')
NOWRITE={'cmp','test','push','nop','ret','int3','bt','ucomiss','vucomiss','vcomiss','comiss','vucomisd','vcomisd','vptest','prefetcht0','prefetchw'}
def depth(s):
    n=0
    while s and s[0] in('at','sub'): s=s[1]; n+=1
    return n
def written(m,o):
    if m=='call': return VOL
    if m in('mul','div','idiv','cdq','cqo') or m=='imul' and ',' not in o: return ['rax','rdx']
    if m=='cdqe' or m=='cmpxchg' or 'lock' in m: return ['rax']+[FULL[x] for x in re.findall(r'\w+',o)[-1:] if x in FULL]
    if m.startswith('rep') or m[:4] in('movs','stos') and '[' in o and m!='movss': return ['rcx','rsi','rdi']
    if m in NOWRITE or m[0]=='j': return []
    h=o.split(',')[0].strip(); w=[FULL[h]] if h in FULL else []
    if m in('xchg','xadd'): w+=[FULL[x] for x in re.findall(r'\w+',o.split(',')[-1]) if x in FULL]
    return w
CHKSTK=0x2866000; COMPONENT=0x126cc80   # stack check: keeps the arguments; EngineComponents getter: ecx = which one
STEP=lambda i: i[2]=='add' and re.fullmatch(r'r\w+, 0x[0-9a-f]+',i[3])   # pointer moving through an array
def flow(A,b,e,md):
    code=A.t[b-A.tva:e-A.tva]; I=list(md.disasm_lite(code,b)); at={i[0]:k for k,i in enumerate(I)}
    loops=collections.defaultdict(set); inloop=set(); W=[written(i[2],i[3]) for i in I]
    for k,(ad,sz,m,o) in enumerate(I):
        if m[0]=='j' and o.startswith('0x'):
            t=int(o,16)
            if t<=ad and t in at: loops[t].update(r for j in range(at[t],k+1) if not STEP(I[j]) for r in W[j]); inloop.update(range(at[t],k+1))
    reg={r:('arg',i) for i,r in enumerate(ARGS)}; stk={}; sp=0; bp=None; saved={}; live=True; cst={}; uses=[]; calls=[]; rets=[]
    def slot(base,off): return sp+off if base=='rsp' else bp+off if base=='rbp' and bp is not None else None
    for k,(ad,sz,m,o) in enumerate(I):
        if ad in saved or ad in loops: cst={}
        if ad in saved:
            r2,s2=saved.pop(ad)
            if live: reg={r:v for r,v in reg.items() if r2.get(r)==v}; stk={r:v for r,v in stk.items() if s2.get(r)==v}
            else: reg,stk=dict(r2),dict(s2)
            live=True
        elif not live: reg,stk,live={},{},True
        for r in loops.get(ad,()): reg.pop(r,None)
        mm=MEM.search(o); val=None; src=None
        if mm:
            B,X,sc,sg,n=mm.groups()
            if X and not sc and reg.get(X) and not reg.get(B) and B not in('rsp','rbp'): B,X=X,B   # [index + object + n]
            off=int(n,0)*(-1 if sg=='-' else 1) if n else 0
            if B=='rip': src=('glob',ad+sz+off)
            elif B=='rsp' or B=='rbp' and bp is not None: src=('stk',slot(B,off)) if not X else None
            elif reg.get(B):
                s=reg[B]; src=('at',s,off) if depth(s)<4 else None
                if off>0 and not (X and reg.get(X)): uses.append((s,off,ad,sz,m=='lea'))
        if m=='call' or m=='jmp' and o.startswith('0x') and not b<=int(o,16)<e:
            t=int(o,16) if o.startswith('0x') else None
            a=[reg.get(r) for r in ARGS]
            if t==CHKSTK: continue
            if t: calls.append((t,a,ad))
            n=cst.get('rcx') if t==COMPONENT else None; cst={}
            for r in VOL: reg.pop(r,None)
            if m=='call': reg['rax']=('comp',n) if n is not None else ('ret',t) if t else None
            else: rets.append(('ret',t)); live=False
            continue
        if m[0]=='j':
            if o.startswith('0x'):
                t=int(o,16)
                if t>ad:
                    if t in saved: r2,s2=saved[t]; saved[t]=({r:v for r,v in reg.items() if r2.get(r)==v},{r:v for r,v in stk.items() if s2.get(r)==v})
                    else: saved[t]=(dict(reg),dict(stk))
            if m=='jmp': live=False
            continue
        if m=='ret': rets.append(reg.get('rax')); live=False; continue
        p=[x.strip() for x in o.split(',')]
        if m=='push': sp-=8; stk[sp]=reg.get(p[0]); continue
        if m=='pop': reg[FULL.get(p[0],p[0])]=stk.get(sp); sp+=8; continue
        if p[0]=='rsp' and m in('sub','add') and re.match(r'0x|\d',p[1]): sp+=int(p[1],0)*(-1 if m=='sub' else 1); continue
        if m=='lea' and p[0]=='rbp' and src and src[0]=='stk': bp=src[1]; continue
        if m=='mov' and p[0]=='rbp' and p[1]=='rsp': bp=sp; continue
        if m=='mov' and p[0] in R64:
            if mm: val=stk.get(src[1]) if src and src[0]=='stk' else src
            else: val=reg.get(p[1])
        elif m=='add' and p[0] in R64 and p[1] in R64: a,c=reg.get(p[0]),reg.get(p[1]); val=a if a and not c else c if c and not a else None
        elif m=='add' and p[0] in R64 and mm and src and src[0]=='at' and not reg.get(p[0]): val=src
        elif k in inloop and STEP(I[k]): val=reg.get(p[0])
        elif m=='lea' and p[0] in R64 and src and src[0]=='at' and src[2]>0: val=('sub',src[1],src[2])
        elif m=='add' and p[0] in R64 and reg.get(p[0]) and p[1].startswith('0x') and depth(reg[p[0]])<4: val=('sub',reg[p[0]],int(p[1],16))
        elif m=='mov' and mm and '[' in p[0] and src and src[0]=='stk': stk[src[1]]=reg.get(p[1]) if 'qword' in p[0] else None
        zero=re.fullmatch(r'\[(\w+)(?: \+ (0x[0-9a-f]+|\d+))?\]',p[1]) if m=='lea' and len(p)==2 else None
        num=0 if m=='xor' and len(p)==2 and p[0]==p[1] else int(p[1],0) if m=='mov' and len(p)==2 and re.fullmatch(r'0x[0-9a-f]+|\d+',p[1]) and p[0] in FULL else cst[zero[1]]+int(zero[2] or '0',0) if zero and zero[1] in cst else None
        for r in W[k]: reg.pop(r,None); cst.pop(r,None)
        if num is not None: cst[FULL[p[0]]]=num
        if val: reg[p[0]]=val
        if 'rbp' in W[k]: bp=None
    return uses,calls,rets
def work(q):
    md=capstone.Cs(3,8); md.skipdata=True; out={}
    for b,e in q:
        try: out[b]=flow(X,b,e,md)
        except Exception as x: out[b]=repr(x)
    return out
if __name__=='__main__':
    k=sys.argv[1] if len(sys.argv)>1 else '1.0'; X=load(k); prim(X); L=leaves(X); print('small functions without table entry',len(L)); fs=[f for f in X.f if f[1]-f[0]<60000]+L
    with mp.get_context('fork').Pool() as p: r={}; [r.update(d) for d in p.imap_unordered(work,[fs[i::200] for i in range(200)])]
    bad=[v for v in r.values() if isinstance(v,str)]; print(k,'functions',len(r),'errors',len(bad),collections.Counter(bad).most_common(4))
    pickle.dump({b:v for b,v in r.items() if not isinstance(v,str)},open(sys.argv[2],'wb'))
