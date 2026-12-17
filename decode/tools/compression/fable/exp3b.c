// Luma: activity/energy-classified piecewise-linear predictors with universal integer coefficients
#include "lib.h"
typedef struct { const char *name,*path; double frac; int off, W, lines; } Src;
#define BARS "colorbars-pal-locked/sv-pal-bars-gain-3db.u8"
#define VT "marvin-rawcap-vhs-test/"
static Src tests[]={
 {"VHS vhs.u8",VT"vhs.u8",0.5,1,864,625}, {"bars worn",BARS,0.40,1,864,625}, {"bars good",BARS,0.90,1,864,625},
 {"blank tape",BARS,0.10,1,864,625}, {"DVD",VT"dvd-sv1.u8",0.5,1,864,625},
 {"NTSC tape*",VT"sv-ntsc-tape-locked-gain-3db.u8",0.5,0,858,525}, {"bad tape*","bad-pal-tape-locked/sv-pal-badtape-locked-gain-3db.u8",0.5,0,864,625},
 {"sv-tape-freerun*",VT"sv-tape-freerun.u8",0.7,1,864,625},
};
static Src train[]={ {"",VT"vhs.u8",0.25,1,864,312},{"",VT"vhs.u8",0.8,1,864,312},{"",BARS,0.47,1,864,312},{"",BARS,0.8,1,864,312},{"",BARS,0.65,1,864,312},
  {"",VT"dvd-sv1.u8",0.2,1,864,312},{"",VT"dvd-sv1.u8",0.8,1,864,312}};
#define NTRAIN 7
static inline int med3(int a,int b,int c){ int mx=a>b?a:b,mn=a<b?a:b; return c>=mx?mn:(c<=mn?mx:a+b-c); }
static int nfeat(int set){ return set==0?6: set==1?4: set==2?3: set==3?7: set==4?3: 1; }
static inline void feat(const uint8_t *x,int i,int w,int set,double *f){ int r=x[i-1];
  switch(set){
   case 0: f[0]=x[i-2]-r; f[1]=x[i-3]-r; f[2]=x[i-4]-r; f[3]=x[i-w-1]-r; f[4]=x[i-w]-r; f[5]=x[i-w+1]-r; break;
   case 1: f[0]=x[i-2]-r; f[1]=x[i-w-1]-r; f[2]=x[i-w]-r; f[3]=x[i-w+1]-r; break;
   case 2: f[0]=x[i-2]-r; f[1]=x[i-w-1]-r; f[2]=x[i-w]-r; break;
   case 3: f[0]=x[i-2]-r; f[1]=x[i-3]-r; f[2]=x[i-4]-r; f[3]=x[i-w-1]-r; f[4]=x[i-w]-r; f[5]=x[i-w+1]-r; f[6]=med3(r,x[i-w],x[i-w-1])-r; break;
   case 4: f[0]=x[i-2]-r; f[1]=x[i-3]-r; f[2]=x[i-4]-r; break;   // 1-D, no line buffer
  } }
static int ncls(int m){ return m==0?1: m==1?4: m==2?8: m==3?8: m==4?12: m==5?4: m==6?16: m==7?4: m==8?16:1; }
static inline int q4(int a,int t0,int t1,int t2){ return a<t0?0:a<t1?1:a<t2?2:3; }
static inline int classify(const uint8_t *x,const int *E,int i,int w,int m){
  int a1=iabs(x[i-1]-x[i-2])+iabs(x[i-2]-x[i-3]); int a2=iabs(x[i-w]-x[i-w+1])+iabs(x[i-w]-x[i-w-1]); int a=a1+a2;
  int en=iabs(E[i-1])+iabs(E[i-2])+iabs(E[i-3])+iabs(E[i-4]);
  switch(m){ case 0: return 0; case 1: return q4(a,8,13,24);
   case 2: return a<5?0:a<8?1:a<11?2:a<14?3:a<18?4:a<24?5:a<36?6:7;
   case 3: return q4(a,8,13,24)*2+(en>=10);
   case 4: { int v=iabs(x[i-1]-x[i-w-1]); return q4(a,8,13,24)*3+(v<4?0:v<10?1:2); }
   case 5: return q4(en,5,9,16);
   case 6: return q4(a,8,13,24)*4+q4(en,5,9,16);
   case 7: { int a3=a1+iabs(x[i-3]-x[i-4]); return q4(a3,6,10,18); }  // 1-D activity
   case 8: { int a3=a1+iabs(x[i-3]-x[i-4]); return q4(a3,6,10,18)*4+q4(en,5,9,16); } }
  return 0; }
