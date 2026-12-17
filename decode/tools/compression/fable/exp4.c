#include "pl.h"
typedef struct { const char *name,*path; double frac; int off, W, lines, kind; } Src;
#define BARS "colorbars-pal-locked/sv-pal-bars-gain-3db.u8"
#define VT "marvin-rawcap-vhs-test/"
#define BAD "bad-pal-tape-locked/sv-pal-badtape-locked-gain-3db.u8"
#define NT VT"sv-ntsc-tape-locked-gain-3db.u8"
static Src tests[]={
 {"VHS vhs.u8 Y",VT"vhs.u8",0.5,1,864,625,0}, {"bars worn Y",BARS,0.40,1,864,625,0}, {"bars good Y",BARS,0.90,1,864,625,0},
 {"blank tape Y",BARS,0.10,1,864,625,0}, {"DVD Y",VT"dvd-sv1.u8",0.5,1,864,625,0}, {"NTSC tape Y*",NT,0.5,0,858,525,0}, {"bad tape Y*",BAD,0.5,0,864,625,0},
 {"VHS vhs.u8 C",VT"vhs.u8",0.5,0,864,625,1}, {"bars worn C",BARS,0.40,0,864,625,1}, {"bars good C",BARS,0.90,0,864,625,1},
 {"blank tape C",BARS,0.10,0,864,625,1}, {"DVD C",VT"dvd-sv1.u8",0.5,0,864,625,1}, {"bad tape C*",BAD,0.5,1,864,625,1}, {"NTSC tape C (NTSC set)",NT,0.5,1,858,525,4},
 {"composite",VT"comp-locked.u8",0.5,0,864,625,2},
};
static Src trY[]={ {"",VT"vhs.u8",0.25,1,864,312},{"",VT"vhs.u8",0.8,1,864,312},{"",BARS,0.47,1,864,312},{"",BARS,0.8,1,864,312},{"",BARS,0.65,1,864,312},{"",VT"dvd-sv1.u8",0.2,1,864,312},{"",VT"dvd-sv1.u8",0.8,1,864,312}};
static Src trM[]={ {"",VT"comp-locked.u8",0.2,0,864,312},{"",VT"comp-locked.u8",0.8,0,864,312},{"",VT"comp-freerun.u8",0.6,0,864,312}};
static Src trN[]={ {"",NT,0.2,1,858,262},{"",NT,0.8,1,858,262}};
static void fit(PL *P,int kind,int single,Src *t,int cnt,int flip,int sh){ uint8_t *l[8]; int ns[8],ws[8]; for(int i=0;i<cnt;i++){ ns[i]=t[i].W*t[i].lines*2; ws[i]=t[i].W; l[i]=load_lane(t[i].path,t[i].frac,flip?1-t[i].off:t[i].off,ns[i]); }
  memset(P,0,sizeof *P); P->kind=kind; P->single=single; pl_fit(P,l,ns,ws,cnt,sh); for(int i=0;i<cnt;i++) free(l[i]); }
