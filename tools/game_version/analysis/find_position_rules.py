"""Rules that read object positions from code, using only code that provably handles the right kind of object.

First run object_flow.py 1.0 FILE, then this script with FILE. Everything comes from game version 1.0; the other versions
only test the rules. Writes data/position-rules.json.
"""
import capstone, pickle, sys
from exe import *
PARENT={'Player table':'ProcessVt','Player':'Character','PlayerBase':'Character','Npc':'Character','Character':'NdGameObject','NdGameObject':'Process','CinematicProcess':'NdGameObject'}
KEEP={'Player','Npc','Character','NdGameObject','Process','CinematicProcess','CinematicManager','Level','LevelMgr','FgAnimData','ExecCtx','AnimControl','DrawControl','VoxController','SsContext','Skeleton','Hierarchy','GameTaskGraphMgr','EntitySpawner','SpawnerTable','Joypad','JoypadCtl','JoypadSub','AttackInfo','process handle','CamFinal','PlayerMeleeController','PackageInfo'}
# positions the mod uses: object type -> positions
WANT={'PlayerMeleeController':[280,336],'CommandBinding':[48],'LaunchCtl':[8],'PackageInfo':[34],
 'Process':[72,128,148,168,272,288,304,320,432,440,448],'Character':[2128,2492],'Player':[152,384,11264,12128,12152,12224,12264,12552,19632,20672,21040,21048,21752,21796,21800],'Npc':[7096,7776,7784],'CinematicProcess':[1384,1432],
 'Level':[72,80,256],'LevelMgr':[424,432],'FgAnimData':[40,160,232,464],'ExecCtx':[16,24,80,112,120,200],'Skeleton':[68,80,104],'Hierarchy':[16,22,40,44,60],'DrawControl':[8,20],'MeshEntry':[24,900,902],'AnimControl':[32,40],
 'SsContext':[896],'VoxController':[80,88],'CinematicManager':[168,176],'JoypadCtl':[304],'JoypadSub':[428],'NavState':[248],'NavIgnore':[224],'GameTaskGraphMgr':[224],
 'HandleNode':[8],'Player::Active':[8],'AttackInfo':[8,16,24],'ListenerMgr':[0x481568],'EntitySpawner':[48,88,96,104,112,120,128,136],'SpawnerTable':[8,16],'Joypad':[332],
 'CamPick':[224],'ListNode':[16],'EdgeList':[8],'PickupState':[8],'Facts':[16,32],'FactEntry':[8],'CamInfo':[16],'LayerEntry':[8,20],'AnimLayer':[8,1592,1600],'AnimTrack':[18],'AnimState':[104],'StateMachine':[16],'StateInfo':[24],'Clock':[248],'GameState':[99],'CameraManager':[304,320,352],'ItemReloadVt':[72],'KickCloneJumpProbes:vt':[656],'ProcessVt':[40],'process handle':[8],'Player table':[2928,5232],'FaceCtl':[280],'ThrowCtl':[280],'EdgeMgr':[240],'GroupMgr':[136],'Rope':[16,176,224,240],'RopeData':[160],'CamFinal':[16,48]}
