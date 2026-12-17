#include "pl.h"
typedef struct { const char *name,*path; double frac; int off, W, lines, kind; } Src;
#define BARS "colorbars-pal-locked/sv-pal-bars-gain-3db.u8"
#define VT "marvin-rawcap-vhs-test/"
static Src trY[]={ {"",VT"vhs.u8",0.25,1,864,312},{"",VT"vhs.u8",0.8,1,864,312},{"",BARS,0.47,1,864,312},{"",BARS,0.8,1,864,312},{"",BARS,0.65,1,864,312},{"",VT"dvd-sv1.u8",0.2,1,864,312},{"",VT"dvd-sv1.u8",0.8,1,864,312}};
static Src tests[]={ {"VHS vhs.u8",VT"vhs.u8",0.5,1,864,625}, {"bars worn",BARS,0.40,1,864,625}, {"bars good",BARS,0.90,1,864,625},{"DVD",VT"dvd-sv1.u8",0.5,1,864,625} };
static void fit(PL *P,int kind,int single,Src *t,int cnt,int flip,int sh,int dec){ uint8_t *l[8]; int ns[8],ws[8]; for(int i=0;i<cnt;i++){ ns[i]=t[i].W*t[i].lines*2; ws[i]=t[i].W; l[i]=load_lane(t[i].path,t[i].frac,flip?1-t[i].off:t[i].off,ns[i]);
    if(dec){ for(int j=0;j<ns[i]/2;j++) l[i][j]=l[i][2*j]; ns[i]/=2; ws[i]/=2; } }
  memset(P,0,sizeof *P); P->kind=kind; P->single=single; pl_fit(P,l,ns,ws,cnt,sh); for(int i=0;i<cnt;i++) free(l[i]); }