typedef struct { int set, mode, nf; double w[16][8]; } PL;
static uint8_t *TR[NTRAIN]; static int *TE[NTRAIN]; static int TN[NTRAIN];
static void pl_run(const PL *P,const uint8_t *x,int n,int w,int s0,int *p,int *E,uint8_t *cl){ double f[8];
  for(int i=s0;i<n;i++){ int c=classify(x,E,i,w,P->mode); feat(x,i,w,P->set,f); double s=0; for(int k=0;k<P->nf;k++) s+=P->w[c][k]*f[k];
    int pi=clip8((int)floor(s+x[i-1]+0.5)); if(p) p[i]=pi; E[i]=x[i]-pi; if(cl) cl[i]=c; } }
static void pl_train(PL *P,int sh){ int nf=P->nf=nfeat(P->set), nc=ncls(P->mode); double f[8];
  for(int t=0;t<NTRAIN;t++) for(int i=0;i<TN[t];i++) TE[t][i]= i? TR[t][i]-TR[t][i-1]:0;
  for(int it=0;it<3;it++){ double A[16][64]={{0}}, b[16][8]={{0}};
    for(int t=0;t<NTRAIN;t++){ int w=train[t].W; const uint8_t *x=TR[t]; for(int i=2*w+8;i<TN[t];i++){ int c=classify(x,TE[t],i,w,P->mode); feat(x,i,w,P->set,f); double y=x[i]-x[i-1];
        for(int k=0;k<nf;k++){ b[c][k]+=f[k]*y; for(int j=0;j<nf;j++) A[c][k*nf+j]+=f[k]*f[j]; } } }
    for(int c=0;c<nc;c++){ for(int k=0;k<nf;k++) A[c][k*nf+k]+=1e-3; solve(A[c],b[c],nf); for(int k=0;k<nf;k++) P->w[c][k]= sh? floor(b[c][k]*(1<<sh)+0.5)/(1<<sh): b[c][k]; }
    for(int t=0;t<NTRAIN;t++) pl_run(P,TR[t],TN[t],train[t].W,2*train[t].W+8,NULL,TE[t],NULL);
    if(ncls(P->mode)==1 || P->mode==1||P->mode==2||P->mode==4||P->mode==7) break; } }
// Rice with exponential A per class
static double rice_exp_cls(const int *e,const uint8_t *cl,int nc,int sh,int cap){ int A[16]; for(int c=0;c<16;c++) A[c]=8<<sh; double bits=0;
  for(int i=S0;i<N;i++){ int c=cl[i]; int z=zz(e[i]); int m=A[c]>>sh,k=0; while((2<<k)<=m&&k<7) k++; int q=z>>k; bits+= q>=cap?cap+1+8:q+1+k; A[c]+=z-(A[c]>>sh);} return bits/(N-S0); }
