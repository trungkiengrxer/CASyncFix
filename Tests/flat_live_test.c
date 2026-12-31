// flat_live.h against a simulated WindowServer: frames at the screen's rate, a refresh costs extra time that can make the
// next frame late. cc -std=c11 flat_live_test.c -o t && ./t
#include "../CASyncFix/flat_live.h"
#include <stdio.h>
#include <string.h>
static int bad; static void check(int ok,const char*w){printf("%s %s\n",ok?"PASS":"FAIL",w);bad+=!ok;}
typedef struct { int frames, late, max1; double gap; int cnt[80]; uint32_t k; } R;
// nWin windows change in every frame; cost = ms one refresh takes, frame = ms everything else takes, vb = screen interval
static R run(FlState *s, double *t, int n, int nWin, double frame, double cost, double vb, uint32_t hz) {
    R r; memset(&r,0,sizeof r); double last[80]; for(int w=0;w<80;w++) last[w]=*t; 
    for (int f=0; f<n; f++) {
        int did=0;
        for (int w=0; w<nWin; w++) if (flAllow(s, 0x1000+w*64, *t, hz, 0)) { did++; r.cnt[w]++; if(*t-last[w]>r.gap) r.gap=*t-last[w]; last[w]=*t; }
        if (did>r.max1) r.max1=did;
        double need=frame+did*cost; int v=1; while (need>v*vb+1e-9) v++;
        if (v>1) r.late++;
        *t += v*vb/1000; r.frames++;
    }
    for(int w=0;w<nWin;w++) if(*t-last[w]>r.gap) r.gap=*t-last[w];
    r.k=s->k; return r;
}
int main(void){
    static FlState s; double t=5000, v60=1000.0/60; R r;
    check(sizeof(FlState)+sizeof(FlSize)<=8192-2568,"state fits beside the motion table");
    t=5000; memset(&s,0,sizeof s); r=run(&s,&t,1800,1,5,3,v60,30);
    check(r.late==0 && r.cnt[0]>=700,"cheap refresh: 30 per second, no late frame"); printf("  %d refreshes in 1800 frames, k %u\n",r.cnt[0],r.k);
    t=5000; memset(&s,0,sizeof s); r=run(&s,&t,1800,1,5,3,v60,60);
    check(r.late==0 && r.cnt[0]>1400,"cheap refresh while resizing: climbs to every frame"); printf("  %d refreshes, k %u\n",r.cnt[0],r.k);
    t=5000; memset(&s,0,sizeof s); r=run(&s,&t,3600,1,10,14,v60,30);
    check(r.gap<0.4 && r.cnt[0]>250,"refresh too costly for one frame: content still moves");
    check(r.late<=r.frames/5,"and at least 4 of 5 frames stay on time"); printf("  %d refreshes, %d late of %d, longest gap %.2f s, k %u\n",r.cnt[0],r.late,r.frames,r.gap,r.k);
    double everyFrame=0; for(int f=0;f<3600;f++) everyFrame+=1; (void)everyFrame;
    t=5000; memset(&s,0,sizeof s); r=run(&s,&t,3600,8,8,5,v60,30);
    int lo=1<<30,hi=0; for(int w=0;w<8;w++){ if(r.cnt[w]<lo)lo=r.cnt[w]; if(r.cnt[w]>hi)hi=r.cnt[w]; }
    check(r.max1==1,"eight changing windows: never two in one frame"); check(hi-lo<=2+hi/10,"and they take fair turns"); check(r.late==0 && r.gap<1.0,"all of them stay live"); printf("  %d..%d refreshes each, gap %.2f s\n",lo,hi,r.gap);
    t=5000; memset(&s,0,sizeof s); r=run(&s,&t,3600,60,8,12,v60,30); lo=1<<30; for(int w=0;w<60;w++) if(r.cnt[w]<lo) lo=r.cnt[w];
    check(lo>=1,"sixty windows, costly: every one gets its turn"); printf("  least %d, late %d\n",lo,r.late);
    t=5000; memset(&s,0,sizeof s); r=run(&s,&t,900,1,5,3,1000.0/30,30);
    check(r.k<=3 && r.cnt[0]>200,"30 Hz screen: its own pace is not taken for late frames"); printf("  k %u, %d refreshes in 900 frames\n",r.k,r.cnt[0]);
    t=5000; memset(&s,0,sizeof s); run(&s,&t,1200,1,10,14,v60,30); uint32_t slow=s.k; r=run(&s,&t,6000,1,5,3,v60,30);
    check(r.k<slow && r.k<=2,"load gone: the rate comes back");
    t=5000; memset(&s,0,sizeof s); r=run(&s,&t,600,1,5,3,v60,0); check(r.cnt[0]==0,"rate 0: frozen, the old default");
    r=run(&s,&t,600,1,5,3,v60,61); check(r.cnt[0]==0,"rate 61: frozen until the resize pauses");
    t=5000; memset(&s,0,sizeof s); run(&s,&t,300,1,5,3,v60,30); t-=1000; r=run(&s,&t,300,1,5,3,v60,30); check(r.cnt[0]>50,"clock going backwards: carries on");
    // 1.0.9: stray late frames, two screens, a video's pace
    t=5000; memset(&s,0,sizeof s); int c=0; for(int f=0;f<3600;f++){ for(int w=0;w<4;w++) c+=flAllow(&s,0x1000+w*64,t,30,0); t+=(f%97==5?3:1)*v60/1000; }
    check(c>1600,"a stray late frame now and then: refreshes keep their rate"); printf("  %d refreshes in 3600 frames, k %u\n",c,s.k);
    for(int ph=1;ph<=15;ph+=2){ memset(&s,0,sizeof s); int a[2]={0,0}, two=0; for(int f=0;f<1800;f++) for(int d=0;d<2;d++){ int in=0; for(int w=0;w<3;w++) in+=flAllow(&s,0x1000+(d*8+w)*64,5000+f*v60/1000+d*ph/1000.0,30,0); a[d]+=in; two|=in>1; }
      check(!two&&a[0]>800&&a[1]>800&&s.k<=2,"two screens at 60 Hz: both at full rate"); if(ph==1) printf("  %d and %d refreshes in 30 s\n",a[0],a[1]); }
    memset(&s,0,sizeof s); { int a=0,b=0; double ta=5000,tb=5000.004; while(ta<5030){ if(ta<tb){a+=flAllow(&s,0x1000,ta,30,0);ta+=v60/1000;}else{b+=flAllow(&s,0x2000,tb,30,0);tb+=1/30.;} }
      check(a>800&&b>600&&s.k<=2,"60 Hz and 30 Hz screen together"); printf("  %d and %d refreshes in 30 s\n",a,b); }
    t=5000; memset(&s,0,sizeof s); run(&s,&t,600,1,5,3,v60,30); c=0; int low=0; for(int f=0;f<900;f++){ c+=flAllow(&s,0x1000,t,30,0); t+=1/30.; if(s.k>3) low++; }
    check(s.k<=2&&low<20,"60 Hz animation, then a 30 frames per second video: soon at full rate"); printf("  %d refreshes in 900 frames, slowed down for %d\n",c,low);
    c=0; for(int f=0;f<1800;f++){ c+=flAllow(&s,0x1000,t,30,0); t+=v60/1000; } check(c>800&&s.k<=2,"and back to 60 Hz");
    check(!flAllow(&s,1,0,30,0),"no frame time: no refresh");
    memset(&s,0,sizeof s); int n=0; t=9000; for(int w=0;w<200;w++) n+=flAllow(&s,0x9000+w,t,30,0); check(n==0&&s.n==FL_MAX,"more windows than slots: extra ones wait, no overrun");
    // 1.0.10: refreshes in every second frame lose their bad marks too
    memset(&s,0,sizeof s); t=5000; for(int f=0;f<600;f++){ flAllow(&s,0x1000,t,30,0); t+=v60/1000; } c=0; int up=0;
    for(int f=0;f<7200;f++){ c+=flAllow(&s,0x1000,t,30,0); if(s.k>2) up++; t+=(f%41==7?2:1)*v60/1000; }
    check(c>3300&&up<72,"one window at full rate, a late frame now and then for two minutes: never slowed down"); printf("  %d refreshes in 7200 frames, slowed down for %d\n",c,up);
    // live resize. A step costs the app `app` ms, then the chip: direct = draw; from the image = 2 ms, a refresh = draw + buffer
    { struct { const char *n; double app, draw; int flatWanted, tries; } z[]={
        {"resize, light window: always drawn directly",4,6,0,0},{"resize, chip needs most of a frame: still directly",4,14,0,0},
        {"resize, slow app (30 steps a second): drawn directly, one try a minute at most",28,5,0,2},{"resize, app at 45 steps a second: the same",19,5,0,2},
        {"resize, chip needs two frames: from the image",4,30,1,6},{"resize, chip needs three frames: from the image",4,45,1,6} };
      for(unsigned i=0;i<sizeof z/sizeof*z;i++){ FlSize r; memset(&r,0,sizeof r); memset(&s,0,sizeof s); double T=5000, gpu=0, app=5000; int st=0,flat=0,tries=0,was=0,shown=0;
        while(T<5060){ int f=flResize(&r,T); st++; flat+=f; if(f&&!was)tries++; was=f; double cost=z[i].draw/1000; if(f) cost=0.002+(flAllow(&s,0x1000,T,15,1)?(z[i].draw+4)/1000:0); else shown++;
          gpu=(gpu>T?gpu:T)+cost; app=T+z[i].app/1000; double nx=T+v60/1000; while(nx<app-1e-6||gpu>nx+v60/1000+1e-6) nx+=v60/1000; T=nx; }
        check(z[i].flatWanted?flat>st*8/10:flat<=st/12,z[i].n); check(tries<=z[i].tries,"  and it doesn't go back and forth"); printf("  %d steps a second, %d%% from the image, %d tries\n",st/60,100*flat/st,tries); } }
    { FlSize r; memset(&r,0,sizeof r); double T=5000; for(int f=0;f<30;f++){flResize(&r,T);T+=2*v60/1000;} check(r.flat==1,"a chip that is too slow: from the image after 24 steps");
      check(flResize(&r,T+3)==1,"the next resize soon after: still from the image"); check(flResize(&r,T+20)==0,"a later one starts directly again");
      memset(&r,0,sizeof r); T=5000; for(int f=0;f<60;f++){flResize(&r,T);T+=2*v60/1000;} check(r.flat==0&&r.until>T+50,"no better from the image: directly, not tried again for a minute");
      for(int f=0;f<600;f++){flResize(&r,T);T+=2*v60/1000;} check(r.flat==0,"and it stays that way");
      check(flResize(&r,T)==flResize(&r,T),"twice in one frame counts once"); flResize(&r,T-500); check(r.flat==0,"clock going backwards: carries on"); }
    printf(bad?"\n%d FAILED\n":"\nALL PASS\n",bad); return bad!=0; }
