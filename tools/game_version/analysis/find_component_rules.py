"""Rules for the engine component numbers the mod uses (index in its table): the number a named function hands to the getter 0x126cc80,
as xor edx,edx; lea ecx,[rdx+number]; call. Made from 1.0 only."""
from exe import *
A=load('1.0'); COMP=0x126cc80; SIZE=dict(A.f); HEAD=b'\x33\xd2\x8d\x4a'
USE={1:'second player',6:'enemies',16:'hide story companion',19:'partner weapon'}; found={n:{} for n in USE}
names={f:('N','%016x'%struct.unpack('<Q',h)[0]) for h,f in A.nat.items()}
names|={next(iter(o)):('S',s) for s,o in A.str.items() if len(o)==1 and None not in o and '__cdecl' in s and len(s)<300 and '\t' not in s}
for f,name in names.items():
    if f not in SIZE or SIZE[f]-f>30000: continue
    b=A.t[f-A.tva:SIZE[f]-A.tva]; refs=A.norm(f,SIZE[f])[1]
    for q,t in refs:
        s=q-6
        if t!=COMP or s<0 or b[s:s+4]!=HEAD or b[q-1]!=0xE8 or b[s+4] not in USE: continue
        for pre,post in ((0,0),(0,4),(4,0),(4,4),(8,8),(16,8)):
            lo,hi=max(0,s-pre),min(len(b),q+4+post); keep=[i!=s+4 and not any(r<=i<r+4 for r,_ in refs) for i in range(lo,hi)]
            rx=b''.join(re.escape(b[i:i+1]) if m else b'.' for i,m in zip(range(lo,hi),keep))
            if len(re.findall(b'(?=%s)'%rx,b,re.S))==1:
                found[b[s+4]].setdefault(name,(hi-lo,SIZE[f]-f,' '.join('%02X'%b[i] if m else '??' for i,m in zip(range(lo,hi),keep)),s+4-lo)); break
out={}
for n,R in found.items():
    best=sorted(R.items(),key=lambda x:x[1][:2])[:6]
    out[f'Component+{n}']={'feature':USE[n],'rules':[['F',*name,p,str(o),'1'] for name,(_,_,p,o) in best]}
    print(n,len(R),[name[1][:60] for name,_ in best])
save('component-rules.json',out)
