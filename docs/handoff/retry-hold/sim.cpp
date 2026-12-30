// Event-level model of retry: when to go back, how to return. All seconds of time / tape.
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <vector>
#include <string>
#include <random>
#include <algorithm>
#include <map>
#include <cstring>
using namespace std;
struct Way{double v,dead,pre;};
struct Deck{const char*name;Way back,rew,fwd,ff;double speed,change,after;};
// dead: start+first picture+run-on read again. ZR85 fitted to the log of 2026-12-29; others docs/reference/retry-deck-model.md
static Deck decks[]={
 {"ZR85-slow",{9.7,4.5,3.8},{30,8.8,3.8},{9.9,1.8,2.5},{30,8,2.5},.32,8.0,2.5},
 {"MV890-slow",{11.8,6.5,2.8},{30,8.8,2.8},{11.8,.7,1.6},{30,8,1.6},.33,8.0,2.5},
 {"MV890",{11.8,6.5,2.8},{30,8.8,2.8},{11.8,.7,1.6},{30,8,1.6},1,0,1},
 {"HC1E",{6.7,2.5,1.4},{33,10,1.4},{6.8,1.7,2.4},{33,8.6,2.4},1,0,1},
 {"HV10",{7.8,7.0,5},{29,9.7,5},{8.1,2.6,3.6},{29,9,3.6},1,0,1},
 {"no-search",{0,0,0},{30,9.5,6},{0,0,0},{30,8.5,6},1,0,1}};
static double TW=5;
struct Cost{double t=0,heads=0;int turn=0,other=0,thread=0;
 double wear()const{return (.2*heads+TW*turn+2*other+30*thread);}
 double tot(double w)const{return t+w*wear();}
 void add(const Cost&c){t+=c.t;heads+=c.heads;turn+=c.turn;other+=c.other;thread+=c.thread;}};
static double WW=1;typedef mt19937_64 Rng;
static Cost mk(double t,double h,int tu,int o,int th){Cost c;c.t=t;c.heads=h;c.turn=tu;c.other=o;c.thread=th;return c;}
static Cost back(const Deck&d,double dist){Cost b;double best=1e18;
 if(d.back.v>0){double t=d.back.dead+(dist+d.back.pre)/d.back.v+d.back.pre;b=mk(t,t,2,0,0);best=b.tot(WW);}
 {double t=d.rew.dead+(dist+d.rew.pre)/d.rew.v+d.rew.pre;Cost c=mk(t,d.rew.pre,2,0,1);if(c.tot(WW)<best)b=c;}
 return b;}
static Cost pass(const Deck&d,double g){Cost b=mk(g,g,0,0,0);double best=b.tot(WW);
 if(d.fwd.v>0&&g>d.fwd.pre){double t=d.fwd.dead+(g-d.fwd.pre)/d.fwd.v+d.fwd.pre;Cost c=mk(t,t,0,2,0);if(c.tot(WW)<best){b=c;best=c.tot(WW);}}
 if(g>d.ff.pre){double t=d.ff.dead+(g-d.ff.pre)/d.ff.v+d.ff.pre;Cost c=mk(t,d.ff.pre,0,0,1);if(c.tot(WW)<best)b=c;}
 return b;}
static Cost rd(const Deck&d,double dur){double t=dur/d.speed+d.change;return mk(t,t,0,d.change>0?2:0,0);}
struct Place{double p,d;int need;};           // need: re-reads until clean, 99 never
struct Tape{vector<Place>v;double len;};
struct Opt{bool ret=false;int att=2;};         // ret: return to the frontier by the cheapest way (and turn at once when damage is left)
static Cost trip(const Deck&d,const Tape&T,int i,int j,double F,const Opt&o){
 Cost c;vector<int>al;for(int k=i;k<j;k++)al.push_back(k);
 double at=F;
 for(int a=1;a<=o.att&&!al.empty();a++){
  c.add(back(d,at-T.v[al[0]].p));
  double e=-1;
  for(int k:al){if(e>=0){double g=T.v[k].p-e;double A=min(g,d.after);c.add(mk(A,A,0,0,0));if(g>A)c.add(pass(d,g-A));}
   c.add(rd(d,T.v[k].d));e=T.v[k].p+T.v[k].d;}
  vector<int>l;for(int k:al)if(T.v[k].need>a)l.push_back(k);
  at=e;
  bool again=!l.empty()&&a<o.att;
  if(!again||(!o.ret&&d.speed>=1)){ // on to the frontier (normal-speed re-reads play on to the section's end in every attempt today)
   double D=F-e,A=min(D,d.after);c.add(mk(A,A,0,0,0));
   if(D>A)c.add(o.ret?pass(d,D-A):mk(D-A,D-A,0,0,0));
   at=F;}
  else {double A=min(F-e,.5);c.add(mk(A,A,0,0,0));at=e+A;}
  al=l;}
 return c;}
