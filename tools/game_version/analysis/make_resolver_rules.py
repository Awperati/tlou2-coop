"""Make rules.txt from game version 1.0 only. Every rule is checked on 1.0 before it is written.

Tab-separated: A id label / N hash name / S text / V kind anchor pattern (rip disp32 follows)
/ C kind anchor pattern1 pattern2 / P pattern / K fields (only function with all these numbers) / U pattern disp_offset / I hash slot (vtable of a script object)
/ D hash pattern (the one of several functions with this script name) / T kind anchor distance (entry in the only table that lists the anchor)
/ M kind anchor pattern1 pattern2 slot (entry of a class table: named function -> constructor -> table)
/ O type+position, then F kind anchor pattern offset width (position read from code); G is the same, for a function the mod hooks itself or that creates the object: one is enough
/ H position position: the sum of two positions (an object inside an object)
/ R feature, then the ids it needs. Anchor kinds: N script name hash, S text, A another address of this list.
"""
import capstone
from exe import *
A=load('1.0'); ea=dict(A.f); rules=json.loads((OUT/'rules.json').read_text()); md=capstone.Cs(3,8); md.skipdata=True
names={}
for m in re.finditer(rb'[a-z][a-z0-9\-?!*>/]{2,80}',A.d+b''.join(open(f,'rb').read() for f in glob.glob(REPO+'docs/**/*.md',recursive=True)+[REPO+'src/mod/game_bridge.cpp'])):
    w=m.group().rstrip(b'-'); names[struct.pack('<Q',fnv(w))]=w.decode()
hx=lambda h:'%016x'%struct.unpack('<Q',h)[0]
def pat(b,mk): return ' '.join(f'{c:02X}' if m else '??' for c,m in zip(b,mk))
def unregex(r):
    out=[];i=0
    while i<len(r):
        if r[i]==0x5c: i+=1; out.append('%02X'%r[i])
        else: out.append('??' if r[i]==0x2e else '%02X'%r[i])
        i+=1
    return ' '.join(out)
anch={}
for s,o in sorted(A.str.items(),key=lambda z:not('::' in z[0] or '__cdecl' in z[0])):   # function names before other texts
    if len(o)==1 and None not in o and len(s)<300 and '\t' not in s: anch.setdefault(next(iter(o)),('S',s,s))
for h,f in A.nat.items(): anch[f]=('N',hx(h),names.get(h,''))
def body(f):
    b=A.t[f-A.tva:ea[f]-A.tva]; rf=A.norm(f,ea[f])[1]; mk=bytearray(b'\1'*len(b))
    for o,_ in rf: mk[o:o+4]=b'\0'*4
    return b,mk,rf
def rx(b,mk): return b''.join(re.escape(bytes([c])) if m else b'.' for c,m in zip(b,mk))
def before(f,t):
    """shortest unique bytes in f right before a reference to t"""
    b,mk,rf=body(f)
    for o,u in rf:
        if u==t:
            for k in range(3,41):
                if o>=k and len(re.findall(b'(?=%s)'%rx(b[o-k:o],mk[o-k:o]),b,re.S))==1: return pat(b[o-k:o],mk[o-k:o])
SECOND=read('second-rules.json'); POS=read('position-rules.json')
# second evidence for a pattern-only function: raw pad fields together with joypad slot fields; only the controller copy uses both
FIELDS={0x158F710:(0x4F0,0x4F4,0x528,0x23F8,0x2400,0x2408)}
L=[]
back=collections.defaultdict(set)
for b,e in A.f:
    if e-b<30000:
        for _,t in A.norm(b,e)[1]: back[t].add(b)
