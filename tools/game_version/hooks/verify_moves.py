"""Check the moved code with a second decoder: verify_moves.py EXE FILE...   (FILE from test_hook). Needs Capstone.

Every moved instruction must do the same as the original and point to the same place, the jump back
must lead to the next original instruction, and the patch must lead to the hook.
"""
import collections, re, struct, sys
import capstone
BASE=0x140000000; md=capstone.Cs(capstone.CS_ARCH_X86,capstone.CS_MODE_64)
d=open(sys.argv[1],'rb').read(); pe=struct.unpack_from('<I',d,60)[0]; n=struct.unpack_from('<H',d,pe+6)[0]; o=pe+24+struct.unpack_from('<H',d,pe+20)[0]
S=[struct.unpack_from('<4I',d,o+40*i+8) for i in range(n)]
def code(r,k):
    for vs,va,rs,ra in S:
        if va<=r<va+rs: return d[r-va+ra:r-va+ra+k]
vs,va,rs,ra=S[[i for i in range(n) if d[o+40*i:o+40*i+6]==b'.pdata'][0]]; F=[q for q in struct.iter_unpack('<3I',d[ra:ra+min(vs,rs)//12*12]) if q[0]]
def jumps_back(f):
    """jumps into the 5 replaced bytes, from every part of a split function"""
    hits=[]
    for b,e,u in F:
        p=b
        for _ in range(8):
            h=code(u,4)
            if not h or not (h[0]>>3)&4: break
            p,_,u=struct.unpack('<3I',code(u+4+2*((h[2]+1)&~1),12))
        if p==f:
            for a,z,m,x in md.disasm_lite(code(b,e-b),BASE+b):
                if m[0]=='j' and x.startswith('0x') and BASE+f<int(x,16)<BASE+f+5: hits.append(hex(a))
    return hits
def norm(b,at):
    """instructions with every code-relative operand turned into its absolute target"""
    out=[]
    for a,z,m,ops in md.disasm_lite(b,at):
        ops=re.sub(r'\[rip ([+-]) (0x[0-9a-f]+|\d+)\]',lambda q:'[@%x]'%(a+z+int(q[1]+q[2],0)),ops); out.append((m,ops,z,a))
    return out
bad=0; c=collections.Counter(); moved=collections.Counter()
for f in sys.argv[2:]:
    for l in open(f):
        t,rva,size,slot,st,stolen,s,p=(l.rstrip('\n').split(' ')+['']*8)[:8]
        if st!='ok': c[t,'refused']+=1; continue
        rva,slot,stolen,s,p=BASE+int(rva,16),int(slot,16),int(stolen),bytes.fromhex(s),bytes.fromhex(p); src=code(rva-BASE,stolen)
        x=norm(src,rva); y=norm(s[16:],slot+16); back=y[-1] if y else None
        while x and x[-1][0]=='int3': x.pop()
        a=[q[:2] for q in x]; b=[q[:2] for q in y[:-1]]
        ok=a==b and 5<=stolen and back[0]=='jmp' and int(back[1],16)==rva+stolen and sum(q[2] for q in norm(src,rva))==stolen and sum(q[2] for q in y)==len(s)-16
        ok=ok and s[:8]==struct.pack('<Q',0x7FF012345678) and norm(s[8:14],slot+8)[0][:2]==('jmp','qword ptr [@%x]'%slot) and norm(p,rva)[0][:2]==('jmp',hex(slot+8))
        c[t,'right' if ok else 'WRONG']+=1; bad+=not ok
        if t=='T' and (h:=jumps_back(rva-BASE)): bad+=1; print('JUMPS BACK',hex(rva),h)
        if ok and any('@' in q[1] for q in x): moved['data reference']+=1
        if ok and any(q[0][0]=='j' for q in x): moved['jump']+=1
        if ok and any(q[0]=='call' for q in x): moved['call']+=1
        if not ok and bad<6: print('WRONG',hex(rva),x,y,p.hex())
print('targets',{k:v for (t,k),v in c.items() if t=='T'},'functions',{k:v for (t,k),v in c.items() if t=='F'},'with corrected',dict(moved)); sys.exit(bad!=0)
