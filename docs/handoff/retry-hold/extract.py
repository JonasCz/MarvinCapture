import re,glob,os,sys
out=[]
def tc(s):
    h,m,s_,f=[int(x) for x in re.split('[:;]',s)]
    return h*3600+m*60+s_+f/27.
for f in sorted(glob.glob(os.environ['TEMP']+'/MarvinCapture-2026*.log')):
    if os.path.getsize(f)>9e6: continue
    cam='?';cur=None
    for l in open(f,encoding='utf8',errors='replace'):
        m=re.search(r'source node \d+, ([^;]*);',l)
        if m: cam=m[1][:22]
        if 'retry of bad sections on' in l:
            cur=dict(f=os.path.basename(f)[14:29],cam=cam,slow='slow motion' in l,p=[],end=0,frames=0,left=0,secs=0); out.append(cur)
        if cur is None: continue
        m=re.search(r'retry: section \d+: ([\d.]+)-([\d.]+) s of tape .*?(\d+) bad (?:frame|GOP).*? at (.*)',l)
        if m:
            a=float(m[1]);hdv=' s-' in m[4]
            t0=None;cur['secs']+=1
            for x in re.finditer(r'(\d\d:\d\d:\d\d[:;]\d\d)-(\d\d:\d\d:\d\d[:;]\d\d)|([\d.]+) s-([\d.]+) s',m[4]):
                if x[1]:
                    s,e=tc(x[1]),tc(x[2])
                    if t0 is None:t0=s
                    s=a+.5+s-t0;e=a+.5+e-t0+.04
                else: s,e=float(x[3]),float(x[4])+.04
                if 0<=e-s<120: cur['p'].append((s,e-s))
        m=re.search(r'(?:recording ends at|deck at) ([\d.]+) s',l)
        if m: cur['end']=max(cur['end'],float(m[1]))
        m=re.search(r'in all: .*; (\d+) bad .*first, (\d+) left',l)
        if m: cur['frames'],cur['left']=int(m[1]),int(m[2])
out=[c for c in out if c['p']]
with open('real.txt','w') as g:
    for c in out:
        P=sorted(c['p']);Q=[]
        for s,d in P:
            if Q and s<=Q[-1][0]+Q[-1][1]+.5: Q[-1][1]=max(Q[-1][1],s+d-Q[-1][0])
            else: Q.append([s,d])
        c['Q']=Q
        g.write('%d %d %.0f\n'%(len(Q),c['slow'],max(c['end'],Q[-1][0]+30))+' '.join('%.2f %.2f'%tuple(q) for q in Q)+'\n')
        print(c['f'],c['cam'],'slow' if c['slow'] else 'norm','sections',c['secs'],'places',len(Q),'frames %d left %d'%(c['frames'],c['left']),'gaps',[round(Q[i+1][0]-Q[i][0]-Q[i][1],1) for i in range(len(Q)-1)][:40])