for a,o in rules.items():
    v=int(a,16); L.append(['A',a,o['file']])
    for h,n in o['N'][:1]: L.append(['N',hx(bytes.fromhex(h)),n or names.get(bytes.fromhex(h),'')])
    for s in o['S'][:1]: L.append(['S',s])
    for (k,key,_),r,_ in o['X'][:6]: L.append(['V',k,hx(bytes.fromhex(key)) if k=='N' else key,unregex(bytes.fromhex(r))])
    for _,p in o['P'][:1]: L.append(['P',p])
    for p,off in o.get('U',[])[:2]: L.append(['U',p,str(off)])
    for r in SECOND.get(a,[]):
        if r[0]=='D': r=[*r,o['P'][0][1]]
        L.append([str(x) for x in r])
    if v in FIELDS: L.append(['K',*map(hex,FIELDS[v])])
    if not o['N'] and not o['S'] and not o['X']:
        n=0
        for f1 in sorted(back[v],key=lambda f:ea[f]-f):
            p1=before(f1,v)
            if not p1: continue
            for f0 in sorted((f for f in back[f1] if f in anch and f in ea),key=lambda f:ea[f]-f):
                p0=before(f0,f1)
                if p0 and n<5: n+=1; L.append(['C',*anch[f0][:2],p0,p1])
            if f1 in anch and n<5: n+=1; L.append(['V',*anch[f1][:2],p1])
        va,vs,_,_=A.sec['.rdata']; ctor=0x160F900   # script object: {vtable, function}
        m=re.match(rb'\x48\x8d\x05(....)',A.t[ctor-A.tva:],re.S); vt=ctor+7+struct.unpack('<i',m[1])[0]
        for i in range(8):
            if struct.unpack_from('<Q',A.r,vt+8*i-A.rva)[0]==IMAGE_BASE+v: L.append(['I',hx(struct.pack('<Q',fnv(b'npc-alive?'))),str(i)])
L+=[['A','0x1b6fb00','found by text in the mod, never a fixed address'],['S',UPDATE_FN]]
L+=[['A','0xc5c060','helper']]+[['V',*anch[f][:2],p] for f in sorted(back[0xc5c060]) if f in anch and (p:=before(f,0xc5c060))][:4]
for h,V in POS['helpers'].items():
    if h not in rules: L.append(['A',h,'helper']); L+=V
RX=re.compile(r'\[(?!rsp|rip|rbp)\w+(?: \+ r\w+(?:\*\d)?)? \+ (0x[0-9a-f]+)\]')
def field(f,want):
    b,mk,_=body(f)
    for ad,sz,m,o in md.disasm_lite(b,0):
        q=RX.search(o)
        if q and int(q[1],16)==want:
            i=b.find(struct.pack('<I',want),ad+2,ad+sz)
            if i<0: continue
            for pre,post in((i-ad,0),(i-ad+4,0),(i-ad+8,4),(i-ad+14,8),(i-ad+22,12)):
                s=max(0,i-pre); t=min(len(b),i+4+post); z=bytearray(mk[s:t]); z[i-s:i-s+4]=b'\0'*4
                if len(re.findall(b'(?=%s)'%rx(b[s:t],z),b,re.S))==1: return pat(b[s:t],z),i-s
P,NP=r'^player-|Player(::|\w*Controller::)|get-player',r'^npc-|\bNpc|Infected|\bAi\w+::'
want={**{v:('Player',P) for v in(11264,12128,12152,12224,12264,19632,20672,21040,21752,21796,21800)},21796:('Player',P+'|joypad'),**{v:('Npc',NP) for v in(7096,7776,7784)},
      2928:('Player vtable','player-is-prone|character-is-prone|in-prone'),5232:('Player vtable','player-is-crouched|Player::'),4520:('Npc vtable','npc-teleport|'+NP)}
