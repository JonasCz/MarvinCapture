// BT.656 / YUY2 4:2:2 from the hardware decoder: field-sequential planes
#include "pl.h"
static uint8_t *rd(const char *n,int *len){ FILE *f=fopen(n,"rb"); fseek(f,0,SEEK_END); *len=ftell(f); fseek(f,0,SEEK_SET); uint8_t *b=malloc(*len); fread(b,1,*len,f); fclose(f); return b; }
#define BARS "colorbars-pal-locked/sv-pal-bars-gain-3db.u8"
#define VT "marvin-rawcap-vhs-test/"
static void line(const char *lab,Res r){ printf("  %-34s Rice %.3f  +k/class %.3f  +run-mode %.3f | H0 %.3f idealAC %.3f",lab,r.rice,r.riceC,r.run,r.h0,r.ac); if(r.maxerr) printf(" | maxerr %d PSNR %.1f",r.maxerr,10*log10(255.0*255/r.mse)); printf("\n"); }
int main(){ const char *pl[3]={"y","u","v"}; int ws[3]={720,360,360}; double tot[2][12]={{0}};
  // raw-luma-trained set for comparison
  PL Yraw; { const char *p[]={VT"vhs.u8",BARS,BARS,VT"dvd-sv1.u8"}; double fr[]={0.25,0.47,0.8,0.2}; uint8_t *l[4]; int ns[4],w4[4]; for(int i=0;i<4;i++){ ns[i]=864*624; w4[i]=864; l[i]=load_lane(p[i],fr[i],1,ns[i]); } memset(&Yraw,0,sizeof Yraw); pl_fit(&Yraw,l,ns,w4,4,3); }
  const char *sets[2]={"test","test2"};
  for(int ts=0;ts<2;ts++) for(int c=0;c<3;c++){ char fn[64]; int n; sprintf(fn,"yuy2_train_%s.bin",pl[c]); uint8_t *tr=rd(fn,&n);
    PL P4={0},P1={0},H4={0}; P1.single=1; H4.kind=3; uint8_t *l[1]={tr}; int ns[1]={n},w1[1]={ws[c]}; pl_fit(&P4,l,ns,w1,1,3); pl_fit(&P1,l,ns,w1,1,3); pl_fit(&H4,l,ns,w1,1,3);
    sprintf(fn,"yuy2_%s_%s.bin",sets[ts],pl[c]); X=rd(fn,&N); W=ws[c]; S0=2*W+64; E_=calloc(N,4); P_=calloc(N,4); CTX_=calloc(N,1);
    printf("\n== YUY2 %s plane %s (W=%d, field-sequential, %d samples)\n",sets[ts],pl[c],W,N);
    if(ts==0){ printf("  weights 4-class:"); for(int k=0;k<4;k++){ for(int j=0;j<6;j++) printf(" %.3f",P4.w[k][j]); printf(" |"); } printf("\n"); }
    for(int i=S0;i<N;i++) P_[i]=med3(X[i-1],X[i-W],X[i-W-1]); resid(P_,E_); printf("  %-34s Rice %.3f\n","MED + window-32 Rice (baseline)",rice_mm(E_,32,24,NULL));
    Res r[12]; const char *lab[12]={"MED","left (no line buffer)","1-D LS 4h 4-class","LS 4h+3ab 1 class","LS 4h+3ab 4 classes","switch(MED, 4-class LS)","4-class LS, raw-luma coefficients","NEAR=1 MED","NEAR=1 switch(MED,4-class)","NEAR=2 MED","NEAR=2 switch(MED,4-class)","NEAR=1 left (no line buffer)"};
    r[0]=code_lane(NULL,0,0,3,NULL); r[1]=code_lane(NULL,3,0,3,NULL); r[2]=code_lane(&H4,1,0,3,NULL); r[3]=code_lane(&P1,1,0,3,NULL); r[4]=code_lane(&P4,1,0,3,NULL); r[5]=code_lane(&P4,2,0,3,NULL); r[6]=code_lane(&Yraw,1,0,3,NULL);
    r[7]=code_lane(NULL,0,1,3,NULL); r[8]=code_lane(&P4,2,1,3,NULL); r[9]=code_lane(NULL,0,2,3,NULL); r[10]=code_lane(&P4,2,2,3,NULL); r[11]=code_lane(NULL,3,1,3,NULL);
    for(int k=0;k<12;k++){ line(lab[k],r[k]); double wgt= c==0?1.0:0.5; double best= k>=7? fmin(r[k].rice,r[k].run): r[k].riceC<r[k].rice?r[k].riceC:r[k].rice; tot[ts][k]+=wgt*best; }
    if(c==2){ printf("\n  == %s totals, bits per pixel (Y + Cb/2 + Cr/2; raw = 16): ",sets[ts]); for(int k=0;k<12;k++) printf("\n     %-34s %.2f bpp -> %.2fx",lab[k],tot[ts][k],16/tot[ts][k]); printf("\n"); }
  }
  // woven (line above = other field) for reference
  { int n; X=rd("yuy2_weave_y.bin",&N); W=720; S0=2*W+64; E_=calloc(N,4); P_=calloc(N,4); CTX_=calloc(N,1); Res r=code_lane(NULL,0,0,3,NULL); printf("\nwoven frame Y, MED from the adjacent (other-field) line: Rice %.3f\n",r.rice); (void)n; }
  return 0; }
