"""Build lookup rules for every fixed address in the mod from 1.0 only. Writes rules.json."""
import multiprocessing as mp, subprocess
from exe import *

A=load('1.0'); W=addrs(A); print('addresses',len(W),collections.Counter(q for q,_ in W.values()))
words=set()
for f in glob.glob(REPO+'**/*.*',recursive=True):
    try: words|=set(re.findall(rb'[A-Za-z0-9_?!*/<>=+%-]{3,60}',open(f,'rb').read()))
    except OSError: pass
nm={fnv(w):w.decode() for w in words}
natf=collections.defaultdict(list)
for h,f in A.nat.items(): natf[f].append(h)
names=lambda h: nm.get(struct.unpack('<Q',h)[0],'')
strf=collections.defaultdict(list)
for s,o in A.str.items():
    if len(o)==1 and None not in o: strf[next(iter(o))].append(s)
def rank(s): return (0 if '__cdecl' in s or '::' in s else 1, len(s))
rules={hex(v):{'sec':q,'file':f,'N':[],'S':[],'X':[],'P':[]} for v,(q,f) in W.items()}
for v in W:
    o=rules[hex(v)]
    o['N']=[(h.hex(),names(h)) for h in natf.get(v,[])]
    o['S']=sorted(strf.get(v,[]),key=rank)[:3]
rx=lambda key,mask: b''.join(re.escape(bytes([c])) if m else b'.' for c,m in zip(key,mask))
anch=[(f,('N',max(hs,key=lambda h:bool(names(h))).hex(),names(max(hs,key=lambda h:bool(names(h)))))) for f,hs in natf.items()]
anch+=[(f,('S',sorted(ss,key=rank)[0],'')) for f,ss in strf.items() if f not in natf]
ends=dict(A.f)
for f,a in anch:
    e=ends.get(f)
    if not e or e-f>20000: continue
    _,rf=A.norm(f,e)
    if not any(t in W for _,t in rf): continue
    body=A.t[f-A.tva:e-A.tva]; mk=bytearray(b'\1'*len(body))
    for o,_ in rf: mk[o:o+4]=b'\0\0\0\0'
    for o,t in rf:
        if t not in W or t==f: continue
        for k in range(1,41):
            if o-k<0: break
            r=rx(body[o-k:o],mk[o-k:o])
            if len(re.findall(b'(?=%s)'%r,body,re.S))==1:
                rules[hex(t)]['X'].append((a,r.hex(),e-f)); break
for o in rules.values(): o['X'].sort(key=lambda x:(not x[0][2],x[0][0]!='N' and '__cdecl' not in x[0][1],x[2])); o['nX']=len(o['X']); o['X']=o['X'][:12]
base=IMAGE_BASE
def insns(v,n):
    o=subprocess.run(['objdump','-d','-Mintel','--insn-width=16',f'--start-address={base+v}',f'--stop-address={base+v+n}',exe_path('1.0')],capture_output=True,text=True).stdout
    for l in o.splitlines():
        m=re.match(r'\s*([0-9a-f]+):\t([0-9a-f ]+)\t(.*)',l)
        if m: yield int(m[1],16),bytes.fromhex(m[2]),m[3]
def build(at,loose,tail=None,maxlen=220):
    """grow instruction by instruction from `at` until exactly one hit in .text"""
    p=b''; toks=[]; c=None
    for ip,b,tx in insns(at,maxlen):
        w=set(); nx=ip+len(b)
        for h in re.findall(r'0x[0-9a-f]+|\b[0-9a-f]{9}\b',tx):
            v=int(h,16)
            for q in ((v-nx)&0xffffffff,)+((v&0xffffffff,(-v)&0xffffffff) if loose else ()):
                if q<0x80 and v<base: continue
                i=b.find(struct.pack('<I',q),1)
                if i>0: w|=set(range(i,i+4))
            if loose and re.search(r'\[r[sb]p[+-]'+h,tx) and v<0x80:
                i=max(b.rfind(bytes([v])),b.rfind(bytes([-v&255])))
                if i>1: w.add(i)
        toks+=[None if i in w else x for i,x in enumerate(b)]
        lit=sum(t is not None for t in toks)
        if lit<8: continue
        r=b''.join(b'.' if t is None else re.escape(bytes([t])) for t in toks)
        if c is None:
            c=[m.start() for m in re.finditer(b'(?=%s)'%r,A.t,re.S)]
        else:
            q=re.compile(r,re.S); c=[i for i in c if q.match(A.t,i)]
        if len(c)==1 and lit>=12: return ' '.join('??' if t is None else f'{t:02X}' for t in toks)
def pat(v):
    q=W[v][0]; res=[]
    if q=='.text':
        lim=ends.get(v,v+220)-v
        for b,e,p in A.c:   # the compiler may split one function into adjacent chunks
            if b==v+lim and p==v: lim=e-v
        for l in (True,False):
            p=build(v,l,maxlen=min(220,max(lim,16)))
            if p: res.append(('loose' if l else 'strict',p)); 
            if p: break
    return v,res
with mp.get_context('fork').Pool(5) as p:
    for v,r in p.imap_unordered(pat,W,chunksize=4): rules[hex(v)]['P']=r
# No pattern at the address itself (global data): use a unique pattern around code that refers to it.
need={int(a,16) for a,o in rules.items() if not o['P']}; sites=collections.defaultdict(list)
for b,e in A.f:
    _,rf=A.norm(b,e)
    for o,t in rf:
        if t in need: sites[t].append((b,e,o,[q for q,_ in rf]))
def use(v):
    L=[]
    for b,e,o,rs in sites[v][:40]:
        if len(L)>=3: break
        x=A.t[b-A.tva:e-A.tva]; mk=bytearray(b'\1'*len(x))
        for q in rs: mk[q:q+4]=b'\0'*4
        for pre,post in((8,12),(16,20),(28,32)):
            i=max(0,o-pre); j=min(len(x),o+4+post)
            p=' '.join(f'{c:02X}' if m else '??' for c,m in zip(x[i:j],mk[i:j]))
            if len(A.pat(p))==1: L.append((p,o-i)); break
    return v,L
with mp.get_context('fork').Pool(5) as p:
    for v,L in p.imap_unordered(use,sorted(need)): rules[hex(v)]['U']=L
save('rules.json',rules)
print({k:sum(bool(o.get(k)) for o in rules.values()) for k in 'NSXPU'},'script names known',sum(any(n for _,n in o['N']) for o in rules.values()))
