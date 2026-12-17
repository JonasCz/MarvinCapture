// classified piecewise-linear predictors + closed-loop (lossless / near-lossless) lane coder. Throwaway study code.
#include "lib.h"
typedef struct { int kind, single, nf, sh; double w[4][16]; } PL;  // kind 0 luma 4h+3ab, 1 chroma 4h (ref 128), 2 composite 8h+7ab, 3 luma 1-D 4h
static inline int med3(int a,int b,int c){ int mx=a>b?a:b,mn=a<b?a:b; return c>=mx?mn:(c<=mn?mx:a+b-c); }
static inline int q4(int a,int t0,int t1,int t2){ return a<t0?0:a<t1?1:a<t2?2:3; }
static int pl_nf(int kind){ return kind==0?6:kind==1?4:kind==2?14:3; }
static inline int pl_feat(const PL *P,const uint8_t *x,int i,int w,double *f,int *ref){
  if(P->kind==1){ *ref=128; for(int k=0;k<4;k++) f[k]=x[i-1-k]-128; int a=iabs(x[i-1]-128)+iabs(x[i-2]-128)+iabs(x[i-3]-128); return P->single?0:q4(a,3,8,24); }
  int r=x[i-1]; *ref=r;
  if(P->kind==3){ f[0]=x[i-2]-r; f[1]=x[i-3]-r; f[2]=x[i-4]-r; int a=iabs(x[i-1]-x[i-2])+iabs(x[i-2]-x[i-3])+iabs(x[i-3]-x[i-4]); return P->single?0:q4(a,6,10,18); }
  if(P->kind==0){ f[0]=x[i-2]-r; f[1]=x[i-3]-r; f[2]=x[i-4]-r; f[3]=x[i-w-1]-r; f[4]=x[i-w]-r; f[5]=x[i-w+1]-r; }
  else { for(int k=0;k<7;k++) f[k]=x[i-2-k]-r; for(int k=0;k<7;k++) f[7+k]=x[i-w-3+k]-r; }
  int a=iabs(x[i-1]-x[i-2])+iabs(x[i-2]-x[i-3])+iabs(x[i-w]-x[i-w+1])+iabs(x[i-w]-x[i-w-1]); return P->single?0:q4(a,8,13,24); }
static void pl_fit(PL *P,uint8_t **lanes,int *ns,int *ws,int cnt,int sh){ int nf=P->nf=pl_nf(P->kind); P->sh=sh; double f[16]; static double A[4][256],b[4][16]; memset(A,0,sizeof A); memset(b,0,sizeof b);
  for(int t=0;t<cnt;t++){ const uint8_t *x=lanes[t]; int w=ws[t]; for(int i=2*w+8;i<ns[t];i++){ int ref; int c=pl_feat(P,x,i,w,f,&ref); double y=x[i]-ref;
      for(int k=0;k<nf;k++){ b[c][k]+=f[k]*y; for(int j=0;j<nf;j++) A[c][k*nf+j]+=f[k]*f[j]; } } }
  for(int c=0;c<(P->single?1:4);c++){ for(int k=0;k<nf;k++) A[c][k*nf+k]+=1e-3; solve(A[c],b[c],nf); for(int k=0;k<nf;k++) P->w[c][k]= sh? floor(b[c][k]*(1<<sh)+0.5)/(1<<sh): b[c][k]; } }
typedef struct { double rice, riceC, ac, h0, mse, run; int maxerr; } Res;
// pk: 0 MED, 1 PL, 2 switch(MED,PL), 3 left.  near: 0 lossless.  percost optional
static Res code_lane(const PL *P,int pk,int near,int sh,double *percost){
  uint8_t *rec=malloc(N); memcpy(rec,X,N); int d=2*near+1; double f[16]; Res R={0}; int A=8<<sh, Ac[4]={8<<sh,8<<sh,8<<sh,8<<sh}; double Em=4,El=4; double bits=0,bitsC=0,se=0; int cap=24;
  for(int i=S0;i<N;i++){ int pm=med3(rec[i-1],rec[i-W],rec[i-W-1]); int pl=pm, c=0;
    if(pk==3) pm=rec[i-1];
    if(P && pk){ int ref; c=pl_feat(P,rec,i,W,f,&ref); double s=0; for(int k=0;k<P->nf;k++) s+=P->w[c][k]*f[k]; pl=clip8((int)floor(s+ref+0.5)); }
    int p= (pk==0||pk==3)?pm: pk==1?pl: (El<=Em?pl:pm);
    int r=X[i]-p, q, rv;
    if(near){ q= r>=0? (r+near)/d : -((-r+near)/d); rv=clip8(p+q*d); } else { q=wrap(r); rv=X[i]; }
    int er=iabs(rv-X[i]); if(er>R.maxerr) R.maxerr=er; se+=er*er; rec[i]=rv; E_[i]=q;
    Em+=(iabs(rv-pm)-Em)/8; El+=(iabs(rv-pl)-El)/8;
    int z=zz(q); int m=A>>sh,k=0; while((2<<k)<=m&&k<7) k++; int qq=z>>k; int b= qq>=cap?cap+9:qq+1+k; bits+=b; if(percost) percost[i]=b; A+=z-(A>>sh);
    m=Ac[c]>>sh; k=0; while((2<<k)<=m&&k<7) k++; qq=z>>k; bitsC+= qq>=cap?cap+9:qq+1+k; Ac[c]+=z-(Ac[c]>>sh); }
  int n=N-S0; R.rice=bits/n; R.riceC=bitsC/n; R.mse=se/n; R.h0=H0(E_); energy_ctx(E_,CTX_,0); R.ac=ideal_ctx(E_,CTX_,16);
  // run/pair mode for the Rice floor: when the running mean is below 0.5, code pairs (both zero -> 1 bit)
  { int F=8*128; double b2=0; for(int i=S0;i<N;){ int G= F<19?4: F<64?2:1; if(i+G>N) G=1;   // F = mean*128 (fine-grained running mean)
      if(G>1){ int any=0,sum=0; for(int j=0;j<G;j++){ int z=zz(E_[i+j]); any|=z; sum+=z+1; F+=16*z-(F>>3); } b2+= any? 1+sum:1; i+=G; }
      else { int z=zz(E_[i]),m=F>>7,k=0; while((2<<k)<=m&&k<7) k++; int qq=z>>k; b2+= qq>=cap?cap+9:qq+1+k; F+=16*z-(F>>3); i++; } } R.run=b2/n; }
  free(rec); return R; }
