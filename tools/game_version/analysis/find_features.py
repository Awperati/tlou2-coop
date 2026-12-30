"""What each part of the mod needs: addresses and object positions, taken from the mod source by following its calls.

Entry functions and hook groups are listed by hand. Writes data/features.json. Needs data/position-rules.json.
"""
import collections, json, os, pathlib, re
ROOT=pathlib.Path(__file__).resolve().parent.parent; OUT=ROOT/'data'; SRC=ROOT.parents[1]/'src'
ADDR=json.loads((OUT/'addresses.json').read_text()); POS=json.loads((OUT/'position-rules.json').read_text())['positions']; USES=json.loads((OUT/'positions.json').read_text())
FILES={p.name:p.read_text(errors='replace').split('\n') for p in [SRC/'mod/game_bridge.cpp',SRC/'mod/fiber_hook.cpp',SRC/'mod/dllmain.cpp',SRC/'vm/vm_main.cpp']}
defs={}   # (file, function) -> lines
for f,s in FILES.items():
    cur=None
    for i,l in enumerate(s,1):
        m=re.match(r'^(?!\s|//|#|using|namespace|\}|constexpr|struct|enum|std::atomic)[\w:<>,\s\*&~"]*?(\w+)\s*\([^;]*$',l)
        one=re.match(r'^(?!\s|//|#|using|constexpr|struct|enum|static const|std::atomic)[\w:<>,\*& ]*?(\w+)\s*\([^;{=]*\)\s*(?:const )?\{.*\}',l)   # whole function on one line
        if one: defs.setdefault((f,one[1]),[]).append([i,i]); cur=None; continue
        if m and ('{' in l or l.rstrip().endswith((',',')'))): cur=(f,m[1]); defs.setdefault(cur,[]).append([i,i])
        if cur: defs[cur][-1][1]=i
        if l.startswith('}'): cur=None
def owner(f,i): return next((d for d,r in defs.items() if d[0]==f and any(a<=i<=b for a,b in r)),None)
code=lambda l: re.sub(r'//.*','',l)
direct=collections.defaultdict(set); names={}
for f,s in FILES.items():
    for i,l in enumerate(s,1):
        for m in re.finditer(r'\b(k\w+) = (0x[0-9A-Fa-f]+)',code(l)):
            if hex(int(m[2],16)) in ADDR: names[f,m[1]]=hex(int(m[2],16))
for d,r in defs.items():
    t='\n'.join(code(l) for a,b in r for l in FILES[d[0]][a-1:b])
    direct[d]|={a for h in re.findall(r'0x[0-9A-Fa-f]{5,8}\b',t) if (a:=hex(int(h,16))) in ADDR}|{a for (f,n),a in names.items() if f==d[0] and re.search(r'\b%s\b'%n,t)}
calls={d:{w for a,b in r for l in FILES[d[0]][a-1:b] for w in re.findall(r'\b(\w+)\s*\(',code(l)) if (d[0],w) in defs and w!=d[1]} for d,r in defs.items()}
# object type of a position, by the name of the variable it is read through
GROUP={'Player Character Process':'player proc b p pl p1 p0 w me cp a1 npc'.split(),'Level':'lv level'.split(),'LevelMgr':['m'],'DrawControl':['dc'],'MeshEntry':['i','e'],'ExecCtx SsContext':['ctx',')'],'Hierarchy':['hier'],'Skeleton':['skel','wskel',')'],'FgAnimData':['fg','wfg','pfg'],
 'AnimControl':['ctl'],'VoxController':['ctrl'],'CinematicManager':['mgr'],'NavState':['navs'],'NavIgnore':['ign'],'JoypadSub':['sub'],'JoypadCtl':['ctrl'],'Npc':['b'],'CinematicProcess':['proc'],'CamPick':['self'],'Rope':['data'],'HandleNode':['node','hp','h'],'Player::Active':['self'],'AttackInfo':['info'],'EntitySpawner':['sp'],'SpawnerTable':['tab'],'Joypad':['slot'],'FaceCtl':['ctl'],'EdgeMgr':['mgr'],'GroupMgr':['mgr'],'GameTaskGraphMgr':['taskMgr_']}
