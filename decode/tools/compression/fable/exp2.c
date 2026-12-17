#include "lib.h"
typedef struct { const char *name,*path; double frac; int off, W, lines, kind; } Src;
static Src tests[]={
 {"VHS vhs.u8 Y","marvin-rawcap-vhs-test/vhs.u8",0.5,1,864,625,0},
 {"bars worn Y","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.40,1,864,625,0},
 {"bars good Y","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.90,1,864,625,0},
 {"blank tape Y","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.10,1,864,625,0},
 {"DVD Y","marvin-rawcap-vhs-test/dvd-sv1.u8",0.5,1,864,625,0},
 {"NTSC tape Y","marvin-rawcap-vhs-test/sv-ntsc-tape-locked-gain-3db.u8",0.5,0,858,525,0},
 {"badtape Y","bad-pal-tape-locked/sv-pal-badtape-locked-gain-3db.u8",0.5,1,864,625,0},
 {"VHS vhs.u8 C","marvin-rawcap-vhs-test/vhs.u8",0.5,0,864,625,1},
 {"bars worn C","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.40,0,864,625,1},
 {"bars good C","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.90,0,864,625,1},
 {"blank tape C","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.10,0,864,625,1},
 {"DVD C","marvin-rawcap-vhs-test/dvd-sv1.u8",0.5,0,864,625,1},
 {"NTSC tape C","marvin-rawcap-vhs-test/sv-ntsc-tape-locked-gain-3db.u8",0.5,1,858,525,1},
 {"badtape C","bad-pal-tape-locked/sv-pal-badtape-locked-gain-3db.u8",0.5,0,864,625,1},
 {"composite","marvin-rawcap-vhs-test/comp-locked.u8",0.5,0,864,625,2},
};
static Src trainY[]={ {"","marvin-rawcap-vhs-test/vhs.u8",0.25,1,864,625,0},{"","marvin-rawcap-vhs-test/vhs.u8",0.8,1,864,625,0},
 {"","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.47,1,864,625,0},{"","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.8,1,864,625,0},
 {"","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.65,1,864,625,0},{"","marvin-rawcap-vhs-test/dvd-sv1.u8",0.2,1,864,625,0}};
static Src trainCm[]={ {"","marvin-rawcap-vhs-test/comp-locked.u8",0.2,0,864,625,2},{"","marvin-rawcap-vhs-test/comp-locked.u8",0.8,0,864,625,2},{"","marvin-rawcap-vhs-test/comp-freerun.u8",0.6,0,864,625,2}};
#define NTR 540000
static uint8_t *pool(Src *t,int k,int coff,int *n){ uint8_t *b=malloc((size_t)k*NTR); for(int i=0;i<k;i++){ uint8_t *x=load_lane(t[i].path,t[i].frac,coff? 1-t[i].off: t[i].off,NTR); memcpy(b+(size_t)i*NTR,x,NTR); free(x);} *n=k*NTR; return b; }
static void setlags(Lin *L,int ref,int nh,int nab,int ne,int w){ memset(L,0,sizeof *L); L->ref=ref; int k=0;
  for(int i=(ref?2:1);i<=nh;i++) L->xl[k++]=i; for(int j=-(nab/2);j<=nab/2 && nab;j++) L->xl[k++]=w-j; L->nx=k; L->ne=ne; for(int j=0;j<ne;j++) L->el[j]=j+1; }
static void relag(Lin *L,int wfrom,int wto){ for(int i=0;i<L->nx;i++) if(L->xl[i]>wfrom/2) L->xl[i]+=wto-wfrom; }
// activity class for luma (4 classes) and chroma amplitude class
static int thrY[3]={8,13,24}, thrC[3]={3,8,24};
static void clsY(const uint8_t *x,int n,int w,uint8_t *c){ for(int i=0;i<n;i++){ if(i<w+4){c[i]=0;continue;} int a=iabs(x[i-1]-x[i-2])+iabs(x[i-2]-x[i-3])+iabs(x[i-w]-x[i-w+1])+iabs(x[i-w]-x[i-w-1]); c[i]= a<thrY[0]?0:a<thrY[1]?1:a<thrY[2]?2:3; } }
static void clsY1(const uint8_t *x,int n,int w,uint8_t *c){ for(int i=0;i<n;i++){ if(i<w+4){c[i]=0;continue;} int a=iabs(x[i-1]-x[i-2])+iabs(x[i-2]-x[i-3])+iabs(x[i-3]-x[i-4]); c[i]= a<6?0:a<10?1:a<18?2:3; } }
static void clsC(const uint8_t *x,int n,int w,uint8_t *c){ for(int i=0;i<n;i++){ if(i<w+4){c[i]=0;continue;} int a=iabs(x[i-1]-128)+iabs(x[i-2]-128)+iabs(x[i-3]-128); c[i]= a<thrC[0]?0:a<thrC[1]?1:a<thrC[2]?2:3; } }
static uint8_t *KC;
static void kctx(const int *e){ int win=32,sum=8*win,ring[32],rp=0; for(int i=0;i<32;i++) ring[i]=8; for(int i=0;i<N;i++){ if(i<S0){KC[i]=0;continue;} int m=sum/win,k=0; while((2<<k)<=m&&k<7) k++; KC[i]=k; int z=zz(e[i]); sum+=z-ring[rp]; ring[rp]=z; rp=(rp+1)%win; } }
static void rep2(const char *lab,const int *p){
  resid(p,E_); double h=H0(E_); double r=rice_mm(E_,32,24,NULL), r8=rice_mm(E_,32,8,NULL), rw8=rice_mm(E_,8,24,NULL), rw16=rice_mm(E_,16,24,NULL), rx=rice_exp(E_,4,24);
  double lb=rice_loco(p,NULL,1,1,24,NULL); energy_ctx(E_,CTX_,0); double lc=rice_loco(p,CTX_,16,1,24,NULL);
  kctx(E_); double ik=ideal_ctx(E_,KC,8); double id=ideal_ctx(E_,CTX_,16);
  printf("  %-34s H0 %.3f | Rice %.3f cap8 %.3f w8 %.3f w16 %.3f exp4 %.3f | LOCO+bias %.3f ctx16 %.3f | AC k-ctx %.3f e-ctx %.3f\n",lab,h,r,r8,rw8,rw16,rx,lb,lc,ik,id); fflush(stdout); }
static void pw(const char *n,Lin *L){ printf("    %s:",n); for(int c=0;c<(L->ncls?L->ncls:1);c++){ for(int i=0;i<L->nx+L->ne;i++) printf(" %.3f",L->w[c][i]); printf(c+1<(L->ncls?L->ncls:1)?" |":"\n"); } }
int main(int argc,char**argv){
  int only=argc>1?atoi(argv[1]):-1; int nt; 
  uint8_t *TY=pool(trainY,6,0,&nt), *TC=pool(trainY,6,1,&nt); int ntm; uint8_t *TM=pool(trainCm,3,0,&ntm);
  int *tp=calloc(nt,4),*tE=calloc(nt,4); uint8_t *tcl=calloc(nt,1);
  Lin Y43,Y23,Y43c,Y4,Y4c,Y87, C4,C2,C8,C4c,C16, M8,M87,M43,M167;
  int s0=2*864+64;
  setlags(&Y43,1,4,3,0,864); lin_train(&Y43,TY,nt,NULL,s0,nt-s0,0,tp,tE);
  setlags(&Y23,1,2,3,0,864); lin_train(&Y23,TY,nt,NULL,s0,nt-s0,0,tp,tE);
  setlags(&Y87,1,8,7,0,864); lin_train(&Y87,TY,nt,NULL,s0,nt-s0,0,tp,tE);
  setlags(&Y4,1,4,0,0,864); lin_train(&Y4,TY,nt,NULL,s0,nt-s0,0,tp,tE);
  clsY(TY,nt,864,tcl); setlags(&Y43c,1,4,3,0,864); Y43c.ncls=4; lin_train(&Y43c,TY,nt,tcl,s0,nt-s0,0,tp,tE);
  clsY1(TY,nt,864,tcl); setlags(&Y4c,1,4,0,0,864); Y4c.ncls=4; lin_train(&Y4c,TY,nt,tcl,s0,nt-s0,0,tp,tE);
  setlags(&C4,0,4,0,0,864); lin_train(&C4,TC,nt,NULL,s0,nt-s0,0,tp,tE);
  setlags(&C2,0,2,0,0,864); lin_train(&C2,TC,nt,NULL,s0,nt-s0,0,tp,tE);
  setlags(&C8,0,8,0,0,864); lin_train(&C8,TC,nt,NULL,s0,nt-s0,0,tp,tE);
  setlags(&C16,0,16,0,0,864); lin_train(&C16,TC,nt,NULL,s0,nt-s0,0,tp,tE);
  clsC(TC,nt,864,tcl); setlags(&C4c,0,4,0,0,864); C4c.ncls=4; lin_train(&C4c,TC,nt,tcl,s0,nt-s0,0,tp,tE);
  int *mp=calloc(ntm,4),*mE=calloc(ntm,4);
  setlags(&M8,1,8,0,0,864); lin_train(&M8,TM,ntm,NULL,s0,ntm-s0,0,mp,mE);
  setlags(&M87,1,8,7,0,864); lin_train(&M87,TM,ntm,NULL,s0,ntm-s0,0,mp,mE);
  setlags(&M167,1,16,7,0,864); lin_train(&M167,TM,ntm,NULL,s0,ntm-s0,0,mp,mE);
  setlags(&M43,1,4,3,0,864); lin_train(&M43,TM,ntm,NULL,s0,ntm-s0,0,mp,mE);
  if(only<0){ pw("Y 4h+3ab (lags 2,3,4,W+1,W,W-1; ref x1)",&Y43); pw("Y 2h+3ab",&Y23); pw("Y 4h",&Y4); pw("Y43 classes",&Y43c); pw("C4",&C4); pw("C2",&C2); pw("C8",&C8); pw("C4 classes",&C4c); pw("M8",&M8); pw("M87",&M87); }
  for(int si=0;si<(int)(sizeof tests/sizeof tests[0]);si++){ if(only>=0&&si!=only) continue; Src *s=&tests[si];
    W=s->W; N=W*s->lines*2; S0=2*W+64; X=load_lane(s->path,s->frac,s->off,N);
    E_=calloc(N,4); P_=calloc(N,4); CTX_=calloc(N,1); KC=calloc(N,1); int *p=P_; int *E=calloc(N,4); uint8_t *cl=calloc(N,1);
    double *pf=calloc(N,8),*pf2=calloc(N,8),*pf3=calloc(N,8),*pf4=calloc(N,8);
    printf("\n== %s\n",s->name); Lin L;
    if(s->kind==0){
      for(int i=S0;i<N;i++){ int a=X[i-1],b=X[i-W],c=X[i-W-1]; int mx=a>b?a:b,mn=a<b?a:b; p[i]= c>=mx?mn:(c<=mn?mx:a+b-c); pf[i]=p[i]; } rep2("MED",p);
      L=Y43; relag(&L,864,W); lin_run(&L,X,NULL,S0,N,p,E,pf2); rep2("U-LS 4h+3ab float",p);
      lin_quant(&L,4); lin_run(&L,X,NULL,S0,N,p,E,pf2); rep2("U-LS 4h+3ab /16",p);
      L=Y43; relag(&L,864,W); lin_quant(&L,3); lin_run(&L,X,NULL,S0,N,p,E,pf3); rep2("U-LS 4h+3ab /8",p);
      L=Y23; relag(&L,864,W); lin_quant(&L,4); lin_run(&L,X,NULL,S0,N,p,E,pf3); rep2("U-LS 2h+3ab /16",p);
      L=Y87; relag(&L,864,W); lin_run(&L,X,NULL,S0,N,p,E,pf3); rep2("U-LS 8h+7ab float",p);
      clsY(X,N,W,cl); L=Y43c; relag(&L,864,W); lin_quant(&L,4); lin_run(&L,X,cl,S0,N,p,E,pf3); rep2("U-LS 4h+3ab 4-class /16",p);
      double *pk[3]={pf,pf2,pf3};
      blend(2,pk,0,3,pf4); f2i(pf4,p); rep2("switch(MED, LS/16) decay 1/8",p);
      blend(2,pk,0,5,pf4); f2i(pf4,p); rep2("switch(MED, LS/16) decay 1/32",p);
      blend(2,pk,1,4,pf4); f2i(pf4,p); rep2("blend(MED, LS/16) inv-sq",p);
      blend(3,pk,1,4,pf4); f2i(pf4,p); rep2("blend(MED, LS/16, LS-class)",p);
      for(int i=S0;i<N;i++) p[i]=(int)floor((pf[i]+pf2[i])/2+0.5); rep2("avg(MED, LS/16)",p);
      // 1-D (no line buffer)
      for(int i=S0;i<N;i++) p[i]=X[i-1]; rep2("1D left",p);
      L=Y4; lin_quant(&L,4); lin_run(&L,X,NULL,S0,N,p,E,pf3); rep2("1D U-LS 4h /16",p);
      clsY1(X,N,W,cl); L=Y4c; lin_quant(&L,4); lin_run(&L,X,cl,S0,N,p,E,pf3); rep2("1D U-LS 4h 4-class /16",p);
    } else if(s->kind==1){
      L=C4; lin_run(&L,X,NULL,S0,N,p,E,pf); rep2("U-LS4 float",p);
      lin_quant(&L,4); lin_run(&L,X,NULL,S0,N,p,E,pf); rep2("U-LS4 /16",p);
      L=C4; lin_quant(&L,3); lin_run(&L,X,NULL,S0,N,p,E,pf2); rep2("U-LS4 /8",p);
      L=C2; lin_quant(&L,4); lin_run(&L,X,NULL,S0,N,p,E,pf2); rep2("U-LS2 /16",p);
      L=C8; lin_quant(&L,5); lin_run(&L,X,NULL,S0,N,p,E,pf2); rep2("U-LS8 /32",p);
      L=C16; lin_run(&L,X,NULL,S0,N,p,E,pf3); rep2("U-LS16 float",p);
      clsC(X,N,W,cl); L=C4c; lin_quant(&L,4); lin_run(&L,X,cl,S0,N,p,E,pf3); rep2("U-LS4 4-class(amplitude) /16",p);
      for(int i=S0;i<N;i++){ p[i]=128; pf4[i]=128; } rep2("const 128",p);
      double *pk[4]={pf,pf4,pf2,pf3};
      blend(2,pk,0,3,pf3); f2i(pf3,p); rep2("switch(LS4/16, 128) decay 1/8",p);
      blend(3,pk,0,4,pf3); f2i(pf3,p); rep2("switch(LS4, 128, LS8) decay 1/16",p);
      blend(3,pk,1,4,pf3); f2i(pf3,p); rep2("blend(LS4, 128, LS8) inv-sq",p);
    } else {
      L=M43; lin_run(&L,X,NULL,S0,N,p,E,pf); rep2("U-LS 4h+3ab float",p);
      L=M8; lin_run(&L,X,NULL,S0,N,p,E,pf); rep2("U-LS 8h float",p);
      lin_quant(&L,5); lin_run(&L,X,NULL,S0,N,p,E,pf); rep2("U-LS 8h /32",p);
      L=M87; lin_run(&L,X,NULL,S0,N,p,E,pf); rep2("U-LS 8h+7ab float",p);
      lin_quant(&L,5); lin_run(&L,X,NULL,S0,N,p,E,pf); rep2("U-LS 8h+7ab /32",p);
      L=M87; lin_quant(&L,4); lin_run(&L,X,NULL,S0,N,p,E,pf); rep2("U-LS 8h+7ab /16",p);
      L=M167; lin_run(&L,X,NULL,S0,N,p,E,pf); rep2("U-LS 16h+7ab float",p);
    }
    free(X);
  } return 0; }
