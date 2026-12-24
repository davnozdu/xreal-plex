#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include "jpegd.h"
static double ms(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1e3+t.tv_nsec/1e6;}
static int rd(int fd){struct pollfd p={fd,POLLIN};int r=-99;if(poll(&p,1,3000)<1)return -98;if(read(fd,&r,4)!=4)return -97;return r;}
int main(int c,char**a){int q[2],r[2],px=open("/dev/shm/.jt",O_RDWR|O_CREAT,0600);unlink("/dev/shm/.jt");ftruncate(px,JPEGD_MAX_OUT);pipe(q);pipe(r);double t=ms();pid_t p=fork();
 if(!p){close(q[1]);close(r[0]);char x[9],y[9],z[9];sprintf(x,"%d",q[0]);sprintf(y,"%d",r[1]);sprintf(z,"%d",px);setenv("LD_LIBRARY_PATH","/lib:/usr/lib:/usrdata/pilot/bin",1);execl(a[1],"xreal_jpegd",x,y,z,getenv("MW"),getenv("MH"),NULL);_exit(127);}
 close(q[0]);close(r[1]);printf("ready rc=%d in %.0f ms\n",rd(r[0]),ms()-t);void*m=mmap(0,JPEGD_MAX_OUT,3,MAP_SHARED,px,0);
 for(int i=2;i+2<c;i+=3){struct jpegd_request R={atoi(a[i+1]),atoi(a[i+2])};strcpy(R.path,a[i]);t=ms();write(q[1],&R,sizeof R);int rc=rd(r[0]);t=ms()-t;printf("%s rc=%d %.2f ms\n",a[i],rc,t);if(!rc){char o[300];sprintf(o,"%s.565",a[i]);FILE*f=fopen(o,"wb");fwrite(m,2,R.width*R.height,f);fclose(f);}}
 close(q[1]);t=ms();int st;waitpid(p,&st,0);printf("exit %x in %.0f ms\n",st,ms()-t);return 0;}