// ---- policies: how much clean tape to wait for after a place
struct Pol{string name;int kind;double a,b,c;bool ret;};
static double Rate(const Deck&d,bool ret){ // cost of one more second of tape held
 double h=1+WW*.2,r=1e9;if(d.back.v>0)r=h/d.back.v;r=min(r,1/d.rew.v);
 double f=h;if(ret){if(d.fwd.v>0)f=min(f,h/d.fwd.v);f=min(f,1/d.ff.v);}
 return r+f;}
static double Visit(const Deck&d,double bad){Cost c=back(d,d.after+bad);c.add(rd(d,bad));c.add(mk(d.after,d.after,0,0,0));return c.tot(WW);}
static double engineHold(const Deck&d,const vector<double>&g,bool playret,double hi){ // marvin_plan_hold(); playret: the return counted as PLAY
 int n=min<int>(16,g.size());double lo=d.after;if(n<3)return lo;
 double h=1+WW*.2,rate=d.back.v>0?h/d.back.v:1e9;rate=min(rate,1/d.rew.v);
 double V=Visit(d,.5),R=rd(d,.5).tot(WW),bw=lo,best=-1;
 for(int i=-2;i<n;i++){double w=i==-2?lo:i==-1?hi:g[g.size()-n+i]+.5;if(w<lo||w>hi)continue;
  double vain=V+rate*w+(playret?h*w:pass(d,w).tot(WW)),s=0,ws=0,we=1;
  for(int k=n-1;k>=0;k--){double x=g[g.size()-n+k];double A=min(x,d.after);double c=x<=w?rate*(x+.5)+h*A+(x>A?pass(d,x-A).tot(WW):0)+R:vain;s+=we*c;ws+=we;we*=.85;}
  double m=s/ws;if(best<0||m<best-1e-9||(m<=best+1e-9&&w<bw)){best=m;bw=w;}}
 return bw;}
// smooth in log distance + prior: minimises E[cost] over w on a log grid.
struct Grid{static const int N=60;double x[N];Grid(){for(int i=0;i<N;i++)x[i]=exp(log(.5)+i*(log(3600.)-log(.5))/(N-1));}};
static Grid G;
static double bayesHold(const Deck&d,const vector<double>&g,bool ret,double width,double age,double prior,double hi,double fail){
 double f[Grid::N];for(double&z:f)z=prior/Grid::N;double we=1;
 for(int k=(int)g.size()-1;k>=0&&we>.02;k--,we*=age){double s=0,q[Grid::N];double l=log(max(.5,min(3600.,g[k])));
  for(int i=0;i<Grid::N;i++){double z=(log(G.x[i])-l)/width;q[i]=exp(-.5*z*z);s+=q[i];}
  for(int i=0;i<Grid::N;i++)f[i]+=we*q[i]/s;}
 double tot=0;for(double z:f)tot+=z;
 double h=1+WW*.2,rate=d.back.v>0?h/d.back.v:1e9;rate=min(rate,1/d.rew.v);
 auto fw=[&](double w){double A=min(w,d.after);return h*A+(w>A?(ret?pass(d,w-A).tot(WW):h*(w-A)):0);};
 auto fwp=[&](double w){double A=min(w,d.after);return h*A+(w>A?pass(d,w-A).tot(WW):0);};
 double R=rd(d,.5).tot(WW),B=back(d,0).tot(WW);
 // new visit saved: B ; in the sweep: way over the gap both ways
 double lo=d.after,best=1e18,bw=lo,base=0;
 double in=0,cum=0;
 // w=lo first, then each grid point above it
 for(int i=-1;i<Grid::N;i++){double w=i<0?lo:G.x[i];if(i>=0&&(w<=lo||w>hi))continue;
  in=cum=0;for(int k=0;k<Grid::N;k++)if(G.x[k]<=w){in+=f[k]*(rate*(1+fail)*G.x[k]+fwp(G.x[k]));cum+=f[k];}
  double c=(in+(tot-cum)*(B+rate*w+fw(w)))/tot;
  if(c<best-1e-9){best=c;bw=w;}}
 (void)R;(void)base;return bw;}