# known from the mod: what its functions take and return, and which object a field holds
RET={0x14405d0:'AnimLayer',0x1610f20:'AnimState',0xda8a80:'Player',0x1afcad0:'AnimControl',0x1afd810:'DrawControl',0x1696820:'ExecCtx',0x1d91f80:'SsContext',0x52e940:'Npc'}
GLOB={0x3603768:'GameState'}; COMP={1:'Clock'}   # pointer in a global, game component number
ARG={(0x1a4e210,1):'ListNode',(0x88fbf0,0):'PickupState',(0x3172a0,2):'Facts',(0x313fb0,1):'Facts',(0x1473ba0,1):'CamInfo',(0x1473ba0,0):'CamFinal',(0x14405d0,0):'AnimControl',(0x15fdc10,0):'AnimLayer',(0x1610f20,0):'AnimTrack',(0x1bbe450,0):'EntitySpawner',(0x158f710,0):None,(0x1698f20,0):'Player',(0x133d6b0,0):'Player',(0x133dd70,0):'Player',(0x1afcad0,0):'NdGameObject',(0x1afd810,0):'NdGameObject',(0x1696820,0):'FgAnimData',(0x1696c30,2):'ExecCtx',(0x1376d40,0):'Rope',
 (0x1a4d870,0):'ListenerMgr',(0xc5a3b0,0):'CamPick',(0xc31230,0):'FaceCtl',(0xb8d9a0,0):'ThrowCtl',(0xa83f30,0):'EdgeMgr',(0x15b6d70,0):'GroupMgr',(0xad61e0,0):'Player::Active',(0x1698f20,2):'ExecCtx',(0xcb6460,0):'JoypadCtl',(0x1585d70,0):'Joypad',
 (0xec4780,0):'PlayerMeleeController',(0xebe240,0):'PlayerMeleeController',(0x1589350,3):'CommandBinding',(0xd1e150,1):'LaunchCtl',(0x1aedf40,1):'PackageInfo',(0x1aaee20,0):'PackageInfo'}
TABLES={0x2cda1b0:('JoypadCtl',0xcb6460)}   # class table -> class, constructor: every method in it gets this object
LOCAL={(0xcb6460,('ret',0x1229e10)):'JoypadSub'}   # the constructor allocates it and stores it at +304
COMPONENT=0x126cc80; SLOTS=(0x520,0x2570)   # controller slots: component 1 + 0x520 + index * 0x2570
FIELD={('EdgeMgr',240):'EdgeList',('Facts',0):'FactEntry',('AnimControl',40):'LayerEntry',('LayerEntry',8):'AnimLayer',('AnimLayer',1592):'AnimTrack*',('AnimTrack*',0):'AnimTrack',('AnimTrack',0):'AnimState*',('AnimState*',0):'AnimState',('Player',152):'StateMachine*',('StateMachine*',0):'StateMachine',('StateMachine',16):'StateInfo',('Player',12152):'ItemReload',('ItemReload',0):'ItemReloadVt',('Process',0):'ProcessVt',('process handle',0):'HandleNode',('Player',0):'Player table',('Process',0x1c0):'FgAnimData',('Process',0x1b0):'DrawControl',('Process',0x1b8):'AnimControl',('Process',0xa8):'Level',('FgAnimData',0x28):'Skeleton',('ExecCtx',0x10):'Skeleton',('ExecCtx',0x18):'FgAnimData',('Skeleton',0x50):'Hierarchy',
 ('DrawControl',8):'MeshEntry',('Player',12264):'JoypadCtl',('Player',12552):'PlayerMeleeController',('PlayerMeleeController',280):'Player',('JoypadCtl',304):'JoypadSub',('Level',256):'SpawnerTable',('SpawnerTable',8):'EntitySpawner*',('EntitySpawner*',0):'EntitySpawner',('EntitySpawner',96):'HandleNode',('Process',128):'HandleNode',('HandleNode',8):'Process',('Npc',7096):'NavState',('Player',20672):'NavIgnore',('Character',2128):'VoxController'}
ALIAS={'ArtItemSkeleton':'Skeleton'}   # the game's own class name -> name used here
SHARED=48    # functions this small may be one copy used for unrelated classes
def up(t):
    r=[t]
    while t in PARENT: t=PARENT[t]; r.append(t)
    return r
