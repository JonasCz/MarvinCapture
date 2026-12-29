import sys,re,collections,statistics as st
def tcs(s,fps):
    m=re.match(r'(\d+):(\d+):(\d+)[:;](\d+)$',s)
    return None if not m else int(m[1])*3600+int(m[2])*60+int(m[3])+int(m[4])/fps
def med(x): return st.median(x) if x else None
def an(c,fps):
    ev=[l.strip().split(',') for l in open(c+'.ev.csv')]; ix=[l.strip().split(',') for l in open(c+'.ix.csv')]
    cmd=[(float(e[0]),e[2],e[3],float(e[4]),e[5]) for e in ev if e[1]=='cmd']
    dv=ix[0][1]=='dv'
    if dv: pts=[(float(r[0]),tcs(r[2],fps)) for r in ix if len(r)>=4]; pos=[p for p in pts if p[1] is not None]; pic=pos
    else:
        pos=[(float(e[0]),int(e[2])/round(fps)) for e in ev if e[1]=='tc']; pic=[(float(r[0]),int(r[2])/9e4) for r in ix if len(r)>6 and r[2]!='-1']
    def line(P,a,b):   # play: position - time is constant
        return med([p-t for t,p in P if a<=t<=b])
    allt=[float(r[0]) for r in ix]
    out=[]
    for i in range(1,len(cmd)-1):
        t0,n,b,ta,ok=cmd[i]
        if n in('play','stop','prep') or ok!='09': 
            if ok!='09': print('   ',n,'answer',ok)
            continue
        j=i+1
        if cmd[j][1]=='stop': print('   ',n,'needed STOP first'); j+=2 if cmd[j+1][1]=='play' else 1
        if j>=len(cmd): break
        t1=cmd[j][0]; t2=cmd[j+1][0] if j+1<len(cmd) else t1+6
        A=line(pos,t0-2,t0); B=line(pos,t2-2.2,t2); T=t1-t0
        if A is None or B is None: print('   ',n,'%.0fs: no position'%T); continue
        net=(B+t1)-(A+t0)      # where play would have to have been at t1
        P=line(pic,t2-2.2,t2); L=line(pic,t0-2,t0)
        f=None
        if P is not None: f=next((t for t,p in pic if t>t1 and abs(p-t-P)<0.25 and (L is None or abs(P-L)>0.6)),None)
        during=sum(t0+1<t<t1 for t in allt)/max(T-1,.1)
        x0=A+t0; pf=(B+f) if f else None
        out.append((n,T,net,None if f is None else f-t1,None if f is None else pf-x0,during))
    print(c,'DV' if dv else 'HDV'); g=collections.OrderedDict()
    for o in out: g.setdefault(o[0],[]).append(o)
    for n,L in g.items():
        s=' | '.join('%.1fs: %+.1f s of tape, picture %s after PLAY, %.0f pics/s'%(o[1],o[2],'%.1f s'%o[3] if o[3] is not None else '?',o[5]) for o in L)
        if len(L)>=3:
            x=[o[1] for o in L]; y=[o[2] for o in L]; mx=sum(x)/len(x); my=sum(y)/len(y); v=sum((a-mx)*(b-my) for a,b in zip(x,y))/sum((a-mx)**2 for a in x)
            F=[ (o[1]+o[3])-o[4]/v for o in L if o[3] is not None]
            r=max(abs(b-(my+v*(a-mx))) for a,b in zip(x,y))
            s+='\n      => speed %.1fx, offset %+.1f s, off the line by up to %.1f s; dead time %s s'%(v,my-v*mx,r,' '.join('%.1f'%z for z in F))
        print('  %-4s'%n,s)
for c,f in zip(sys.argv[1::2],sys.argv[2::2]): an(c,float(f))
