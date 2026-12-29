D={'HDR-HC1E':dict(vb=6.7,Db=2.5,vf=6.8,Df=1.7,vw=33,Dw=8.6,pb=1.5,pf=1.5),'HV10':dict(vb=7.8,Db=7.0,vf=8.1,Df=2.6,vw=29,Dw=9,pb=4,pf=2),
   'MV890':dict(vb=11.8,Db=6.5,vf=11.8,Df=.7,vw=30,Dw=8,pb=2,pf=1.5),'MV890 slow':dict(vb=11.8,Db=6.5,vf=11.8,Df=.7,vw=30,Dw=8,pb=2,pf=1.5,rho=1/3)}
W=dict(turn=5,other=2,thread=30)
def cost(d,g,wear):
    rho=d.get('rho',1); s=1.; slow=0 if rho==1 else 2.6+.9; h=1. if rho==1 else 2.5
    v=d['Db']+(d['pb']+s+h)/d['vb']+d['pb']+s/rho+h+slow+wear*2*W['turn']
    back=min(g/d['vb'],g/d['vw'])
    o={'play':g-s,'search':d['Df']+d['pf']+max(0,g-s-d['pf'])/d['vf']+wear*2*W['other'],'FF':d['Dw']+d['pb']+max(0,g-s-d['pb'])/d['vw']+wear*W['thread']}
    k=min(o,key=o.get); return v,back+o[k]+s/rho+slow,k
for n,d in D.items():
    for w in (0,1):
        lim=next((g for g in range(5,2000) if cost(d,g,w)[1]>cost(d,g,w)[0]),None)
        print('%-11s wear %d: visit %.0f s; sweep better up to %s s apart;'%(n,w,cost(d,60,w)[0],lim),' '.join('%d:%.0f(%s)'%(g,cost(d,g,w)[1],cost(d,g,w)[2]) for g in (20,60,100,159,300)))
    x=next(g for g in range(5,3000) if d['Dw']+g/d['vw']<d['Df']+g/d['vf']); print('            FF is quicker than search from %d s of tape on; REW than reverse search from %d s'%(x,next(g for g in range(5,3000) if d['Dw']+1+g/d['vw']<d['Db']+g/d['vb'])))
