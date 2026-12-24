#include "ui.c"
#include <stdarg.h>
static double ms(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1e3+t.tv_nsec/1e6;}
int plex_is_iptv(void){return 0;} void plex_log(const char*f,...){va_list v;va_start(v,f);vprintf(f,v);puts("");va_end(v);}
static double run(int c,char**a,const char*tag){double t=ms();int hw=0;for(int i=1;i<c;i++){double q=ms();uint16_t*p=decode(a[i],240,360);q=ms()-q;if(jd_state==JPEGD_READY)hw++;if(!p)printf("FAIL %s\n",a[i]);free(p);}t=ms()-t;printf("%-26s %d pictures %.0f ms, state %d, hw replies %d, helper %d\n",tag,c-1,t,jd_state,hw,jd_pid);return t;}
int main(int c,char**a){signal(SIGPIPE,SIG_IGN);run(c,a,"stb_image");jpegd_start();run(c,a,"while starting");usleep(200000);run(c,a,"hardware");run(c,a,"hardware again");
 int fd=open("/tmp/jd/bad.jpg",O_WRONLY|O_CREAT|O_TRUNC,0644);write(fd,"\xff\xd8junk",6);close(fd);printf("bad file -> %p, state %d\n",decode("/tmp/jd/bad.jpg",240,360),jd_state);
 usleep(6200000);jpegd_start();printf("after idle: state %d helper %d\n",jd_state,jd_pid);usleep(200000);run(c,a,"hardware after restart");double t=ms();ui_jpegd_stop();printf("stop %.0f ms, helper %d\n",ms()-t,jd_pid);cpu_boost(1);run(c,a,"stb_image boosted");jpegd_start();usleep(200000);run(c,a,"hardware boosted");cpu_boost(0);ui_jpegd_stop();fflush(stdout);_exit(0);}