static void line(const char *lab,Res r){ printf("  %-36s Rice %.3f  +k/class %.3f  +pair-mode %.3f | H0 %.3f  idealAC %.3f",lab,r.rice,r.riceC,r.run,r.h0,r.ac); if(r.maxerr) printf(" | maxerr %d PSNR %.1f dB",r.maxerr,10*log10(255.0*255/r.mse)); printf("\n"); fflush(stdout); }
int main(int argc,char **argv){ int only=argc>1?atoi(argv[1]):-1;
  PL Y1,Y4,Y4f,Yd,Yd1,C1,C4,Nc1,Nc4,M1,M4,M0;
  fit(&Y1,0,1,trY,7,0,3); fit(&Y4,0,0,trY,7,0,3); fit(&Yd,3,0,trY,7,0,3); fit(&Yd1,3,1,trY,7,0,3);
  fit(&C1,1,1,trY,7,1,4); fit(&C4,1,0,trY,7,1,4); fit(&Nc1,1,1,trN,2,0,4); fit(&Nc4,1,0,trN,2,0,4);
  fit(&M1,2,1,trM,3,0,5); fit(&M4,2,0,trM,3,0,5); fit(&M0,0,0,trM,3,0,4);
  if(only<0){ PL *ps[]={&Y4,&C1,&C4,&Nc1,&Nc4}; const char *nm[]={"Y 4h+3ab act4 /8 (feat: x2,x3,x4,xW+1,xW,xW-1 minus x1)","C PAL 1-class /16 (x1..x4 minus 128)","C PAL amp4 /16","C NTSC 1-class /16","C NTSC amp4 /16"};
    for(int j=0;j<5;j++){ printf("%s\n",nm[j]); for(int c=0;c<(ps[j]->single?1:4);c++){ printf("   "); for(int k=0;k<ps[j]->nf;k++) printf(" %7.4f",ps[j]->w[c][k]); printf("\n"); } } }
  for(int si=0;si<(int)(sizeof tests/sizeof tests[0]);si++){ if(only>=0&&si!=only) continue; Src *s=&tests[si];
    W=s->W; N=W*s->lines*2; S0=2*W+64; X=load_lane(s->path,s->frac,s->off,N); E_=calloc(N,4); P_=calloc(N,4); CTX_=calloc(N,1);
    printf("\n== %s\n",s->name);
    if(s->kind==0){
      { resid(P_,E_); for(int i=S0;i<N;i++) P_[i]=med3(X[i-1],X[i-W],X[i-W-1]); resid(P_,E_); printf("  %-36s Rice %.3f   (the caller's coder: 32-sample window)\n","MED, window-32 Rice (baseline)",rice_mm(E_,32,24,NULL)); }
      line("MED",code_lane(NULL,0,0,3,NULL)); line("LS 4h+3ab 1 class /8",code_lane(&Y1,1,0,3,NULL)); line("LS 4h+3ab 4 classes /8",code_lane(&Y4,1,0,3,NULL));
      line("switch(MED, 4-class LS)",code_lane(&Y4,2,0,3,NULL));
      line("1-D: left",code_lane(NULL,3,0,3,NULL)); line("1-D: LS 4h 1 class /8",code_lane(&Yd1,1,0,3,NULL)); line("1-D: LS 4h 4 classes /8",code_lane(&Yd,1,0,3,NULL));
      for(int nr=1;nr<=2;nr++){ char l[64]; sprintf(l,"NEAR=%d MED",nr); line(l,code_lane(NULL,0,nr,3,NULL)); sprintf(l,"NEAR=%d 4-class LS",nr); line(l,code_lane(&Y4,1,nr,3,NULL)); sprintf(l,"NEAR=%d switch(MED,4-class LS)",nr); line(l,code_lane(&Y4,2,nr,3,NULL)); }
    } else if(s->kind==1||s->kind==4){ PL *a= s->kind==1?&C1:&Nc1, *b= s->kind==1?&C4:&Nc4;
      line("LS4 1 class /16",code_lane(a,1,0,3,NULL)); line("LS4 4 amplitude classes /16",code_lane(b,1,0,3,NULL));
      for(int nr=1;nr<=2;nr++){ char l[64]; sprintf(l,"NEAR=%d LS4 1 class",nr); line(l,code_lane(a,1,nr,3,NULL)); sprintf(l,"NEAR=%d LS4 4 classes",nr); line(l,code_lane(b,1,nr,3,NULL)); }
    } else {
      line("MED",code_lane(NULL,0,0,3,NULL)); line("LS 4h+3ab 4 classes /16",code_lane(&M0,1,0,3,NULL)); line("LS 8h+7ab 1 class /32",code_lane(&M1,1,0,3,NULL)); line("LS 8h+7ab 4 classes /32",code_lane(&M4,1,0,3,NULL));
      for(int nr=1;nr<=2;nr++){ char l[64]; sprintf(l,"NEAR=%d LS 8h+7ab 1 class",nr); line(l,code_lane(&M1,1,nr,3,NULL)); sprintf(l,"NEAR=%d LS 8h+7ab 4 classes",nr); line(l,code_lane(&M4,1,nr,3,NULL)); sprintf(l,"NEAR=%d MED",nr); line(l,code_lane(NULL,0,nr,3,NULL)); }
    }
    free(X); free(E_); free(P_); free(CTX_);
  } return 0; }
