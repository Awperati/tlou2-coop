"""Independent second rules, made from 1.0 only, for addresses that rest on one pattern. Writes data/second-rules.json.

U: code elsewhere that calls or uses the address. D: one of the functions registered under this script name.
T: entry next to a uniquely named function in a function table.
"""
import array
from exe import *
W=[int(x,16) for x in '0xb3c330 0xb92990 0xc31230 0xc34c80 0xc5a3b0 0x1a4e210 0x36a8658 0x40fc880 0x412bc10 0xec4780 0xec4790 0xed9bf0 0xbc5160'.split()]
A=load('1.0'); prim(A); t=A.t; rules={hex(v):[] for v in W}
known=json.loads((OUT/'rules.json').read_text())
sites=collections.defaultdict(list); want=set(W)
for sh in range(4):
    a=array.array('i'); a.frombytes(t[sh:sh+(len(t)-sh)//4*4]); base=A.tva+sh+4
    for i,v in enumerate(a):
        if base+4*i+v in want: sites[base+4*i+v].append(sh+4*i)
OPS=re.compile(rb'(?:[\xe8\xe9]|[\x8b\x89\x8d\x10\x11\x28\x29\x6e\x7e][\x05\x0d\x15\x1d\x25\x2d\x35\x3d])$',re.S)
def hits(rx): return sum(1 for _ in re.finditer(b'(?=%s)'%rx,t,re.S))
for v in W:
    used=set()
    for p,off in known[hex(v)].get('U',[]):
        for h in A.pat(p): used.add(h-A.tva+off)
    for i in sites[v]:
        c=pown(A,A.tva+i)
        if c is None or c==v or i in used or not OPS.search(t[i-2:i]): continue
        lo,hi=max(0,i-48),i+48; refs=[lo+o for o,_ in A.norm(A.tva+lo,A.tva+hi)[1]]+[i]; mk=bytearray(b'\1'*(hi-lo))
        for o in refs: mk[o-lo:o-lo+4]=b'\0'*4
        best=None   # shortest unique window that contains the reference
        for n in range(12,64,2):
            for s in range(max(lo,i-n+4),min(i-1,hi-n)+1):
                w=range(s,s+n)
                if sum(mk[q-lo] for q in w)<8: continue
                rx=b''.join(re.escape(t[q:q+1]) if mk[q-lo] else b'.' for q in w)
                m=re.finditer(b'(?=%s)'%rx,t[max(0,i-1500000):i+1500000],re.S); next(m,None)
                if next(m,None) is None and hits(rx)==1: best=(s,n); break
            if best: break
        if best:
            s,n=best; rules[hex(v)].append(['U',' '.join(f'{t[q]:02X}' if mk[q-lo] else '??' for q in range(s,s+n)),i-s])
        print(hex(v),'site',hex(A.tva+i),'in',hex(c),'pattern length',best and best[1])
names=collections.defaultdict(set); init={}
for m in re.finditer(rb'\x48\x8D\x15(....)\x48\x8D\x0D(....)\xE9',t,re.S):
    k=A.tva+m.start(); init[k+14+struct.unpack('<i',m[2])[0]]=k+7+struct.unpack('<i',m[1])[0]
for m in re.finditer(rb'\x49\xB8(.{8})',t,re.S):
    i=m.start(); j=t.rfind(b'\x48\x8D\x05',max(0,i-16),i)
    f=j>=0 and init.get(A.tva+j+7+struct.unpack_from('<i',t,j+3)[0])
    if f: names[m[1]].add(f)
for h,f in names.items():
    for v in W:
        if v in f and len(f)>1: rules[hex(v)].append(['D','%016x'%struct.unpack('<Q',h)[0]])
text={next(iter(o)):s for s,o in A.str.items() if len(o)==1 and None not in o and '__cdecl' in s}
va,vs,ra,rs=A.sec['.rdata']; q=array.array('Q'); q.frombytes(A.d[ra:ra+min(vs,rs)//8*8]); count=collections.Counter(q)
for i,x in enumerate(q):
    v=x-IMAGE_BASE
    if v in want and count[x]==1:
        for d in sorted(range(-40,41),key=abs):
            y=q[i+d]
            if d and y-IMAGE_BASE in text and count[y]==1 and all(A.off2sec(z-IMAGE_BASE)=='.text' for z in q[min(i,i+d):max(i,i+d)+1] if z>IMAGE_BASE):
                rules[hex(v)].append(['T','S',text[y-IMAGE_BASE],-d]); break
# two routes found by hand: a printed text with a line break, and a class table written by a constructor
def before(at,b):   # shortest unique bytes before the reference at `at`, inside the function starting at b
    e=dict(A.f)[b]; x=t[b-A.tva:e-A.tva]; mk=bytearray(b'\1'*len(x)); o=at-b
    for q,_ in A.norm(b,e)[1]: mk[q:q+4]=b'\0'*4
    for n in range(3,41):
        rx=b''.join(re.escape(x[q:q+1]) if mk[q] else b'.' for q in range(o-n,o))
        if len(re.findall(b'(?=%s)'%rx,x,re.S))==1: return ' '.join(f'{x[q]:02X}' if mk[q] else '??' for q in range(o-n,o))
def ref(b,target): return next(b+o for o,g in A.norm(b,dict(A.f)[b])[1] if g==target)
rules['0x36a8658'].append(['V','S','Mounted archives the dearchiver\\n',before(ref(0x1271220,0x36a8658),0x1271220)])
rules['0xc5a3b0'].append(['M','A','0xc5c060',before(ref(0xc5c060,0xc59310),0xc5c060),before(ref(0xc59310,0x2cc9c10),0xc59310),67])
save('second-rules.json',rules)
for a,l in rules.items(): print(a,[(r[0],r[-1]) for r in l])