OWN={'PlayerMeleeController+336','CommandBinding+48','LaunchCtl+8','CamPick+224','FaceCtl+280','EdgeMgr+240','Rope+224','Rope+240','ListenerMgr+4724072',   # read by the very function the mod hooks
     'ListNode+16','EdgeList+8','PickupState+8','CamInfo+16','CamFinal+16','CamFinal+48','GroupMgr+136','Rope+16','RopeData+160','ExecCtx+24',
     'JoypadSub+428','Joypad+332',   # set where the object is created
     'Player+21040','CinematicManager+176','CinematicProcess+1432','CameraManager+304','FgAnimData+232',   # read by a function whose full name in the exe says which object it gets
     'NavState+248','NavIgnore+224','Character+2492','Facts+32','FactEntry+8','StateMachine+16','StateInfo+24','ItemReloadVt+72','ExecCtx+80','EntitySpawner+120','AnimState+104','Hierarchy+60','Player table+5232','Hierarchy+40','Player+152'}   # read by a function the mod calls or copies; the way to the object is known
OWN|={l.split('\t')[0] for l in (OUT/'found-places.tsv').read_text().split('\n') if l[:1]!='#' and l.endswith('\tdebugger')}   # seen in the running game on the right object
SUM={'Rope+176':('Rope+16','RopeData+160'),'CameraManager+320':('CameraManager+304','CamFinal+16'),'CameraManager+352':('CameraManager+304','CamFinal+48')}
LABEL={2928:'Player table',5232:'Player table',4520:'Npc table'}; seen={}
for p,R in POS['positions'].items(): seen[p]=[['G' if p in OWN else 'F',*r[1:]] for r in R]
for v,(ty,sel) in want.items():   # large numbers: a plain search in functions named after the class is good enough
    key=f'{LABEL.get(v,ty)}+{v}'; R=seen.setdefault(key,[]); n=len(R)
    if n>=3: continue
    for f in sorted((f for f in anch if f in ea and re.search(sel,anch[f][2]) and ea[f]-f<30000),key=lambda f:ea[f]-f):
        if n<8 and struct.pack('<I',v) in A.t[f-A.tva:ea[f]-A.tva] and anch[f][1] not in {x[2] for x in R} and (r:=field(f,v)): n+=1; R.append(['F',*anch[f][:2],r[0],str(r[1]),'4'])
COMPONENTS=read('component-rules.json')
seen|={p:x['rules'] for p,x in COMPONENTS.items()}
usable=lambda p: all(map(usable,SUM[p])) if p in SUM else len(seen.get(p,()))>=3 or p in OWN and bool(seen[p])
for p,R in seen.items(): L.append(['O',p]); L+=[['H',*SUM[p]]] if p in SUM else R
print('positions',len(seen),'with 3+',sum(len(R)>=3 for R in seen.values()),'not usable',{p:len(R) for p,R in seen.items() if not (len(R)>=3 or p in OWN and R or p in SUM)})
F=read('features.json')
for n,x in F.items():
    want=x.get('positions',[])+x.pop('fixed_positions',[])
    want=sorted({*want,*(p for p,c in COMPONENTS.items() if c['feature']==n)}); ok={p for p in want if usable(p)}
    x['positions'],x['fixed_positions']=sorted(ok),sorted(set(want)-ok); L.append(['R',n,*x['addresses'],*x['positions'],*x['fixed_positions']])   # fixed ones come from table.txt
    print(f"{n}: {len(x['addresses'])} addresses, {len(ok)} positions, still fixed numbers: {', '.join(x['fixed_positions']) or 'none'}")
save('features.json',F)
(RULES/'rules.txt').write_text('\n'.join('\t'.join(l) for l in L)+'\n')
print(collections.Counter(l[0] for l in L)); print('no source beyond patterns:',[l for l in L if l[0]=='I'])
for k in('10407','1.4','1.6'):
    T=read(f'reference-{k}.json'); (ROOT/f'resolver/reference-{k}.txt').write_text(''.join(f'{a}\t{v:#x}\n' for a,v in T.items()))
(ROOT/'resolver/reference-1.0.txt').write_text(''.join(f'{a}\t{a}\n' for a in [*rules,'0x1b6fb00']))