int main(){ PL Y4,C1,C4,Cd; fit(&Y4,0,0,trY,7,0,3,0); fit(&C1,1,1,trY,7,1,4,0); fit(&C4,1,0,trY,7,1,4,0); fit(&Cd,1,1,trY,7,1,4,1);
  for(int si=0;si<4;si++){ Src *s=&tests[si]; W=s->W; N=W*s->lines*2; S0=2*W+64; 
    uint8_t *Yl=load_lane(s->path,s->frac,s->off,N), *Cl=load_lane(s->path,s->frac,1-s->off,N);
    E_=calloc(N,4); P_=calloc(N,4); CTX_=calloc(N,1); double *pc=calloc(N,8); int *EY=calloc(N,4),*EC=calloc(N,4);
    printf("\n==== %s\n",s->name);
    // (a) per-column profile of luma: 27 bins of 32 columns
    X=Yl; Res r=code_lane(&Y4,1,0,3,pc); memcpy(EY,E_,N*4);
    // align columns: find the column with the lowest mean (sync tip)
    static double cm[864],cb[864],cv[864],cd[864]; int cn[864]={0}; memset(cm,0,sizeof cm);memset(cb,0,sizeof cb);memset(cv,0,sizeof cv);memset(cd,0,sizeof cd);
    for(int i=S0;i<N;i++){ int c=i%W; cm[c]+=Yl[i]; cb[c]+=pc[i]; double d=Yl[i]-Yl[i-W]; cd[c]+=d*d; cn[c]++; }
    int c0=0; for(int c=0;c<W;c++){ cm[c]/=cn[c]; cb[c]/=cn[c]; cd[c]=sqrt(cd[c]/cn[c]/2); if(cm[c]<cm[c0]) c0=c; }
    printf("luma per-column profile (4-class LS, Rice), columns rotated so the sync tip minimum is in bin 0; overall %.3f b\n bin: mean level / bits / line-to-line sigma\n",r.rice);
    double tot=0,blank=0; int nb=0;
    for(int b=0;b<27;b++){ double m=0,bb=0,sd=0; for(int j=0;j<32;j++){ int c=(c0-16+b*32+j+W)%W; m+=cm[c]; bb+=cb[c]; sd+=cd[c]; } m/=32; bb/=32; sd/=32;
      printf(" %2d: %5.1f %.2f %.2f%s",b,m,bb,sd,(b%4==3)?"\n":" |"); }
    printf("\n");
    // flat blanking statistics: pick columns whose line-to-line sigma is in the lowest 12% (sync tip / porch interiors)
    { double srt[864]; memcpy(srt,cd,sizeof srt); for(int a=0;a<W;a++) for(int b=a+1;b<W;b++) if(srt[b]<srt[a]){double t=srt[a];srt[a]=srt[b];srt[b]=t;} double thr=srt[W/8];
      double sb=0,ss=0; int k=0; for(int c=0;c<W;c++) if(cd[c]<=thr){ sb+=cb[c]; ss+=cd[c]; k++; } sb/=k; ss/=k;
      printf("quietest %d columns (blanking interiors): noise sigma %.2f codes -> white-Gaussian entropy %.2f b ; coded there %.2f b\n",k,ss,log2(ss*sqrt(2*M_PI*M_E)),sb); }
    // line-wise: vertical blanking lines vs. active lines
    { double lb[1250]; for(int l=0;l<N/W;l++){ lb[l]=0; for(int i=l*W;i<(l+1)*W;i++) lb[l]+= i>=S0?pc[i]:0; lb[l]/=W; } double mn=9,mx=0; for(int l=4;l<N/W;l++){ if(lb[l]<mn)mn=lb[l]; if(lb[l]>mx)mx=lb[l]; } printf("per-line bits: min %.2f max %.2f\n",mn,mx); }
    // (b) cross-channel context
    X=Cl; Res rc=code_lane(&C1,1,0,3,NULL); memcpy(EC,E_,N*4);
    { uint8_t *cx=calloc(N,1),*c2=calloc(N,1); energy_ctx(EC,cx,0); for(int i=S0;i<N;i++){ int a=iabs(Yl[i]-Yl[i-1])+iabs(Yl[i-1]-Yl[i-2]); c2[i]=cx[i]*4+q4(a,4,10,24); }
      double a0=ideal_ctx(EC,cx,16), a1=ideal_ctx(EC,c2,64);
      for(int i=S0;i<N;i++){ c2[i]=cx[i]*4+q4(iabs(EY[i]),2,5,12); } double a2=ideal_ctx(EC,c2,64);
      energy_ctx(EY,cx,0); double b0=ideal_ctx(EY,cx,16); for(int i=S0;i<N;i++){ int a=iabs(Cl[i-1]-128)+iabs(Cl[i-2]-128)+iabs(Cl[i-3]-128); c2[i]=cx[i]*4+q4(a,3,8,24); } double b1=ideal_ctx(EY,c2,64);
      printf("cross-channel: C idealAC %.3f -> with Y-activity ctx %.3f, with |Y residual| ctx %.3f ;  Y idealAC %.3f -> with C-amplitude ctx %.3f\n",a0,a1,a2,b0,b1);
      // linear cross terms: correlation of C residual with Y residual / Y gradient
      double sxy=0,sxx=0,syy=0,sxg=0,sgg=0; for(int i=S0;i<N;i++){ double g=Yl[i]-Yl[i-1]; sxy+=EC[i]*(double)EY[i]; sxx+=EC[i]*(double)EC[i]; syy+=EY[i]*(double)EY[i]; sxg+=EC[i]*g; sgg+=g*g; }
      printf("   corr(C resid, Y resid) %.3f  corr(C resid, Y gradient) %.3f\n",sxy/sqrt(sxx*syy),sxg/sqrt(sxx*sgg)); free(cx); free(c2); }
    // (c) chroma resonator with error feedback (sinusoid + white noise model), grid
    printf("chroma: LS4 1-class Rice %.3f ; resonator+error feedback p = c*x1 - x2 - c*r*e1 + r^2*e2 :\n  ",rc.rice);
    { double cs[]={-0.9455,-0.875,-1.0}; double rs[]={0,0.5,0.75,0.875,0.9375};
      for(int a=0;a<3;a++) for(int b=0;b<5;b++){ double c=cs[a],rr=rs[b]; int e1=0,e2=0; for(int i=S0;i<N;i++){ double pp=c*(Cl[i-1]-128)-(Cl[i-2]-128)-c*rr*e1+rr*rr*e2; int pi=clip8((int)floor(pp+128.5)); P_[i]=pi; e2=e1; e1=Cl[i]-pi; }
        resid(P_,E_); printf("c=%.3f r=%.3f: %.3f%s",c,rr,rice_exp(E_,3,24),b==4?"\n  ":" | "); } printf("\n"); }
    // (e) chroma lane decimated by 2 (bandpass sampling, no prefilter): lossless bits per ORIGINAL sample
    { int n2=N/2; uint8_t *d=malloc(n2); for(int i=0;i<n2;i++) d[i]=Cl[2*i]; int Ns=N,Ws=W,Ss=S0; X=d; N=n2; W=Ws/2; S0=2*W+64; Res rd=code_lane(&Cd,1,0,3,NULL);
      printf("chroma decimated 2:1 (6.75 MS/s): %.3f b per kept sample = %.3f b per original sample (LS4 refit for the aliased carrier)\n",rd.rice,rd.rice/2); N=Ns; W=Ws; S0=Ss; free(d); }
  } return 0; }