int main(int argc,char **argv){
  for(int t=0;t<NTRAIN;t++){ TN[t]=train[t].W*train[t].lines*2; TR[t]=load_lane(train[t].path,train[t].frac,train[t].off,TN[t]); TE[t]=calloc(TN[t],4); }
  struct { const char *lab; int set,mode,sh; } cfg[]={
    {"LS 4h+3ab, 1 class /16",0,0,4},{"4h+3ab act4 /16",0,1,4},{"4h+3ab act4 float",0,1,0},{"4h+3ab act4 /8",0,1,3},{"4h+3ab act4 /4",0,1,2},{"4h+3ab act4 /2",0,1,1},{"2h+3ab act4 /8",1,1,3},{"2h+3ab act4 /4",1,1,2},{"2h+2ab act4 /4",2,1,2},{"4h+3ab act8 /16",0,2,4},
    {"4h+3ab act4 x en2 /16",0,3,4},{"4h+3ab act4 x vert3 /16",0,4,4},{"4h+3ab en4 /16",0,5,4},{"4h+3ab act4 x en4 /16",0,6,4},{"4h+3ab act4 x en4 /8",0,6,3},
    {"2h+3ab act4 /16",1,1,4},{"2h+3ab act4 x en4 /16",1,6,4},{"2h+2ab act4 x en4 /16",2,6,4},
    {"4h+3ab+MED act4 /16",3,1,4},{"4h+3ab+MED act4 x en4 /16",3,6,4},
    {"1D 4h, 1 class /16",4,0,4},{"1D 4h act4 /16",4,7,4},{"1D 4h act4 x en4 /16",4,8,4},{"1D 4h act4 x en4 /8",4,8,3} };
  int ncfg=sizeof cfg/sizeof cfg[0]; PL P[32];
  for(int c=0;c<ncfg;c++){ P[c].set=cfg[c].set; P[c].mode=cfg[c].mode; pl_train(&P[c],cfg[c].sh); }
  for(int c=0;c<ncfg;c++) if(c==1||c==9||c==18){ printf("weights %s:\n",cfg[c].lab); for(int k=0;k<ncls(P[c].mode);k++){ printf("   c%-2d",k); for(int j=0;j<P[c].nf;j++) printf(" %7.4f",P[c].w[k][j]); printf("\n"); } }
  int nt=sizeof tests/sizeof tests[0];
  printf("\ncolumns per source: Rice(mm32) / Rice exp-decay 1/8 / idealAC e-ctx    (* = tape not in training)\n%-30s","");
  for(int s=0;s<nt;s++) printf("| %-20s",tests[s].name); printf("\n");
  static double res[32][16][3];
  for(int s=0;s<nt;s++){ W=tests[s].W; N=W*tests[s].lines*2; S0=2*W+64; X=load_lane(tests[s].path,tests[s].frac,tests[s].off,N);
    E_=calloc(N,4); P_=calloc(N,4); CTX_=calloc(N,1); int *E=calloc(N,4); uint8_t *cl=calloc(N,1);
    for(int c=0;c<=ncfg;c++){
      if(c==ncfg){ for(int i=S0;i<N;i++) P_[i]=med3(X[i-1],X[i-W],X[i-W-1]); }
      else pl_run(&P[c],X,N,W,S0,P_,E,cl);
      resid(P_,E_); energy_ctx(E_,CTX_,0); res[c][s][0]=rice_mm(E_,32,24,NULL); res[c][s][1]=rice_exp(E_,3,24); res[c][s][2]=ideal_ctx(E_,CTX_,16);
      if(c==8 && argc>1){ printf("%s act4xen4: exp sh2 %.3f sh3 %.3f sh4 %.3f sh5 %.3f | per-class A sh3 %.3f sh4 %.3f sh5 %.3f | cap12 %.3f cap8 %.3f\n",tests[s].name,
         rice_exp(E_,2,24),rice_exp(E_,3,24),rice_exp(E_,4,24),rice_exp(E_,5,24),rice_exp_cls(E_,cl,16,3,24),rice_exp_cls(E_,cl,16,4,24),rice_exp_cls(E_,cl,16,5,24),rice_exp(E_,3,12),rice_exp(E_,3,8)); }
    } free(X); }
  for(int c=0;c<=ncfg;c++){ printf("%-30s",c==ncfg?"MED":cfg[c].lab); for(int s=0;s<nt;s++) printf("| %.3f %.3f %.3f    ",res[c][s][0],res[c][s][1],res[c][s][2]); printf("\n"); }
  return 0; }