def join(v): return next((x for x in up(next(iter(v))) if all(x in up(t) for t in v)),None)
def narrow(v): y=max(v,key=lambda x:len(up(x))); return y if all(x in up(y) for x in v) else None
def signature(s):
    """argument number -> class, and the returned class, from a full function signature"""
    m=re.match(r'(.*?)__cdecl ((?:[\w~<>]+::)*)([~\w]+)\((.*)\)(?: const)?$',s)
    if not m: return {},None
    kind=r'(?:const )?(?:class|struct) ([\w:]+)'; back=re.fullmatch(kind+r' [*&]',m[1].strip()); out={}
    if re.match(kind+r'\s*$',m[1].strip()): return out,None     # returned by value: the argument registers may be shifted
    parts=[]; d=0; cur=''
    for c in m[4]:
        d+=c in '<(['; d-=c in '>)]'
        if c==',' and not d: parts.append(cur); cur=''
        else: cur+=c
    parts.append(cur); first=1 if m[2] else 0                    # members: argument 0 is the object (unless static, see below)
    for i,p in enumerate(parts):
        if (q:=re.fullmatch(kind+r' [*&]',p.strip())) and i+first<4: out[i+first]=ALIAS.get(q[1],q[1])
        elif re.fullmatch(r'const class (?:Typed)?ProcessHandle(?:<.*>)? &',p.strip()) and i+first<4: out[i+first]='process handle'
    return out,back and ALIAS.get(back[1],back[1])
def methods(A,t):
    r=[]
    while A.off2sec(p:=struct.unpack_from('<Q',A.r,t-A.rva+8*len(r))[0]-IMAGE_BASE)=='.text': r.append(p)
    return r
def types(A,F):
    size=dict((b,e-b) for b,e in A.f+leaves(A)); arg=dict(ARG); ret=dict(RET); fld=dict(FIELD); fixed=set(ARG)
    slotted={f for f,e in A.f+leaves(A) if struct.pack('<I',SLOTS[1]) in A.t[f-A.tva:e-A.tva]}
    for t,(c,_k) in TABLES.items():
        for m in methods(A,t): arg[m,0]=c; fixed.add((m,0))
    for s,o in A.str.items():
        if len(o)==1 and None not in o and (m:=re.search(r'__cdecl ((?:\w+::)+)(~?\w+)\(',s)):
            f=next(iter(o)); c=m[1][:-2]
            if c not in('Process','ProcessMgr') and (f,0) not in fixed: arg[f,0]=c; fixed.add((f,0))
            r=signature(s)[1]
            if r: ret.setdefault(f,r)
    # parameters named in signatures; whether a member is static is not visible, so members only count for calls below
    for s,o in A.str.items():
        if len(o)==1 and None not in o and '__cdecl' in s:
            f=next(iter(o)); a,_r=signature(s); member=re.search(r'__cdecl (?:[\w~<>]+::)+[~\w]+\(',s)
            if _r: ret.setdefault(f,_r)
            for i,c in a.items():
                if (f,i) not in fixed and (not member or c in KEEP): arg[f,i]=c; fixed.add((f,i))
    for f,(u,_c,_r) in F.items():   # a handle {node, id}: the function compares the id with the one in the process
        S={(s,o) for s,o,*_ in u}
        for i in range(4):
            if (('at',('at',('arg',i),0),8),148) in S and (('arg',i),8) in S and (f,i) not in fixed: arg[f,i]='process handle'; fixed.add((f,i))
    def T(f,s):
        if not s: return None
        if s[0]=='arg': return arg.get((f,s[1]))
        if (f,s) in local: return local[f,s]
        if s[0]=='ret': return ret.get(s[1])
        if s[0]=='glob': return GLOB.get(s[1])
        if s[0]=='comp': return COMP.get(s[1])
        if s[0]=='sub': return 'Joypad' if s[2]==SLOTS[0] and f in slotted else None
        if s[0]=='at' and (t:=T(f,s[1])): return next((fld[x,s[2]] for x in up(t) if (x,s[2]) in fld),None)
    local=dict(LOCAL)
    for _ in range(25):
        va,vf,da,vr,dr=(collections.defaultdict(collections.Counter) for _ in range(5))
        for f,(_u,c,r) in F.items():
            for t,a,_ in c:
                if size.get(t,0)<=SHARED and (t,0) not in fixed: continue
                for i,s in enumerate(a):
                    if not s: continue
                    if y:=T(f,s): va[t,i][y]+=1
                    y=arg.get((t,i))
                    if y in KEEP:
                        if s[0]=='at' and (z:=T(f,s[1])): vf[z,s[2]][y]+=1
                        elif s[0]=='arg': da[f,s[1]][y]+=1
                        elif s[0]=='ret': dr[s[1]][y]+=1
            ts=[T(f,s) for s in r if s]
            if ts and all(ts) and (y:=join(ts)): vr[f][y]+=1
        new=0
        for k,v in vf.items():
            if sum(v.values())>=3 and (y:=narrow(v)) and not any((x,k[1]) in fld for x in up(k[0])): fld[k]=y; new+=1
        for k,v in dr.items():   # a result passed on as this type by several callers
            if k not in ret and size.get(k,0)>SHARED and sum(v.values())>=3 and (y:=narrow(v)): ret[k]=y; new+=1
        for k,v in da.items():
            if k not in arg and sum(v.values())>=2 and (y:=narrow(v)): arg[k]=y; new+=1
        for k,v in va.items():
            if k not in fixed and k[0] in F and k not in da and (y:=join(v))!=arg.get(k): arg[k]=y; new+=1
        for f,v in vr.items():
            if f not in RET and (y:=join(v)) and y!=ret.get(f): ret[f]=y; new+=1
        if not new: break
    return T,arg
