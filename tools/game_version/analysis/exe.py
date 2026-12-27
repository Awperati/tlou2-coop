"""Shared helpers for comparing game exes offline. Reads the exes; never runs or changes them.

TLOU2_EXE_FOLDER: folder with one subfolder per version (names in FOLDERS), holding tlou-ii.exe. If there are several
             copies, also in subfolders, run.sh tests all of them and the scripts read the first.
Results go to ../data.
"""
import bisect, collections, glob, json, os, re, shutil, struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]      # tools/game_version
MOD = ROOT.parents[1]                           # this repository
RULES = MOD / 'src/version'                     # rules.txt and table.txt, built into the mod
OUT = ROOT / 'data'
OUT.mkdir(exist_ok=True)
FOLDERS = {'1.0': '1.0.10402.1014', '10407': '1.0.10407.714', '1.4': '1.4.10515.636', '1.6': '1.6'}
IMAGE_BASE = 0x140000000
UPDATE_FN = 'bool __cdecl GameTaskGraphMgr::Update(void)'


def setting(name):
    p = os.environ.get(name)
    if not p or not Path(p).is_dir():
        raise SystemExit(f'Set {name}, see README.md')
    return Path(p)


REPO = str(MOD) + '/'


def copy_to(work):
    """The parts a test changes, as the same folders under `work`. Returns the copy of tools/game_version."""
    for part in ('src', 'tools/game_version', 'docs'):
        shutil.copytree(MOD / part, Path(work) / part, ignore=shutil.ignore_patterns('__pycache__', '*.pkl', 'logs'))
    (Path(work) / 'third_party').symlink_to(MOD / 'third_party')
    return Path(work) / 'tools/game_version'


def exe_path(k):
    d = setting('TLOU2_EXE_FOLDER') / FOLDERS.get(k, k)
    for p in sorted(d.rglob('tlou-ii.exe')):
        return str(p)
    raise SystemExit(f'tlou-ii.exe for {k} not found in {d}')


def save(name, data): (OUT / name).write_text(json.dumps(data, indent=1))
def read(name): return json.loads((OUT / name).read_text())