TYPE={('WorldPos','at'):'Process',('WorldRot','at'):'Process',('HookedMeleeKick','controller'):'PlayerMeleeController',('HookedMeleeKick','her'):'PlayerMeleeController',('HookedTaken','copy'):'CommandBinding',('HookedLaunch','a2'):'LaunchCtl',('QueueLoadActor','info'):'PackageInfo',
 ('HookedListenRemove','node'):'ListNode',('EdgeListReadable','list'):'EdgeList',('ReadStateProcess','state'):'PickupState',('HookedDialogFacts','facts'):'Facts',('RemapSpeakerFacts','facts'):'Facts',('RemapSpeakerFacts','e'):'FactEntry',
 ('VoxOwnerRaw','ctrl'):'VoxController',('HookedCamSet','in'):'CamInfo',('AnimLayersOf','e'):'LayerEntry',('AnimLayersOf','layer'):'AnimLayer',('AnimStateId','i'):'LayerEntry',('AnimStateId','layer'):'AnimLayer',('AnimStateId','b'):'AnimTrack',('AnimStateId','node'):'AnimState',
 ('PlayerState','b'):'StateMachine',('PlayerState','c'):'StateInfo',('IsPaused','clock'):'Clock',('IsPaused','g'):'GameState',('FrameChange','cam'):'CameraManager',('Main','mgr'):'CameraManager',('OnPlayerJoints','rc)'):'ItemReloadVt',('QueuePlayerTable','proc'):'HandleNode',('BuildSkelInfo','hier'):'Hierarchy',('RawProcessName','vt'):'ProcessVt'}   # (mod function, variable) -> object
def typed(v,base,fn):
    if (t:=TYPE.get((fn,base))) and f'{t}+{v}' in POS: return f'{t}+{v}'
    if v=='8' and base in HANDLE: return 'process handle+8'
    if base=='vt': return f'Player table+{v}' if v in('2928','5232') else f'{fn}:vt+{v}'
    c=[f'{t}+{v}' for g,bs in GROUP.items() if base in bs for t in g.split() if f'{t}+{v}' in POS]
    return c[0] if c else f'{fn}:{base.strip(")") or "p"}+{v}'   # object type not worked out: named after the mod function and its variable
NOT_GAME={('AnimLayersOf','48')}   # a text buffer
LOCAL={'dst','s','seg','oX','64','out','offPos_','pop','sent','n'}   # the mod's own buffers and counters
HANDLE={'index','g_handle','slot','i'}   # +8 there is the id in a process handle {node, id}
pos=collections.defaultdict(set); NOT={'300','5240','19','33','52','1264','1268','1304','1312','1320'}   # not object positions, or part of the controller copy
for v,u in USES.items():
    for f,i,base,_ in u:
        if v not in NOT and base not in LOCAL and f in FILES and (d:=owner(f,i)) and (d[1],v) not in NOT_GAME: pos[d].add(typed(v,base,d[1]))
pos['fiber_hook.cpp','HookedListenAdd']|={'ListenerMgr+4724072'}   # through a constant
pos['game_bridge.cpp','JoypadSlot']|={'Joypad slots+1312','Joypad slot size+9584'}
def reach(d,seen):
    if d in seen: return
    seen.add(d)
    for c in calls.get(d,()): reach((d[0],c),seen)