static double bestWait(const Deck&d,const double*f,double hi){ // f: probability of each grid distance, the rest: further than the grid
 double tot=0;double lo=d.after,best=1e18,bw=lo,in=0,cum=0;(void)tot;
 vector<double>ret(Grid::N),bk(Grid::N);double b0=back(d,d.after+.5).tot(WW),R=rd(d,.5).tot(WW),h=1+.2*WW;
 auto fw=[&](double w){double A=min(w,d.after);return h*A+(w>A?pass(d,w-A).tot(WW):0);};
 auto bw_=[&](double w){return back(d,w+.5).tot(WW)-b0;};
 for(int i=0;i<Grid::N;i++)ret[i]=fw(G.x[i]),bk[i]=bw_(G.x[i]);
 auto J=[&](double w){in=cum=0;for(int k=0;k<Grid::N&&G.x[k]<=w;k++)in+=f[k]*(bk[k]+ret[k]+R),cum+=f[k];return in+(1-cum)*(b0+R+bw_(w)+fw(w));};
 best=J(lo);for(int i=0;i<Grid::N;i++)if(G.x[i]>lo&&G.x[i]<=hi){double c=J(G.x[i]);if(c<best-1e-9)best=c,bw=G.x[i];}
 return bw;}
static double hazardHold(const Deck&d,const vector<double>&g,double first,double k,double alpha,double rho){
 static const int M=20;double e[M]={0},x[M]={0},edge[M+1];for(int i=0;i<=M;i++)edge[i]=.5*pow(7200.,(double)i/M);
 double we=1;for(int q=(int)g.size()-1;q>=-1&&we>.01;q--,we*=rho){double v=q>=0?g[q]:first;for(int i=0;i<M;i++){if(v<=edge[i])break;x[i]+=we*(min(v,edge[i+1])-edge[i]);if(q>=0&&v<=edge[i+1])e[i]+=we;}if(q>=0&&v<=edge[0])e[0]+=we;}
 double f[Grid::N],s=1;int b=0;double prev=.5;
 for(int i=0;i<Grid::N;i++){while(b<M-1&&G.x[i]>edge[b+1])b++;double w=edge[b+1]-edge[b];double h=(alpha*k*log(edge[b+1]/edge[b])+e[b])/(alpha*w+x[b]);
  double ns=s*exp(-h*(G.x[i]-prev));f[i]=s-ns;s=ns;prev=G.x[i];}
 return bestWait(d,f,1200);}
static double smoothHold(const Deck&d,const vector<double>&g,double width,double age,double prior){
 double f[Grid::N];for(double&z:f)z=prior/Grid::N;double we=1,tot=prior;
 for(int k=(int)g.size()-1;k>=0&&we>.02;k--,we*=age){double sum=0,q[Grid::N];double l=log(max(.5,min(3600.,g[k])));for(int i=0;i<Grid::N;i++){double z=(log(G.x[i])-l)/width;q[i]=exp(-.5*z*z);sum+=q[i];}for(int i=0;i<Grid::N;i++)f[i]+=we*q[i]/sum;tot+=we;}
 for(double&z:f)z/=tot;return bestWait(d,f,1200);}
struct Res{Cost c;int trips=0;double held=0,maxheld=0;vector<double>w;};
static double g_holdmax=1200,g_first=0,g_noise=0;
static double holdFor(const Pol&P,const Deck&d,const vector<double>&g){
 double be=(Visit(d,.5)-rd(d,.5).tot(WW)-d.after*(1+.2*WW))/Rate(d,P.ret);
 switch(P.kind){case 0:return max(P.a,d.after);
  case 1:return engineHold(d,g,P.a>0,180);
  case 2:return max(d.after,P.a*be);                                 // ski rental
  case 3:return bayesHold(d,g,P.ret,P.a,P.b,P.c,1200,0);
  case 4:{ // recency rule: hold only if the last gap(s) were shorter than break-even
    int n=g.size();if(n<1)return d.after;double m=g[n-1];if(n>1&&P.a>1)m=max(m,g[n-2]);return m<be?min(be,m*P.b):d.after;}
  case 5:return 1e9;
  case 7:return hazardHold(d,g,g_first,P.a,P.b,P.c);
  case 8:return smoothHold(d,g,P.a,P.b,P.c);
  case 6:{ // geometric mean +- of recent, hazard threshold with exponential fit
    double s=0,w=1,q=P.c*log(be),qw=P.c;(void)w;for(int k=(int)g.size()-1;k>=0;k--){s+=w*min(g[k],1e4);qw+=w;w*=P.b;}
    double mean=(s+P.c*be*2)/qw;(void)q;return mean<be?P.a*be:d.after;}
 }return d.after;}
