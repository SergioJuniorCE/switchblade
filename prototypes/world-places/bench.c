#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <windows.h>
typedef uint8_t u8;typedef uint32_t u32;static u8*B;static u32 o[14];static int BB;
static u8*rd(const char*p,long*n){FILE*f=fopen(p,"rb");fseek(f,0,2);*n=ftell(f);rewind(f);u8*b=malloc(*n+8);fread(b,1,*n,f);fclose(f);return b;}
static int find(const u8*q,int n){u32 h=o[13],g=~h;for(int i=0;i<n;i++){h=(h^q[i])*0x01000193u;g=(g+q[i])*0x85ebca6bu;g^=g>>13;}h^=h>>16;h*=0x7feb352du;h^=h>>15;g=(g^(g>>16))*0xc2b2ae35u;g^=g>>16;
 u32 b=h>>(32-BB),r=g>>13;const u8*p=B+o[1]+(b>>3)*3;u32 s=p[0]|p[1]<<8|p[2]<<16,c;memcpy(&c,B+o[2]+(b>>3)*4,4);int k=b&7;for(int i=0;i<k;i++)s+=c>>i*4&15;int m=c>>k*4&15;
 const u8*e=B+o[0]+s*4;for(int i=0;i<m;i++,e+=4){u32 x;memcpy(&x,e,4);if(x>>13==r)return x&8191;}return -1;}
int main(int ac,char**av){long bn,tn;B=rd(av[1],&bn);memcpy(o,B,56);BB=atoi(av[3]);u8*t=rd(av[2],&tn);static u8*q[80000];static int ql[80000],id[80000];int cnt=0,bad=0;
 for(long i=0;i<tn;){long s=i;while(t[i]!='\t')i++;q[cnt]=t+s;ql[cnt]=i-s;id[cnt++]=atoi((char*)t+i+1);while(i<tn&&t[i]!='\n')i++;i++;}
 for(int i=0;i<cnt;i++)bad+=find(q[i],ql[i])!=id[i];
 LARGE_INTEGER f,a,b;QueryPerformanceFrequency(&f);for(int r=0;r<3;r++){u32 x=1;long sum=0;QueryPerformanceCounter(&a);for(int i=0;i<20000000;i++){x=x*1664525+1013904223;int j=(x>>4)%cnt;sum+=find(q[j],ql[j]);}QueryPerformanceCounter(&b);printf("%s keys=%d wrong=%d %.0f ns (%ld)\n",av[1],cnt,bad,(b.QuadPart-a.QuadPart)*1e9/f.QuadPart/2e7,sum&1);}}
