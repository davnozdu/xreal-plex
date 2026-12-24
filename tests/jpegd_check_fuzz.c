#define main jpegd_main
#define dlvsym(a,b,c) ((void*)0)
#include "jpegd.c"
#undef main
int main(int c,char**a){srand(7);long acc[4]={0},tot[4]={0};for(int f=1;f<c;f++){FILE*fp=fopen(a[f],"rb");static uint8_t o[1<<20];size_t n=fread(o,1,sizeof o,fp);fclose(fp);int w,h;if(jpeg_check(o,n,&w,&h)!=n){printf("REFUSED good %s\n",a[f]);continue;}
 for(int k=0;k<3000;k++){int m=k%4;size_t l=n;uint8_t*b=malloc(n);memcpy(b,o,n);if(m==0){l=rand()%n;}else if(m==1){for(int i=0;i<3;i++)b[rand()%620]^=1<<rand()%8;}else if(m==2){size_t p=620+rand()%(n-1700);memset(b+p,rand(),64);}else {b[620+rand()%(n-622)]^=1<<rand()%8;}
 uint8_t*x=malloc(l?l:1);memcpy(x,b,l);tot[m]++;acc[m]+=!!jpeg_check(x,l,&w,&h);free(x);free(b);}}
 printf("accepted: cut %ld/%ld, header bits %ld/%ld, 64 bytes overwritten %ld/%ld, one bit in scan %ld/%ld\n",acc[0],tot[0],acc[1],tot[1],acc[2],tot[2],acc[3],tot[3]);}