static Res runp(const Deck&d,const Tape&T,const Pol&P){
 g_first=T.v[0].p;Deck m=d;if(g_noise>0){Rng q((unsigned)(T.v[0].p*1000));normal_distribution<>Z;auto j=[&](double&x){x*=exp(g_noise*Z(q));};j(m.back.v);j(m.back.dead);j(m.back.pre);j(m.fwd.v);j(m.fwd.dead);j(m.fwd.pre);j(m.change);}
 Res r;Opt o;o.ret=P.ret;vector<double>g;int n=T.v.size(),i=0;double pend=-1;
 while(i<n){int j=i;double w=0,F;
  for(;;){ if(pend>=0){double x=T.v[j].p-pend;if(x>=1)g.push_back(x);}
   pend=T.v[j].p+T.v[j].d;w=holdFor(P,m,g);r.w.push_back(w);
   F=pend+w;if(F>T.v[i].p+g_holdmax)F=max(pend+d.after,T.v[i].p+g_holdmax);
   if(j+1<n&&T.v[j+1].p<=F){j++;continue;}
   break;}
  F=min(F,max(T.len,pend+.1));
  r.c.add(trip(d,T,i,j+1,F,o));r.trips++;r.held+=F-T.v[i].p;r.maxheld=max(r.maxheld,F-T.v[i].p);
  i=j+1;}
 return r;}
static Res oracle(const Deck&d,const Tape&T,bool ret){ // the best split in sweeps, knowing the tape
 int n=T.v.size();vector<double>c(n+1,1e18);vector<int>f(n+1,0);c[0]=0;Opt o;o.ret=ret;
 for(int j=1;j<=n;j++)for(int i=j-1;i>=0&&j-i<=150;i--){double e=T.v[j-1].p+T.v[j-1].d;if(e-T.v[i].p>g_holdmax)break;
  double x=c[i]+trip(d,T,i,j,e+d.after,o).tot(WW);if(x<c[j]){c[j]=x;f[j]=i;}}
 Res r;for(int j=n;j>0;j=f[j]){double e=T.v[j-1].p+T.v[j-1].d;r.c.add(trip(d,T,f[j],j,e+d.after,o));r.trips++;double h=e+d.after-T.v[f[j]].p;r.held+=h;r.maxheld=max(r.maxheld,h);}
 return r;}
// ---- tapes
static double U(Rng&r,double a,double b){return uniform_real_distribution<>(a,b)(r);}
static double LU(Rng&r,double a,double b){return exp(U(r,log(a),log(b)));}
static double E(Rng&r,double m){return exponential_distribution<>(1/m)(r);}
static const char*fam[]={"isolated","clusters","one-stretch","periodic","steadily-bad","changing","real","mixed"};
static Tape gen(Rng&r,int f){
 Tape T;T.len=U(r,1800,5000);vector<double>p;
 auto pois=[&](double a,double b,double m){for(double x=a+E(r,m);x<b;x+=E(r,m))p.push_back(x);};
 auto cluster=[&](double at,double n,double g){double x=at;int k=1+(int)E(r,n);for(int i=0;i<k&&x<T.len;i++){p.push_back(x);x+=E(r,g);}};
 if(f==7){pois(0,T.len,LU(r,200,1500));if(U(r,0,1)<.5){double m=LU(r,300,1500);for(double x=E(r,m);x<T.len;x+=E(r,m))cluster(x,U(r,1,8),LU(r,2,40));}if(U(r,0,1)<.25)cluster(U(r,0,T.len),30,LU(r,1.5,8));}
 if(f==0)pois(0,T.len,LU(r,60,1200));
 if(f==1){double m=LU(r,200,1500),n=U(r,2,12),g=LU(r,2,30);for(double x=E(r,m);x<T.len;x+=E(r,m))cluster(x,n,g);}
 if(f==2){double a=U(r,0,T.len-200),L=LU(r,10,200);pois(a,a+L,LU(r,1.5,10));pois(0,T.len,LU(r,800,4000));}
 if(f==3){double P=LU(r,5,200),j=U(r,.02,.25),miss=U(r,0,.4);for(double x=U(r,0,P);x<T.len;x+=P)if(U(r,0,1)>miss)p.push_back(max(0.,x+P*j*normal_distribution<>()(r)));}
 if(f==4)pois(0,T.len,LU(r,5,40));
 if(f==5)for(double x=0;x<T.len;){double L=LU(r,120,1500),e=min(T.len,x+L);if(U(r,0,1)<.7)pois(x,e,LU(r,5,1000));x=e;}
 if(p.empty())p.push_back(U(r,0,T.len));
 sort(p.begin(),p.end());double pf=U(r,.6,.98),pp=U(r,0,1)<.5?0:U(r,0,.3);
 for(double x:p){double d=min(8.,max(.04,exp(log(.08)+1.1*normal_distribution<>()(r))));
  if(!T.v.empty()&&x<T.v.back().p+T.v.back().d+.5){auto&q=T.v.back();q.d=max(q.d,x+d-q.p);continue;}
  int need=U(r,0,1)<pp?99:1;while(need<9&&U(r,0,1)>pf)need++;T.v.push_back({x,d,need});}
 return T;}
