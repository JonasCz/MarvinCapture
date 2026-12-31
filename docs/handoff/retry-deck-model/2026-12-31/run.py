# per wind: position by ATN/300 (SP seconds), start delay, speed at PLAY, run-on, picture delay
import sys
from an2 import atn
def load(f):
    A=[];C=[];D=[];H=[];T=[]
    for l in open(f,errors='replace'):
        p=l.rstrip('\n').split(',')
        try: t=float(p[0])
        except: continue
        try:
            if p[1]=='atn' and p[2]=='0c':
                v,b=atn(p[3]); v=v-(1<<23) if v>0x7f0000 else v; A.append((t,v,b))
            elif p[1]=='cmd': C.append((t,p[2],float(p[3]),p[4]))
            elif p[1]=='dv': D.append((t,int(p[3]),p[2]))
            elif p[1]=='hdv': H.append((t,int(p[2]),int(p[3])))
            elif p[1]=='state': T.append((t,' '.join(p[2:5])))
        except (ValueError,IndexError): pass
    return A,C,D,H,T
for f in sys.argv[1:]:
    A,C,D,H,T=load(f); print('==',f)
    for i,(t0,n,ta,ok) in enumerate(C):
        if n in('play','stop') or ok!='09': 
            if ok!='09': print('   ',n,ok)
            continue
        if i+1>=len(C): break
        t1=C[i+1][0]; t2=C[i+2][0] if i+2<len(C) else t1+12
        W=[a for a in A if t0-1<=a[0]<=t1+0.3]; base=[a for a in A if t0-1.5<=a[0]<=t0+.3]
        if not W or not base: continue
        x0=base[-1][1]; mv=next((a[0] for a in W if abs(a[1]-x0)>1500 and a[0]>t0),None)
        lastw=[a for a in W if a[0]<=t1+0.1][-6:]
        v=(lastw[-1][1]-lastw[0][1])/(lastw[-1][0]-lastw[0][0]) if len(lastw)>2 else 0
        xp=lastw[-1][1]+v*(t1-lastw[-1][0])
        # landing: play steady at the end of window: position back-extrapolated to first good picture
        P=[a for a in A if t2-3<=a[0]<=t2]
        if len(P)<3: print('   no play'); continue
        r=(P[-1][1]-P[0][1])/(P[-1][0]-P[0][0])
        s=D or H; pic=None
        if D:
            seq=[d for d in D if t1<d[0]<t2]
            # first frame of the run in which atn goes on evenly up to the end
            k=len(seq)-1
            while k>0 and 0<seq[k][1]-seq[k-1][1]<=54: k-=1
            if seq: pic=seq[k][0]; land=seq[k][1]
        else:
            pic=None; land=None
        play_line=P[-1][1]-r*P[-1][0]     # atn = play_line + r t
        eq=play_line+r*t1                  # where a play begun at t1 would have been
        if land is None:
            # deck atn first on the line
            c=[a for a in A if t1<a[0]<=t2 and abs(a[1]-(play_line+r*a[0]))<0.35*max(r,1)]
            if c: pic,land=c[0][0],c[0][1]
        print('%-5s %5.1fs from %6.0f moves %s v@PLAY %6.1fx run-on %6.1f s(SP) picture %s after PLAY; net %.1f s wound'%(n,t1-t0,x0/300,'%.1f'%(mv-t0) if mv else '-',v/300,(land-xp)/300 if land is not None else 0,'%.1f'%(pic-t1) if pic else '-',(land-x0)/300 if land is not None else 0))
