#include "lib.h"
typedef struct { const char *name,*path; double frac; int off, W, lines, kind; } Src; // kind 0=Y 1=C 2=comp
static Src srcs[]={
 {"VHS vhs.u8 Y","marvin-rawcap-vhs-test/vhs.u8",0.5,1,864,625,0},
 {"VHS vhs.u8 C","marvin-rawcap-vhs-test/vhs.u8",0.5,0,864,625,1},
 {"bars worn Y","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.40,1,864,625,0},
 {"bars worn C","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.40,0,864,625,1},
 {"bars good Y","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.90,1,864,625,0},
 {"bars good C","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.90,0,864,625,1},
 {"blank tape Y","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.10,1,864,625,0},
 {"blank tape C","colorbars-pal-locked/sv-pal-bars-gain-3db.u8",0.10,0,864,625,1},
 {"DVD Y","marvin-rawcap-vhs-test/dvd-sv1.u8",0.5,1,864,625,0},
 {"DVD C","marvin-rawcap-vhs-test/dvd-sv1.u8",0.5,0,864,625,1},
 {"NTSC tape Y","marvin-rawcap-vhs-test/sv-ntsc-tape-locked-gain-3db.u8",0.5,0,858,525,0},
 {"NTSC tape C","marvin-rawcap-vhs-test/sv-ntsc-tape-locked-gain-3db.u8",0.5,1,858,525,1},
 {"composite","marvin-rawcap-vhs-test/comp-locked.u8",0.5,0,864,625,2},
};
static void setlags(Lin *L,int ref,int nh,int nab,int ne){ memset(L,0,sizeof *L); L->ref=ref; int k=0;
  for(int i=(ref?2:1);i<=nh;i++) L->xl[k++]=i; for(int j=-(nab/2);j<=nab/2 && nab;j++) L->xl[k++]=W-j; L->nx=k; L->ne=ne; for(int j=0;j<ne;j++) L->el[j]=j+1; }
int main(int argc,char**argv){
  int only=argc>1?atoi(argv[1]):-1;
  for(int si=0;si<(int)(sizeof srcs/sizeof srcs[0]);si++){ if(only>=0&&si!=only) continue; Src *s=&srcs[si];
    W=s->W; N=W*s->lines*2; S0=2*W+64; X=load_lane(s->path,s->frac,s->off,N);
    E_=calloc(N,4); P_=calloc(N,4); CTX_=calloc(N,1); int *p=P_; int *E=calloc(N,4); double *pf=calloc(N,8),*pf2=calloc(N,8),*pf3=calloc(N,8);
    printf("\n== %s\n",s->name); int nfit=400000; char lab[128]; Lin L;
    for(int i=S0;i<N;i++) p[i]=X[i-1]; rep("left",p);
    for(int i=S0;i<N;i++){ int a=X[i-1],b=X[i-W],c=X[i-W-1]; int mx=a>b?a:b,mn=a<b?a:b; p[i]= c>=mx?mn:(c<=mn?mx:a+b-c);} rep("MED",p);
    int ref= s->kind==0;
    int hs[]={4,8,16,32};
    for(int h=0;h<4;h++){ setlags(&L,ref,hs[h],0,0); lin_train(&L,X,N,NULL,S0,nfit,0,p,E); sprintf(lab,"LS %d horiz",hs[h]); rep(lab,p); }
    setlags(&L,ref,4,3,0); lin_train(&L,X,N,NULL,S0,nfit,0,p,E); rep("LS 4h + 3 above",p);
    setlags(&L,ref,8,7,0); lin_train(&L,X,N,NULL,S0,nfit,0,p,E); rep("LS 8h + 7 above",p);
    setlags(&L,ref,16,7,0); lin_train(&L,X,N,NULL,S0,nfit,0,p,E); rep("LS 16h + 7 above",p);
    // ARMA (error feedback)
    int cfg[][3]={{1,0,1},{1,0,2},{2,0,1},{2,0,2},{4,0,2},{4,0,4},{4,3,2},{4,3,4},{8,7,4}};
    for(int c=0;c<9;c++){ int nh=cfg[c][0]; if(ref&&nh==1){} setlags(&L,ref,nh,cfg[c][1],cfg[c][2]);
      if(L.nx+L.ne==0) continue; lin_train(&L,X,N,NULL,S0,nfit,3,p,E);
      sprintf(lab,"ARMA %dh+%dab, MA %d",nh,cfg[c][1],cfg[c][2]); rep(lab,p);
      if(c==0||c==3||c==6){ printf("      w:"); for(int i=0;i<L.nx+L.ne;i++) printf(" %.3f",L.w[0][i]); printf("\n"); } }
    // NLMS upper bounds
    int lags[80]; int nl=0; for(int i=(ref?2:1);i<=16;i++) lags[nl++]=i;
    double mus[]={0.002,0.005,0.02};
    for(int m=0;m<3;m++){ nlms(X,N,S0,lags,nl,ref,mus[m],pf); f2i(pf,p); sprintf(lab,"NLMS 16 horiz mu=%.3f",mus[m]); rep(lab,p); }
    nl=0; for(int i=(ref?2:1);i<=32;i++) lags[nl++]=i; nlms(X,N,S0,lags,nl,ref,0.005,pf); f2i(pf,p); rep("NLMS 32 horiz mu=.005",p);
    nl=0; for(int i=(ref?2:1);i<=8;i++) lags[nl++]=i; for(int j=-3;j<=3;j++) lags[nl++]=W-j;
    nlms(X,N,S0,lags,nl,ref,0.005,pf); f2i(pf,p); rep("NLMS 8h+7 above mu=.005",p);
    // cascade: LS 16h+7ab (float) -> NLMS 32 on residual ; and blends
    setlags(&L,ref,16,7,0); lin_fit(&L,X,E,NULL,S0,nfit); lin_run(&L,X,NULL,S0,N,p,E,pf2);
    nlms_res(X,N,S0,pf2,32,0.002,pf3); f2i(pf3,p); rep("LS16h+7ab -> NLMS32 on residual",p);
    nlms_res(X,N,S0,pf2,256,0.002,pf3); f2i(pf3,p); rep("LS16h+7ab -> NLMS256 on residual",p);
    double *pk[3]={pf,pf2,pf3}; blend(3,pk,1,4,pf3); f2i(pf3,p); rep("blend(NLMS2D, LS2D, cascade) inv-sq err",p);
    free(X);free(E_);free(P_);free(CTX_);free(E);free(pf);free(pf2);free(pf3);
  } return 0; }
