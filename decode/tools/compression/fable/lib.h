// Throwaway study library (Fable advice run). Not project code.
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
// Captures folder: $MARVIN_CAPTURES, else decode/captures relative to decode/tools/compression/fable.
static const char *capdir(void){ const char *e=getenv("MARVIN_CAPTURES"); return e? e : "../../../captures"; }
static int N, W, S0;
static uint8_t *X;
static inline int wrap(int d){ return ((d+128)&255)-128; }
static inline int zz(int s){ return s>=0? 2*s : -2*s-1; }
static inline int clip8(int v){ return v<0?0:(v>255?255:v); }
static inline int iabs(int v){ return v<0?-v:v; }

static uint8_t *load_lane(const char *rel, double frac, int off, int n){
  char path[1024]; snprintf(path,sizeof path,"%s/%s",capdir(),rel);
  FILE *f=fopen(path,"rb"); if(!f){perror(path);exit(1);}
  fseeko(f,0,SEEK_END); off_t sz=ftello(f); off_t o=((off_t)(sz*frac))&~(off_t)1;
  uint8_t *b=malloc(2*(size_t)n); fseeko(f,o,SEEK_SET);
  if(fread(b,1,2*(size_t)n,f)!=2*(size_t)n){fprintf(stderr,"short read\n");exit(1);} fclose(f);
  uint8_t *x=malloc(n); for(int i=0;i<n;i++) x[i]=b[2*i+off]; free(b); return x;
}
// residual from int prediction
static void resid(const int *p, int *e){ for(int i=0;i<N;i++) e[i]= i<S0?0:wrap(X[i]-clip8(p[i])); }
static double H0(const int *e){ double c[256]={0}; for(int i=S0;i<N;i++) c[e[i]&255]++; double h=0,t=N-S0;
  for(int i=0;i<256;i++) if(c[i]>0) h-=c[i]/t*log2(c[i]/t); return h; }
// the caller's coder: k from moving mean of zigzag over previous win samples
static double rice_mm(const int *e, int win, int cap, double *percost){
  double bits=0; int sum=8*win; int *ring=malloc(win*sizeof(int)); for(int i=0;i<win;i++) ring[i]=8; int rp=0;
  for(int i=S0;i<N;i++){ int z=zz(e[i]); int m=sum/win; int k=0; while((2<<k)<=m && k<7) k++;
    int q=z>>k; int b= q>=cap? cap+1+8 : q+1+k; bits+=b; if(percost) percost[i]=b;
    sum+=z-ring[rp]; ring[rp]=z; rp=(rp+1)%win; }
  free(ring); return bits/(N-S0); }
// exponential-decay version (hardware friendlier): A += z - A>>sh
static double rice_exp(const int *e, int sh, int cap){
  double bits=0; int A=8<<sh;
  for(int i=S0;i<N;i++){ int z=zz(e[i]); int m=A>>sh; int k=0; while((2<<k)<=m && k<7) k++;
    int q=z>>k; bits+= q>=cap? cap+1+8 : q+1+k; A+=z-(A>>sh);} return bits/(N-S0); }
// energy context from past residuals (and optionally the line above): 0..15
static void energy_ctx(const int *e, uint8_t *ctx, int above){
  for(int i=0;i<N;i++){ if(i<S0){ctx[i]=0;continue;}
    int D=2*iabs(e[i-1])+iabs(e[i-2])+iabs(e[i-3])+iabs(e[i-4]);
    if(above) D+= iabs(e[i-W])+iabs(e[i-W+1])+iabs(e[i-W-1]);
    int q=(int)floor(2*log2(D+1.0)); ctx[i]= q>15?15:q; } }
// ideal adaptive multi-symbol coder cost with contexts (what an adaptive arithmetic coder would get)
static double ideal_ctx(const int *e, const uint8_t *ctx, int nctx){
  uint32_t *cnt=malloc((size_t)nctx*257*4); for(int c=0;c<nctx;c++){ for(int s=0;s<256;s++) cnt[c*257+s]=1; cnt[c*257+256]=256; }
  double bits=0; for(int i=S0;i<N;i++){ uint32_t *t=cnt+(ctx?ctx[i]:0)*257; int s=e[i]&255;
    bits-=log2((double)t[s]/t[256]); t[s]+=32; t[256]+=32;
    if(t[256]>(1u<<16)){ uint32_t tot=0; for(int j=0;j<256;j++){ t[j]=(t[j]+1)>>1; tot+=t[j]; } t[256]=tot; } }
  free(cnt); return bits/(N-S0); }
