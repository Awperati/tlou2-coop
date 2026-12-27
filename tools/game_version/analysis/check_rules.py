"""Test the 1.0 rules on every version: check_rules.py. Writes ../data/addresses.json.

Reference addresses come from identical functions, their references and script names, so they are not
fully independent of the rules. Every rule must give exactly one hit; anything else counts as failed.
"""
import multiprocessing as mp
from exe import *

rules=read('rules.json')
def reference(A,B,W,votes=None):   # votes: filled with the points behind each answer
    na,nb=A.natives(),B.natives(); vt=collections.defaultdict(collections.Counter)
    for h,f in na.items():
        if f in W and h in nb: vt[f][nb[h]]+=5
    for h,l in A.ix.items():
        m=B.ix.get(h)
        if m and len(l)==len(m)==1:
            vt[l[0]][m[0]]+=5
            for (o,t),(p,u) in zip(A.refs[l[0]],B.refs[m[0]]):
                if o==p: vt[t][u]+=1
    if votes is not None: votes.update({v:c for v,c in vt.items() if v in W})
    T={}
    for v in W:
        if vt[v]: T[hex(v)]=vt[v].most_common(1)[0][0]
        elif W[v][0]=='.text':
            key=A.norm(v,v+48)[0]; c=[q for q in range(v-0x200,v+0x8000) if B.norm(q,q+48)[0]==key]
            if len(c)==1: T[hex(v)]=c[0]
    return T
def readable(hexed):
    b=bytes.fromhex(hexed); out=[]; i=0
    while i<len(b):
        if b[i]==0x5c: i+=1; out.append(f'{b[i]:02X}')
        else: out.append('??' if b[i]==0x2e else f'{b[i]:02X}')
        i+=1
    return ' '.join(out)
def one(h): return h[0] if len(h)==1 else None
def evaluate(k):
    B=load(k)
    if k=='1.0': T={a:int(a,16) for a in rules}
    else:
        A=Exe(exe_path('1.0')); A.index(); B.index(); T=reference(A,B,addrs(A))
    ends=dict(B.f); bystr=lambda s: one([f for f in B.str.get(s,())]); res={}
    for a,o in rules.items():
        r=res[a]={}
        if o['N']: r['name']=B.nat.get(bytes.fromhex(o['N'][0][0]))
        if o['S']: r['text']=bystr(o['S'][0])
        for i,((t,key,_),rx,_) in enumerate(o['X']):
            f=B.nat.get(bytes.fromhex(key)) if t=='N' else bystr(key); r[f'via{i}']=None
            if f in ends:
                m=re.findall(b'(?=(%s....))'%bytes.fromhex(rx),B.t[f-B.tva:ends[f]-B.tva],re.S)
                if len(m)==1:
                    p=B.t.index(m[0],f-B.tva)+len(m[0]); r[f'via{i}']=B.tva+p+struct.unpack('<i',m[0][-4:])[0]
        if o['P']: r['pattern']=one(B.pat(o['P'][0][1]))
        for i,(p,off) in enumerate(o.get('U',[])):
            h=one(B.pat(p)); r[f'use{i}']=h and h+off+4+struct.unpack_from('<i',B.t,h+off-B.tva)[0]
    return k,T,res
if __name__=='__main__':
    with mp.get_context('fork').Pool(3) as p: R=p.map(evaluate,FOLDERS)
    for k,T,res in R:
        c=collections.Counter()
        for a,r in res.items():
            for m,g in r.items(): c[re.sub(r'\d','',m),'none' if g is None else 'no reference' if a not in T else 'ok' if g==T[a] else 'WRONG']+=1
        print(k,dict(c),'reference',len(T),'of',len(rules)); save(f'reference-{k}.json',T)
    table={}; best=collections.Counter(); count=collections.Counter()
    for a,o in rules.items():
        good=[m for m in R[0][2][a] if all(res[a][m] is not None and res[a][m]==T.get(a,res[a][m]) for _,T,res in R)]
        kinds=list(dict.fromkeys(re.sub(r'\d','',m) for m in good)); e={'section':o['sec'],'used_in':o['file'],'rules':{}}
        for k,T,res in R[1:]: e[k]=hex(T.get(a) or next(iter({res[a][m] for m in good}),0))
        for m in good:
            q=re.sub(r'\d','',m); i=int(m[len(q):] or 0)
            if q in e['rules']: continue
            e['rules'][q]=({'name':lambda:{'fnv1a64':'0x'+bytes.fromhex(o['N'][0][0])[::-1].hex(),'name':o['N'][0][1]},'text':lambda:o['S'][0],'pattern':lambda:o['P'][0][1],
                'via':lambda:{'function':o['X'][i][0][2] or o['X'][i][0][1],'kind':'name' if o['X'][i][0][0]=='N' else 'text','bytes_before_reference':readable(o['X'][i][1])},
                'use':lambda:{'pattern':o['U'][i][0],'disp_offset':o['U'][i][1]}})[q]()
        best[kinds[0] if kinds else 'NONE']+=1; count[len(kinds)]+=1; table[a]=e
    (OUT/'addresses.json').write_text(json.dumps(table,indent=1)+'\n')
    print('best rule',dict(best)); print('kinds of rule per address',dict(count)); print('no rule:',[a for a,e in table.items() if not e['rules']])