G,H,V='game_bridge.cpp','fiber_hook.cpp','vm_main.cpp'
FEATURES={   # name: entry functions in the bridge, functions elsewhere, hook targets installed at start
 'player state':('ReadLocalPlayer PollStance',(),''),
 'second player':('QueueSpawnPlayer PlayerProcess QueuePlayerJoypad QueuePlayerBeside',((H,'HookedCamPick'),(H,'HookedActiveUpdate'),(H,'HookedEdgeLogout'),(H,'HookedGroupPop'),(H,'HookedGroupPush'),(H,'HookedSetUserId'),(H,'HookedCamAssist'),(H,'HookedListenAdd'),(H,'HookedListenRemove'),(H,'HookedMovePose'),(H,'HookedMeleeKick'),(H,'HookedTaken')),'0xed9bf0 0xed9770 0xedb730 0xec4790 0xec4780 0xda5c30 0x412bc10 0x412bdcc 0x1589350 0x126cc80 0x133ec60 0x8215e0 0xc5a3b0 0x1a4d870 0x1a4e210 0xa83f30 0x1c129d0 0xad61e0 0x15b6c90 0x15b6d70'),
 'partner movement and aim':('TickCloneDrive',((H,'HookedFaceCtl'),(H,'HookedAimDir'),(H,'HookedAimRay'),(H,'HookedRawCopy')),'0xc6e800 0xc6f020'),
 'partner look':('WantCloneLook QueuePlayerShow QueuePlayerLook QueueApplyMeshMask PollLookSwap QueueCloneLookCheck LookPackagesLoaded OwnSpawnLook',((H,'HookedMakePlayer'),),'0xdbe900'),
 'partner weapon':('QueueCloneEquip WantMelee PollOwnMelee OwnMelee',(),'0xbc5160 0xbc5f80 0xbc67e0'),'combat':('TickCombat PollFiring',((H,'HookedSendAttack'),(H,'HookedPostAttack'),(H,'HookedHandleAttack')),'0x3921e0 0x392070 0xb7af30 0x133d360'),
 'throwing':('',((H,'HookedRelease'),(H,'HookedLaunch')),'0xb8d9a0 0xd1e150'),'gestures':('PollGestures QueueGestureEvent',(),''),
 'enemies':('QueueEnemySnapshot ApplyEnemyStates ApplyEnemyDamage',(),''),'hide story companion':('QueueCompanionHidden',(),''),
 'puppet mode':('DrivePuppet ReleasePuppet QueueAutoBody DropRemoteBody',((H,'HookedBump'),),'0xb3c330'),
 'checkpoints and restart':('QueueRestartFromCheckpoint IsPaused',((H,'HookedRememberCheckpoint'),(H,'HookedRestartCheckpoint'),(H,'HookedRestartEncounter'),(H,'HookedLoadRequest')),'0x1200770 0x105f4e0 0x105f8f0 0x1b6f4d0'),
 'story section':('QueueReadSectionIds QueueJumpToSection QueuePlotState',(),''),'pickups':('QueuePickupCheck',((H,'HookedPickedUp'),),'0x88fbf0'),
 'dialog and script calls':('',((H,'HookedNativeInvoke'),(H,'HookedRequestDialog'),(H,'HookedDialogFacts'),(H,'HookedVoxRequest'),(H,'HookedDemForce'),(H,'HookedDemNormal')),'0x160f950 0x1d91f80 0x316c50 0x3172a0 0x12432f0 0x1243a50 0x2b049e0 0x313fb0 0x331a80 0x1d4a120 0x1d51060 0x156b280 0x1240c70'),
 'first-person view':('',((V,'Main'),(V,'HookedPostJoint'),(V,'HookedEvalSegs'),(V,'HookedSnapshot'),(V,'HookedCamSet')),''),
 'rifle sling':('',((V,'HookedRopeSkin'),),'0x1376d40')}
out={}; got=set()
for n,(b,o,h) in FEATURES.items():
    seen=set(); start=[(G,x) for x in b.split()]+list(o); miss=[d for d in start if d not in defs]
    if miss: raise SystemExit(f'{n}: unknown functions {miss}')
    for d in start: reach(d,seen)
    a=set(h.split())|{x for d in seen for x in direct[d]}; bad=a-set(ADDR); assert not bad,(n,bad)
    out[n]={'addresses':sorted(a),'positions':sorted({x for d in seen for x in pos[d]})}; got|=a
rest=collections.defaultdict(list)
for a in ADDR:
    if a not in got: rest[a]=[d[1] for d in direct if a in direct[d]]
out['developer commands']={'addresses':sorted(rest),'positions':[],'used_by':sorted({x for u in rest.values() for x in u})}
(OUT/'features.json').write_text(json.dumps(out,indent=1))
for n,x in out.items(): print(f"{n}: {len(x['addresses'])} addresses, {len(x['positions'])} positions")
print('developer commands use',out['developer commands']['used_by']); print('addresses covered',len(got|set(rest)),'of',len(ADDR),'; no user found:',[a for a,u in rest.items() if not u])