// LOCO-I style per-context Golomb with optional bias cancellation. p in, writes final residuals to eo
static double rice_loco(const int *p, const uint8_t *ctx, int nctx, int bias, int cap, int *eo){
  int *A=malloc(nctx*4*sizeof(int)),*Nn=A+nctx,*B=Nn+nctx,*C=B+nctx;
  for(int c=0;c<nctx;c++){A[c]=4;Nn[c]=1;B[c]=0;C[c]=0;}
  double bits=0; for(int i=S0;i<N;i++){ int c=ctx?ctx[i]:0; int pc=clip8(p[i]+(bias?C[c]:0)); int e=wrap(X[i]-pc);
    int k=0; while((Nn[c]<<k)<A[c] && k<7) k++; int z=zz(e); int q=z>>k; bits+= q>=cap? cap+1+8 : q+1+k; if(eo) eo[i]=e;
    B[c]+=e; A[c]+=iabs(e); if(Nn[c]==64){A[c]>>=1;B[c]>>=1;Nn[c]>>=1;} Nn[c]++;
    if(B[c]<=-Nn[c]){C[c]--;B[c]+=Nn[c]; if(B[c]<=-Nn[c]) B[c]=-Nn[c]+1;} else if(B[c]>0){C[c]++;B[c]-=Nn[c]; if(B[c]>0) B[c]=0;} }
  free(A); return bits/(N-S0); }
// ---------- linear (AR + MA/error feedback) predictors, optionally per class ----------
#define MAXT 80
typedef struct { int nx, xl[MAXT]; int ne, el[16]; int ref; /*0:128 1:x[n-1]*/ double w[8][MAXT+16]; int ncls; } Lin;
static int solve(double *A, double *b, int n){ // gaussian elimination, A n*n
  for(int i=0;i<n;i++){ int pv=i; for(int r=i+1;r<n;r++) if(fabs(A[r*n+i])>fabs(A[pv*n+i])) pv=r;
    if(fabs(A[pv*n+i])<1e-9){ A[i*n+i]+=1e-6; pv=i; }
    if(pv!=i){ for(int c=0;c<n;c++){double t=A[i*n+c];A[i*n+c]=A[pv*n+c];A[pv*n+c]=t;} double t=b[i];b[i]=b[pv];b[pv]=t; }
    for(int r=i+1;r<n;r++){ double f=A[r*n+i]/A[i*n+i]; if(f==0) continue; for(int c=i;c<n;c++) A[r*n+c]-=f*A[i*n+c]; b[r]-=f*b[i]; } }
  for(int i=n-1;i>=0;i--){ double s=b[i]; for(int c=i+1;c<n;c++) s-=A[i*n+c]*b[c]; b[i]=s/A[i*n+i]; } return 0; }
// fit using residual estimates E (int) for MA terms; rows s0..s0+nfit
static void lin_fit(Lin *L, const uint8_t *x, const int *E, const uint8_t *cls, int s0, int nfit){
  int nt=L->nx+L->ne; double *A=calloc((size_t)nt*nt,8), *b=calloc(nt,8), f[MAXT+16];
  for(int c=0;c<(L->ncls?L->ncls:1);c++){ memset(A,0,(size_t)nt*nt*8); memset(b,0,nt*8);
    for(int n=s0;n<s0+nfit;n++){ if(cls && cls[n]!=c) continue; int ref=L->ref? x[n-1]:128;
      for(int i=0;i<L->nx;i++) f[i]=x[n-L->xl[i]]-ref; for(int j=0;j<L->ne;j++) f[L->nx+j]=E[n-L->el[j]];
      double y=x[n]-ref; for(int i=0;i<nt;i++){ b[i]+=f[i]*y; for(int j=i;j<nt;j++) A[i*nt+j]+=f[i]*f[j]; } }
    for(int i=0;i<nt;i++){ for(int j=0;j<i;j++) A[i*nt+j]=A[j*nt+i]; A[i*nt+i]+=1e-3; }
    solve(A,b,nt); memcpy(L->w[c],b,nt*8); }
  free(A); free(b); }
// run recursively with integer error feedback; p out (int), E out (int unwrapped error)
static void lin_run(const Lin *L, const uint8_t *x, const uint8_t *cls, int n0, int n1, int *p, int *E, double *pf){
  for(int n=n0;n<n1;n++){ int ref=L->ref? x[n-1]:128; const double *w=L->w[cls?cls[n]:0]; double s=0;
    for(int i=0;i<L->nx;i++) s+=w[i]*(x[n-L->xl[i]]-ref); for(int j=0;j<L->ne;j++) s+=w[L->nx+j]*E[n-L->el[j]];
    if(pf) pf[n]=s+ref; int pi=clip8((int)floor(s+ref+0.5)); p[n]=pi; E[n]=x[n]-pi; } }
