#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sha256.h"
#include "blake3.h"
void sha256_fast(const void*,size_t,uint8_t[32]);
static volatile unsigned sink;
static double now(void){LARGE_INTEGER t,f;QueryPerformanceCounter(&t);QueryPerformanceFrequency(&f);return (double)t.QuadPart/f.QuadPart;}
static void b3(const void*p,size_t n,uint8_t out[32]){blake3_hasher h;blake3_hasher_init(&h);blake3_hasher_update(&h,p,n);blake3_hasher_finalize(&h,out,32);}
int main(void){
 const size_t cap=256*1024*1024; uint8_t*p=malloc(cap+64); if(!p)return 2;
 uint32_t r=7;for(size_t i=0;i<cap+64;i++){r=r*1664525+1013904223;p[i]=r>>24;}
 uint8_t a[32],b[32];
 for(size_t n=0;n<100000;n=n<200?n+1:n+997){sha256(p+1,n,a);sha256_fast(p+1,n,b);if(memcmp(a,b,32)){printf("sha mismatch %zu\n",n);return 3;}}
 b3(p,0,a);const uint8_t empty[32]={0xaf,0x13,0x49,0xb9,0xf5,0xf9,0xa1,0xa6,0xa0,0x40,0x4d,0xea,0x36,0xdc,0xc9,0x49,0x9b,0xcb,0x25,0xc9,0xad,0xc1,0x12,0xb7,0xcc,0x9a,0x93,0xca,0xe4,0x1f,0x32,0x62};if(memcmp(a,empty,32))return 4;
 void(*fn[])(const void*,size_t,uint8_t*)={sha256,sha256_fast,b3};const char*names[]={"sha_current","sha_unroll","blake3"};const size_t sizes[]={4096,65536,524288,2097152,16777216};
 puts("round,mode,size,algorithm,GBps,us_per_call");
 for(int round=0;round<3;round++)for(int mode=0;mode<2;mode++)for(int j=0;j<5;j++)for(int f0=0;f0<3;f0++){
 int f=(f0+round)%3;size_t n=sizes[j],count=0,off=0;double t0=now(),dt;
 do{for(int k=0;k<16;k++){fn[f](p+off,n,a);sink+=a[0];count++;if(mode){off+=n;if(off+n>cap)off=0;}}dt=now()-t0;}while(dt<0.075);
 printf("%d,%s,%zu,%s,%.3f,%.3f\n",round,mode?"stream256MiB":"hot",n,names[f],count*(double)n/dt/1e9,dt/count*1e6);
 }
 free(p);return 0;
}
