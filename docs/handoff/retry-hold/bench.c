#include "retry_sim.h"
/* bench FILE LINE kind(0 dv slow, 1 hdv) : one tape through the engine */
int main(int ac,char**av){
 FILE*f=fopen(av[1],"r");int want=atoi(av[2]),hdv=atoi(av[3]),n,s;double L;static double a[5000],b[5000];(void)ac;
 for(int i=0;i<=want;i++){if(fscanf(f,"%d %d %lf",&n,&s,&L)!=3)return 2;for(int k=0;k<n;k++)if(fscanf(f,"%lf %lf",a+k,b+k)!=2)return 2;}
 tape_t*t=tape_new((int)(L*FPS),hdv);
 for(int k=0;k<n;k++)for(int j=(int)(a[k]*FPS);j<=(int)((a[k]+b[k])*FPS)&&j<t->n;j++)t->trans[j]=1;
 t->search_from=0;t->search_pics=!hdv;t->strict=0;t->tc_session=1;t->max_s=20000;
 if(!hdv){t->search_rate=9.7;t->fwd_rate=9.9;t->rate=30;t->search_delay_s=3.1;t->coast_s=.34;t->play_delay_s=1;t->slow_rate=.32;t->slow_delay_s=.6;}
 else{t->search_rate=6.7;t->fwd_rate=6.8;t->rate=33;t->search_delay_s=1.5;t->coast_s=.3;t->play_delay_s=1;t->gop_tc=1;}
 marvin_retry_cfg_t c;cfg_def(&c);c.attempts=2;c.slow=!hdv;marvin_retry_stats_t st;
 run(t,&c,&g_out,&st);int bad=check_complete(t,&g_out,"bench");
 printf("%d %d %.0f %.0f %llu %llu %d %d\n",want,n,L,g_end_s-L-10,(unsigned long long)st.rewinds,(unsigned long long)st.forwards,bad,g_failures);
 return 0;}