class Exe:
    def __init__(s,p):
        d=s.d=open(p,'rb').read(); pe=struct.unpack_from('<I',d,0x3c)[0]
        n,=struct.unpack_from('<H',d,pe+6); o=struct.unpack_from('<H',d,pe+20)[0]
        s.size,=struct.unpack_from('<I',d,pe+24+56); s.sec={}
        for i in range(n):
            q=pe+24+o+40*i; vs,va,rs,ra=struct.unpack_from('<IIII',d,q+8); s.sec[d[q:q+8].rstrip(b'\0').decode()]=(va,vs,ra,rs)
        i=d.find(b'\xbd\x04\xef\xfe'); a,b=struct.unpack_from('<II',d,i+8); s.ver=f'{a>>16}.{a&65535}.{b>>16}.{b&65535}'
        va,vs,ra,rs=s.sec['.text']; s.tva=va; s.t=d[ra:ra+min(vs,rs)]
        rva,rvs,rra,rrs=s.sec['.rdata']; s.rva=rva; s.r=d[rra:rra+min(rvs,rrs)]
        va,vs,ra,rs=s.sec['.pdata']; s.f=[]
        for i in range(vs//12):
            b,e,u=struct.unpack_from('<III',d,ra+12*i)
            if s.tva<=b<e<=s.tva+len(s.t):
                ui=u-rva
                if 0<=ui<len(s.r) and s.r[ui]>>3&4: continue
                s.f.append((b,e))
        s.f.sort(); s.st=[x[0] for x in s.f]
    def off2sec(s,r):
        for k,(va,vs,_,_) in s.sec.items():
            if va<=r<va+vs: return k
    def owner(s,r):
        i=bisect.bisect_right(s.st,r)-1
        return s.f[i] if i>=0 and r<s.f[i][1] else None
    P=re.compile(rb'(?:[\xe8\xe9]|[\x01\x03\x0b\x10\x11\x23\x28\x29\x2b\x2e\x2f\x33\x38\x39\x3a\x3b\x51\x54\x57-\x5f\x63\x6e\x6f\x7e\x7f\x80\x81\x83\x84-\x8b\x8d\xb6\xb7\xbe\xbf\xc6\xc7\xc1\xf6\xf7\xfe\xff\xd6\xe7\xef][\x05\x0d\x15\x1d\x25\x2d\x35\x3d])(?=(.{4}))',re.S)
    def norm(s,b,e):
        x=s.t[b-s.tva:e-s.tva]; out=[]; refs=[]; pos=last=0
        while 1:
            m=s.P.search(x,pos)
            if not m: break
            tg=b+m.end()+4+struct.unpack('<i',m[1])[0]
            if 0x1000<=tg<s.size and s.off2sec(tg):
                out.append(x[last:m.end()]); out.append(b'\0\0\0\0'); refs.append((m.end(),tg)); pos=last=m.end()+4
            else: pos=m.start()+1
        out.append(x[last:]); return b''.join(out),refs
    def index(s):
        s.ix=collections.defaultdict(list); s.refs={}; s.n={}
        for b,e in s.f:
            k,rf=s.norm(b,e); h=hash(k); s.ix[h].append(b); s.refs[b]=rf; s.n[b]=h
    def pat(s,p):
        rx=b''.join(b'.' if t in('?','??') else re.escape(bytes([int(t,16)])) for t in p.split())
        rx=re.compile(rx,re.S); out=[]; m=rx.search(s.t)   # restart one byte on, so overlapping hits count too
        while m: out.append(s.tva+m.start()); m=rx.search(s.t,m.start()+1)
        return out
    def natives(s):
        init={}
        for m in re.finditer(rb'\x48\x8D\x15(....)\x48\x8D\x0D(....)\xE9',s.t,re.S):
            k=s.tva+m.start(); init[k+14+struct.unpack('<i',m[2])[0]]=k+7+struct.unpack('<i',m[1])[0]
        r={}
        for m in re.finditer(rb'\x49\xB8(.{8})',s.t,re.S):
            i=m.start(); j=s.t.rfind(b'\x48\x8D\x05',max(0,i-16),i)
            if j>=0:
                f=init.get(s.tva+j+7+struct.unpack_from('<i',s.t,j+3)[0])
                if f: r.setdefault(m[1],f)
        return r
    def bystr(s,txt):
        i=s.r.find(b'\0'+txt.encode()+b'\0')
        if i<0: return None
        tg=s.rva+i+1; res=[]
        for m in re.finditer(rb'[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d](....)',s.t,re.S):
            if s.tva+m.end()+struct.unpack('<i',m[1])[0]==tg:
                o=s.owner(s.tva+m.start()); res.append(o and o[0])
        return res

def leaf_end(x,b):
    """end of a function without a table entry: up to the padding, same as Resolver::FunctionSize"""
    if not hasattr(x,'cs'): prim(x)
    if pown(x,b) is not None or not x.tva<=b<x.tva+len(x.t): return None
    i=bisect.bisect_left(x.cs,b); lim=x.cs[i] if i<len(x.cs) else x.tva+len(x.t); e=(b+16)&~15
    while e<=lim:
        if x.t[e-1-x.tva]==0xCC: return e
        e+=16
    return lim
def leaves(x):
    """small functions without a table entry that are called directly"""
    r={}
    for m in re.finditer(rb'[\xe8\xe9](?=(.{4}))',x.t,re.S):
        b=x.tva+m.end()+4+struct.unpack('<i',m[1])[0]
        if b%16==0 and b not in r and x.tva<=b<x.tva+len(x.t) and pown(x,x.tva+m.start()) is not None and x.t[b-1-x.tva]==0xCC and (e:=leaf_end(x,b)) and e-b<=1024: r[b]=e
    return sorted(r.items())
def addrs(A):
    out={}
    for f in sorted(glob.glob(REPO+'src/**/*.*',recursive=True)):
        if f.startswith(REPO+'src/version/'): continue   # the lookup itself, it also names helpers
        s=re.sub(r'//[^\n]*','',open(f,errors='replace').read()); br={int(x,16) for x in re.findall(r'BuildRva\(\s*(0x[0-9A-Fa-f]+)',s)}
        for h in re.findall(r'0x[0-9A-Fa-f]{5,8}\b',s):
            v=int(h,16); q=A.off2sec(v)
            if v in br or (len(h)>7 and v!=0x481568 and (q=='.data' or q=='.text' and A.owner(v) and A.owner(v)[0]==v)): out.setdefault(v,(q,f[len(REPO):]))
    return out
def prim(x):
    """all .pdata chunks -> primary function start"""
    va,vs,ra,_=x.sec['.pdata']; c=[]
    for i in range(vs//12):
        b,e,u=struct.unpack_from('<III',x.d,ra+12*i)
        if not b: continue
        p=b
        for _ in range(8):
            o=u-x.rva
            if not(0<=o<len(x.r)) or not x.r[o]>>3&4: break
            p,_e,u=struct.unpack_from('<III',x.r,o+4+((x.r[o+2]+1)&~1)*2)
        c.append((b,e,p))
    c.sort(); x.c=c; x.cs=[q[0] for q in c]
def pown(x,r):
    i=bisect.bisect_right(x.cs,r)-1
    return x.c[i][2] if i>=0 and r<x.c[i][1] else None
def strings(x):
    """string -> set of functions referencing it"""
    r=collections.defaultdict(set)
    for m in re.finditer(rb'[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d](?=(.{4}))',x.t,re.S):
        o=x.tva+m.end()+4+struct.unpack('<i',m[1])[0]-x.rva
        if 0<o<len(x.r) and x.r[o-1]==0:
            e=x.r.find(b'\0',o,o+400)
            if e-o>=6:
                s=x.r[o:e]
                if all(32<=c<127 for c in s): r[s.decode()].add(pown(x,x.tva+m.start()))
    return r
def fnv(b):
    h=0xcbf29ce484222325
    for c in b: h=((h^c)*0x100000001b3)&(2**64-1)
    return h
def load(k):
    x = Exe(exe_path(k)); prim(x); x.nat = x.natives(); x.str = strings(x); return x