static vector<Tape>real(const char*fn,Rng&r,vector<int>*slow){vector<Tape>v;FILE*f=fopen(fn,"r");int n,s;double L;while(f&&fscanf(f,"%d %d %lf",&n,&s,&L)==3){Tape T;T.len=L;for(int i=0;i<n;i++){double a,b;if(fscanf(f,"%lf %lf",&a,&b)!=2)break;T.v.push_back({a,b,1});}v.push_back(T);if(slow)slow->push_back(s);}if(f)fclose(f);return v;}
int main(int ac,char**av){
 Rng r(12345);vector<int>sl;auto R=real("real.txt",r,&sl);
 string mode=ac>1?av[1]:"main";
 if(mode=="pareto"){Pol A{"t",1,0,0,0,false},B{"s",8,.8,.85,1,true},C{"fr",1,0,0,0,true},D{"at",0,0,0,0,true};
  struct X{const char*n;Pol p;double w,tw;};vector<X>V={{"today",A,1,5},{"new, all as now",B,1,5},{"new, turn x1.5",B,1,7.5},{"new, turn x2",B,1,10},{"new, turn x3",B,1,15},{"new, turn x5",B,1,25},{"new, all x1.5",B,1.5,5}};
  printf("time and turns relative to today, mean over tape families (each family weighs the same)\n");
  for(int g=-1;g<6;g++){printf("%s\n",g<0?"ALL DECKS":decks[g].name);
  for(auto&v:V){double mt=0,mu=0,mh=0,mx=0;for(int f=0;f<8;f++){double t=0,u=0,t0=0,u0=0,th=0,he=0,he0=0;for(int di=0;di<6;di++)if(g<0||di==g)for(int k=0;k<(f==6?(int)R.size():40);k++){Rng q(1000003*f+k+99991);Tape T=f==6?R[k]:gen(q,f);WW=1;TW=5;auto o=runp(decks[di],T,A);t0+=o.c.t;u0+=o.c.turn;he0+=o.c.wear();WW=v.w;TW=v.tw;auto x=runp(decks[di],T,v.p);t+=x.c.t;u+=x.c.turn;TW=5,he+=x.c.wear();th+=x.c.thread;mx=max(mx,x.maxheld);}
    mt+=t/t0/8;mu+=u/u0/8;mh+=he/he0/8;}printf("  %-20s time %.3f turns %.2f wear %.2f  most held %.0f s\n",v.n,mt,mu,mh,mx);}}
  return 0;}
 if(mode=="log"){ // the ZR85 log again: the policy of today
  for(auto&T:R)if(T.v.size()>20&&T.len==5070){Pol P{"engine",1,0,0,0,false};auto x=runp(decks[0],T,P);
   printf("ZR85 log: model %.0f s, %d trips (log: 1036 s, 27 sections)\n",x.c.t,x.trips);for(double w:x.w)printf("%.0f ",w);puts("");
   for(Pol q:vector<Pol>{{"at once",0,0,0,0,false},{"engine+return",1,0,0,0,true}}){auto y=runp(decks[0],T,q);printf("%s %.0f s %d trips\n",q.name.c_str(),y.c.t,y.trips);}
   auto z=oracle(decks[0],T,true);printf("oracle %.0f s %d trips\n",z.c.t,z.trips);}
  return 0;}
 WW=ac>2?atof(av[2]):1;int N=ac>3?atoi(av[3]):150;
 vector<Pol>P={{"today",1,0,0,0,false},{"today, true cost",1,1,0,0,false},{"at once",0,0,0,0,false},
  {"today + fast return",1,0,0,0,true},{"at once + fr",0,0,0,0,true},{"fixed 5 + fr",0,5,0,0,true},{"fixed 15 + fr",0,15,0,0,true},{"fixed 30 + fr",0,30,0,0,true},{"fixed 60 + fr",0,60,0,0,true},
  {"user: last gap<BE + fr",4,1,1.5,0,true},{"last two gaps<BE + fr",4,2,1.5,0,true},{"ski 1.0 BE + fr",2,1,0,0,true},{"ski .5 BE + fr",2,.5,0,0,true},
  {"whole tape + fr",5,0,0,0,true}};
 if(mode=="tune"){P={{"at once + fr",0,0,0,0,true},{"today + fast return",1,0,0,0,true}};
  for(double k:{.2,.4,.7})for(double al:{.3,1.,3.})for(double rh:{.8,.9,.97}){char b[80];snprintf(b,80,"hazard k%.1f a%.1f r%.2f",k,al,rh);P.push_back({b,7,k,al,rh,true});}
  for(double wd:{.5,.8})for(double ag:{.75,.85,.95})for(double pr:{.3,1.,3.}){char b[80];snprintf(b,80,"smooth w%.1f g%.2f p%.1f",wd,ag,pr);P.push_back({b,8,wd,ag,pr,true});}}
 else{P.push_back({"smoothed + fr",8,.5,.85,1,true});P.push_back({"hazard + fr",7,.4,1,.9,true});}
 if(ac>4)g_noise=atof(av[4]);int seed=ac>5?atoi(av[5]):0;
 map<string,vector<double>>rel;vector<vector<double>>S(P.size()+1,vector<double>(8,0)),Tm=S,Tu=S,Hm=S;
 vector<vector<double>>byd(P.size()+1,vector<double>(6,0));
 for(int f=0;f<8;f++)for(int di=0;di<6;di++)for(int k=0;k<(f==6?(int)R.size():N);k++){
  Tape T;Rng q(1000003*f+k+7777777L*seed);if(f==6)T=R[k];else T=gen(q,f);
  auto o=oracle(decks[di],T,true);double b=o.c.tot(WW);
  auto put=[&](int p,const Res&x){S[p][f]+=x.c.tot(WW);Tm[p][f]+=x.c.t;Tu[p][f]+=x.c.turn;Hm[p][f]=max(Hm[p][f],x.maxheld);byd[p][di]+=x.c.tot(WW)/max(b,1.);};
  put(P.size(),o);for(size_t p=0;p<P.size();p++)put(p,runp(decks[di],T,P[p]));}
 printf("wear weight %.1f: total cost relative to the best possible (which knows the tape)\n%-26s",WW,"");for(auto f:fam)printf("%13s",f);printf("%9s\n","mean");
 int O=P.size();for(size_t p=0;p<P.size();p++){printf("%-26s",P[p].name.c_str());double m=0,l=0;for(int f=0;f<8;f++){double x=S[p][f]/S[O][f];m+=x;l=max(l,x);printf("%13.3f",x);}printf("%9.3f worst %.2f\n",m/8,l);}
 if(mode=="main"){printf("\nretry time, relative to today\n");for(size_t p=0;p<P.size();p++){printf("%-26s",P[p].name.c_str());for(int f=0;f<8;f++)printf("%13.3f",Tm[p][f]/Tm[0][f]);puts("");}printf("%-26s","best possible");for(int f=0;f<8;f++)printf("%13.3f",Tm[O][f]/Tm[0][f]);
 printf("\n\nturns, relative to today\n");for(size_t p=0;p<P.size();p++){printf("%-26s",P[p].name.c_str());for(int f=0;f<8;f++)printf("%13.3f",Tu[p][f]/Tu[0][f]);puts("");}
 printf("\nby deck, mean ratio to best\n%-26s","");for(auto&d:decks)printf("%12s",d.name);puts("");int cnt=7*N+R.size();for(size_t p=0;p<P.size();p++){printf("%-26s",P[p].name.c_str());for(int d=0;d<6;d++)printf("%12.3f",byd[p][d]/cnt);puts("");}}
}