md=capstone.Cs(3,8); md.detail=True
def before(A,f,e,o):
    b=A.t[f-A.tva:e-A.tva]; mk=bytearray(b'\1'*len(b))
    for q,_ in A.norm(f,e)[1]: mk[q:q+4]=b'\0'*4
    for n in range(3,41):
        if o>=n and len(re.findall(b'(?=%s)'%rx(b[o-n:o],mk[o-n:o]),b,re.S))==1: return ' '.join(f'{c:02X}' if m else '??' for c,m in zip(b[o-n:o],mk[o-n:o]))
def main():
    A,B={},{}; X={k:load(k) for k in('1.0','10407','1.4','1.6')}; [prim(x) for x in X.values()]; A=X['1.0']; F=pickle.load(open(sys.argv[1],'rb')); T,arg=types(A,F); ea=dict(A.f+leaves(A))
    anch={}
    hx=lambda h:'%016x'%struct.unpack('<Q',h)[0]
    for f in json.loads((OUT/'rules.json').read_text()):
        if int(f,16) in ea: anch[int(f,16)]=('A',f)
    for s,o in sorted(A.str.items(),key=lambda z:not('::' in z[0] or '__cdecl' in z[0])):
        if len(o)==1 and None not in o and len(s)<300 and '\t' not in s and anch.get(next(iter(o)),'A')[0]=='A': anch[next(iter(o))]=('S',s)
    for h,f in A.nat.items(): anch[f]=('N',hx(h))
    ref={k:{int(a,16):v for a,v in read(f'reference-{k}.json').items()} for k in('10407','1.4','1.6')}; ends={k:dict(x.f) for k,x in X.items()}
    def end(k,f): return f and (ends[k].get(f) or leaf_end(X[k],f))
    nat={k:{hx(h):f for h,f in x.nat.items()} for k,x in X.items()}
    def find(k,a):
        if a[0]=='N': return nat[k].get(a[1])
        if a[0]=='A': return ref[k].get(int(a[1],16))
        o=X[k].str.get(a[1],()); return next(iter(o)) if len(o)==1 else None
    def rule(f,ad,sz,off):
        i=next(md.disasm(A.t[ad-A.tva:ad-A.tva+sz],ad),None)
        if i and i.imm_offset and i.mnemonic in('add','sub') and i.operands[-1].imm==off: return rule_at(f,ad,sz,i.imm_offset,i.imm_size)
        if not i or not i.disp_offset or i.disp!=off: return
        w=i.encoding.disp_size if hasattr(i,'encoding') else 4 if off>=128 else 1; w=1 if off<128 and A.t[ad-A.tva+i.disp_offset]==off and sz-i.disp_offset<8 and not A.t[ad-A.tva+i.disp_offset:ad-A.tva+i.disp_offset+4]==struct.pack('<I',off) else 4
        return rule_at(f,ad,sz,i.disp_offset,w)
    def rule_at(f,ad,sz,do,w):
        b=A.t[f-A.tva:ea[f]-A.tva]; mk=bytearray(b'\1'*len(b)); p=ad-f+do; q=ad-f
        for o,_ in A.norm(f,ea[f])[1]: mk[o:o+4]=b'\0'*4
        for pre,post in((0,sz),(4,sz),(8,sz+4),(14,sz+8),(22,sz+12),(32,sz+20)):
            s=max(0,q-pre); e=min(len(b),q+post); z=bytearray(mk[s:e]); z[p-s:p-s+w]=b'\0'*w; t=b[s:e]
            if len(re.findall(b'(?=%s)'%rx(t,z),b,re.S))==1: return ' '.join(f'{c:02X}' if m else '??' for c,m in zip(t,z)),p-s,w
    parts={k:{b:(e,p) for b,e,p in x.c} for k,x in X.items()}
    def whole(k,f):   # with the parts of the function that follow directly
        e=end(k,f)
        while e in parts[k] and parts[k][e][1]==f: e=parts[k][e][0]
        return e
    def run(k,a,r):
        f=find(k,a); x=X[k]
        if not end(k,f): return None
        b=x.t[f-x.tva:end(k,f)-x.tva]; m=re.findall(b'(?=(%s))'%rgx(r[0]),b,re.S)
        if not m: m=re.findall(b'(?=(%s))'%rgx(r[0]),x.t[f-x.tva:whole(k,f)-x.tva],re.S)
        return int.from_bytes(m[0][r[1]:r[1]+r[2]],'little') if len(m)==1 else None
    # methods of known class tables, found through the constructor
    tables={}
    for t,(c,k) in TABLES.items():
        o=next(q for q,g in A.norm(k,ea[k])[1] if g==t); p=before(A,k,ea[k],o)
        for i,m in enumerate(methods(A,t)):
            if m in ea and m not in anch and methods(A,t).count(m)==1:
                anch[m]=('A',hex(m)); tables[m]=[['M',*anch[k],'-',p,str(i)]]
                for v in ref:
                    kk=find(v,anch[k]); at=[z for z in re.finditer(b'(?=(%s))'%rgx(p),X[v].t[kk-X[v].tva:end(v,kk)-X[v].tva],re.S)]
                    if len(at)==1:
                        q=kk+at[0].start()+len(p.split()); tab=q+4+struct.unpack_from('<i',X[v].t,q-X[v].tva)[0]; ref[v][m]=methods(X[v],tab)[i]
    by=collections.defaultdict(list)
    for f,(u,_c,_r) in F.items():
        if f in anch and ea[f]-f<30000:
            done=set()
            for s,off,ad,sz,_l in u:
                if (y:=T(f,s)) and (y,off) not in done: done.add((y,off)); by[y,off].append((f,ad,sz))
    # how reliable are the types? fields of any class with 3 or more sources, read again in 1.6
    st=collections.Counter(); ex=[]
    for (t,off),l in by.items():
        if len(l)<3 or off<0x80: continue
        g=collections.Counter(v for f,ad,sz in l[:8] if (r:=rule(f,ad,sz,off)) and (v:=run('1.6',anch[f],r)) is not None)
        if sum(g.values())<3: st['fewer than 3 answers']+=1; continue
        k='conflict' if len(g)>1 else 'same' if off in g else 'moved'; st[k]+=1
        if k!='same': ex.append((t,off,dict(g)))
    print('fields of all classes, read in 1.6:',dict(st)); print('  ',ex[:25])
    # more sources for thin positions: functions called by named ones ("helpers"), found by following those calls
    callers=collections.defaultdict(list)
    for f,(_u,c,_r) in F.items():
        if f in ea and ea[f]-f<30000:
            for g,_a,ad in c: callers[g].append((f,ad))
    def follow(f,ad):
        b=A.t[f-A.tva:ea[f]-A.tva]; mk=bytearray(b'\1'*len(b)); o=ad-f+1
        for q,_ in A.norm(f,ea[f])[1]: mk[q:q+4]=b'\0'*4
        for n in range(3,41):
            if o>=n and len(re.findall(b'(?=%s)'%rx(b[o-n:o],mk[o-n:o]),b,re.S))==1: return ' '.join(f'{c:02X}' if m else '??' for c,m in zip(b[o-n:o],mk[o-n:o]))
    helpers=dict(tables)
    def by_bytes(f):   # last resort for a place seen by hand or by the debugger: the start of the function, if it is unique in every version
        n=min(64,ea[f]-f); mk=bytearray(b'\1'*n); b=A.t[f-A.tva:f-A.tva+n]
        for q,_ in A.norm(f,ea[f])[1]:
            if q<n: mk[q:q+4]=b'\0'*min(4,n-q)
        p=' '.join(f'{c:02X}' if m else '??' for c,m in zip(b,mk)); at={k:[m.start()+x.tva for m in re.finditer(b'(?=%s)'%rgx(p),x.t,re.S)] for k,x in X.items()}
        if any(len(v)!=1 for v in at.values()): return False
        helpers[f]=tables[f]=[['P',p]]; anch[f]=('A',hex(f))
        for k in ref: ref[k][f]=at[k][0]
        print('found by its bytes only',hex(f)); return True
    def reach(f,hops):   # rules that lead to f from functions with a name or text, over at most `hops` calls
        if f in helpers: return bool(helpers[f])
        V=[]
        for g,ad in sorted(callers.get(f,()),key=lambda z:(anch.get(z[0],'A')[0]=='A',z)):
            if len(V)>=4 or f==g: break
            direct=g in anch and anch[g][0]!='A'
            if not direct and (V or hops<2 or not reach(g,hops-1)): continue   # detours only without a direct way
            if p:=follow(g,ad): V.append(['V',*(anch[g] if direct else ('A',hex(g))),p])
        if V or hops==3: helpers[f]=V
        return bool(V)
    def jump(k,a,p):
        f=find(k,a); x=X[k]
        if f not in ends[k]: return None
        b=x.t[f-x.tva:ends[k][f]-x.tva]; m=[z.end() for z in re.finditer(b'(?=(%s))'%rgx(p),b,re.S) for z in [re.compile(rgx(p),re.S).match(b,z.start())]]
        return f+m[0]+4+struct.unpack_from('<i',b,m[0])[0] if len(m)==1 else None
    places=[l.split('\t') for l in (OUT/'found-places.tsv').read_text().split('\n') if l and l[0]!='#']; size=lambda ad: next(md.disasm(A.t[ad-A.tva:ad-A.tva+15],ad)).size
    extra=collections.defaultdict(list)
    for p,f,ad,_how in places:
        (t,off),f=p.rsplit('+',1),int(f,16); off=int(off)
        if m:=re.fullmatch(r'([0-9A-F? ]+) \[([14])\]',ad): extra[p].append((f,(m[1]+' ??'*int(m[2]),len(m[1].split()),int(m[2])))); continue
        ad=int(ad,16)
        if f not in ea and (e:=leaf_end(A,f)): ea[f]=e   # small function that only class tables point to
        if off not in WANT.get(t,()): raise SystemExit(f'{p}: add it to WANT')
        if not f<=ad<ea.get(f,0): raise SystemExit(f'{p}: {ad:#x} is not in function {f:#x}')
        if f in anch or reach(f,3) or by_bytes(f): by[t,off].insert(0,(f,ad,size(ad)))
        else: print(p,'no way to find function',hex(f))
    for t,l in WANT.items():
        for off in l:
            ty={k for k in {k[0] for k in by}|{t} if t in up(k)}
            if sum(len(by.get((y,off),())) for y in ty)>=4: continue
            for f,(u,_c,_r) in F.items():
                if f in anch or f not in callers or ea[f]-f>=30000: continue
                hit=next(((ad,sz) for s2,o2,ad,sz,_l in u if o2==off and T(f,s2) in ty),None)
                if not hit: continue
                if reach(f,3):
                    by[t,off].append((f,*hit))
    depth=lambda f: 0 if f in tables else 1+max(depth(int(x[2],16)) if x[1]=='A' and int(x[2],16) in helpers else 0 for x in helpers[f])
    for f,V in sorted(((f,V) for f,V in helpers.items() if V and f not in tables),key=lambda z:depth(z[0])):
        anch[f]=('A',hex(f))
        for k in ref:
            g=collections.Counter(v for x in V if (v:=jump(k,(x[1],x[2]),x[3])))
            if len(g)==1: ref[k][f]=next(iter(g))
            elif g: print('helper conflict',hex(f),k,g)
    out={}; used=set()
    for t,l in WANT.items():
        for off in l:
            src=sorted({(ea[f]-f,f,ad,sz) for y in {k[0] for k in by} if t in up(y) for f,ad,sz in by.get((y,off),())},key=lambda z:(anch[z[1]][0]=='A',z[0])); R=[]
            for _,f,ad,sz in src:
                if len(R)<8 and (r:=rule(f,ad,sz,off)): R.append((anch[f],r))
            R+=[(anch[f],r) for f,r in extra[f'{t}+{off}']]
            used|={int(a[1],16) for a,_ in R if a[0]=='A' and int(a[1],16) in helpers}
            out[f'{t}+{off}']=[['F',*a,r[0],str(r[1]),str(r[2])] for a,r in R]
            got={k:collections.Counter(run(k,a,r) for a,r in R) for k in ref}
            if len(R)<3 or any(set(g)-{off} for g in got.values()): print(f'{t}+{off}: sources {len(R)} of {len(src)}',{k:dict(g) for k,g in got.items() if set(g)-{off}} or '')
    # start and size of the controller slots: numbers in the calculation, not field uses
    for name,val,ops in(('Joypad slots+1312',SLOTS[0],'lea add'),('Joypad slot size+9584',SLOTS[1],'imul')):
        R=[]
        for f in sorted((f for f in anch if anch[f][0]!='A' and f in F and f in ea and any(c[0]==COMPONENT for c in F[f][1])),key=lambda f:ea[f]-f):
            b=A.t[f-A.tva:ea[f]-A.tva]
            if not all(struct.pack('<I',v) in b for v in SLOTS) or len(R)>=8 or len(b)>30000: continue
            for i in md.disasm(b,f):
                if i.mnemonic in ops.split() and struct.pack('<I',val) in i.bytes and (q:=rule_at(f,i.address,i.size,i.bytes.index(struct.pack('<I',val)),4)): R.append((anch[f],q)); break
        out[name]=[['F',*a,q[0],str(q[1]),str(q[2])] for a,q in R]
        print(name,'sources',len(R),{k:dict(collections.Counter(run(k,a,q) for a,q in R)) for k in ref})
    while more:={int(x[2],16) for f in used for x in helpers[f] if x[0]!='P' and x[1]=='A' and int(x[2],16) in helpers}-used: used|=more
    save('position-rules.json',{'helpers':{hex(f):helpers[f] for f in sorted(used)},'positions':out}); print('helper functions',len(used),'with one rule only',sum(len(helpers[f])<2 for f in used)); n=[len(v) for v in out.values()]; print('positions',len(n),'with 3+',sum(x>=3 for x in n),'1-2',sum(0<x<3 for x in n),'none',sum(x==0 for x in n))
rx=lambda b,mk: b''.join(re.escape(bytes([c])) if m else b'.' for c,m in zip(b,mk))
rgx=lambda p: b''.join(b'.' if t=='??' else re.escape(bytes([int(t,16)])) for t in p.split())
if __name__=='__main__': main()