static void lin_quant(Lin *L, int sh){ int nt=L->nx+L->ne; for(int c=0;c<(L->ncls?L->ncls:1);c++) for(int i=0;i<nt;i++) L->w[c][i]=floor(L->w[c][i]*(1<<sh)+0.5)/(1<<sh); }
// fit AR(+MA) with Hannan-Rissanen iterations; returns predictions for whole lane
static void lin_train(Lin *L, const uint8_t *x, int n, const uint8_t *cls, int s0, int nfit, int iters, int *p, int *E){
  if(L->ne==0){ lin_fit(L,x,E,cls,s0,nfit); lin_run(L,x,cls,s0,n,p,E,NULL); return; }
  Lin L0={0}; L0.ref=L->ref; L0.nx=24; for(int i=0;i<24;i++) L0.xl[i]=i+1; if(L->ref){ L0.nx=23; for(int i=0;i<23;i++) L0.xl[i]=i+2; }
  memset(E,0,n*sizeof(int)); lin_fit(&L0,x,E,NULL,s0,nfit); lin_run(&L0,x,NULL,s0,n,p,E,NULL);
  for(int it=0;it<iters;it++){ lin_fit(L,x,E,cls,s0,nfit); lin_run(L,x,cls,s0,n,p,E,NULL); } }
// ---------- NLMS ----------
static void nlms(const uint8_t *x, int n, int s0, const int *lags, int nl, int ref, double mu, double *pf){
  double *w=calloc(nl,8), *f=malloc(nl*8);
  for(int i=s0;i<n;i++){ int r=ref? x[i-1]:128; double s=0,en=1e-3*nl+1; for(int j=0;j<nl;j++){ f[j]=x[i-lags[j]]-r; s+=w[j]*f[j]; en+=f[j]*f[j]; }
    pf[i]=s+r; double err=x[i]-pf[i]; double g=mu*err/en; for(int j=0;j<nl;j++) w[j]+=g*f[j]; }
  free(w); free(f); }
// stage 2 on residual of base prediction
static void nlms_res(const uint8_t *x, int n, int s0, const double *base, int M, double mu, double *pf){
  double *w=calloc(M,8); double *r=calloc(n,8);
  for(int i=s0;i<n;i++){ double s=0,en=1.0*M*0.25+1; if(i-M>=s0) for(int j=0;j<M;j++){ double v=r[i-1-j]; s+=w[j]*v; en+=v*v; }
    pf[i]=base[i]+s; double err=x[i]-pf[i]; r[i]=x[i]-base[i]; double g=mu*err/en; if(i-M>=s0) for(int j=0;j<M;j++) w[j]+=g*r[i-1-j]; }
  free(w); free(r); }
static void f2i(const double *pf, int *p){ for(int i=0;i<N;i++) p[i]= i<S0?0:clip8((int)floor(pf[i]+0.5)); }
// blend/switch K predictions by recent error. mode 0 = switch to min, 1 = inverse-square weights
static void blend(int K, double **pk, int mode, int sh, double *out){
  double E[8]; for(int k=0;k<K;k++) E[k]=4;
  for(int i=S0;i<N;i++){ double o=0;
    if(mode==0){ int b=0; for(int k=1;k<K;k++) if(E[k]<E[b]) b=k; o=pk[b][i]; }
    else { double ws=0; for(int k=0;k<K;k++){ double w=1.0/(E[k]*E[k]+1e-3); ws+=w; o+=w*pk[k][i]; } o/=ws; }
    out[i]=o; for(int k=0;k<K;k++){ double a=fabs(X[i]-pk[k][i]); E[k]+= (a-E[k])/(1<<sh); } } }
static int *E_, *P_; static uint8_t *CTX_;
static void rep(const char *lab, const int *p){
  resid(p,E_); double h=H0(E_), r=rice_mm(E_,32,24,NULL); energy_ctx(E_,CTX_,0); double id=ideal_ctx(E_,CTX_,16);
  energy_ctx(E_,CTX_,1); double id2=ideal_ctx(E_,CTX_,16);
  printf("  %-46s H0 %.3f  Rice %.3f  idealAC(e-ctx) %.3f  (+above-ctx %.3f)\n",lab,h,r,id,id2); fflush(stdout); }
