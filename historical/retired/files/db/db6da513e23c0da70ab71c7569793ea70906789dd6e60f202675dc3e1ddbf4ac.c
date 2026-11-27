#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "resource_core_effects.h"
typedef struct { uint32_t set,binding; uint64_t bytes; unsigned char *data; } Buffer;
typedef struct { Buffer buffer[256]; uint32_t count,meta[13]; unsigned reads; } Capture;
static uint32_t u32(unsigned char **p){uint32_t v;memcpy(&v,*p,4);*p+=4;return v;}
static uint64_t u64(unsigned char **p){uint64_t v;memcpy(&v,*p,8);*p+=8;return v;}
static int read_value(void *ctx,uint32_t set,uint32_t binding,uint64_t off,size_t bytes,void *dst){
 Capture *c=ctx;c->reads++;for(uint32_t i=0;i<c->count;i++){Buffer b=c->buffer[i];if(b.set==set&&b.binding==binding){if(off>b.bytes||bytes>b.bytes-off)return 0;memcpy(dst,b.data+off,bytes);return 1;}}return 0;
}
static int builtin_value(void *ctx,uint32_t builtin,uint32_t component,uint64_t *lo,uint64_t *hi){
 Capture *c=ctx;if(component||!c->meta[8])return 0;if(builtin==42){*lo=c->meta[9];*hi=c->meta[10];return 1;}if(builtin==43){*lo=c->meta[11];*hi=c->meta[12];return 1;}return 0;
}
int main(int argc,char **argv){
 if(argc!=2)return 2;FILE *f=fopen(argv[1],"rb");if(!f)return 3;fseek(f,0,SEEK_END);long size=ftell(f);rewind(f);if(size<104)return 4;
 unsigned char *bytes=malloc((size_t)size),*at;if(!bytes||fread(bytes,1,(size_t)size,f)!=(size_t)size)return 5;fclose(f);if(memcmp(bytes,"EFFCAP01",8))return 6;
 Capture c={0};at=bytes+40;for(unsigned i=0;i<13;i++)c.meta[i]=u32(&at);uint64_t words=u64(&at);c.count=u32(&at);if(c.count>256||words>(uint64_t)size/4)return 7;
 uint32_t *spv=malloc((size_t)words*4);memcpy(spv,at,(size_t)words*4);at+=words*4;
 for(unsigned i=0;i<c.count;i++){(void)u32(&at);c.buffer[i].set=u32(&at);c.buffer[i].binding=u32(&at);c.buffer[i].bytes=u64(&at);c.buffer[i].data=at;at+=c.buffer[i].bytes;if(at>bytes+size)return 8;}
 RcEffectProgram *p=rc_effect_compile(spv,(size_t)words);if(!p)return 9;size_t work=rc_effect_workspace_size(p);
 RcEffectInputs in={.read=read_value,.context=&c,.direct_dispatch=c.meta[1],.workspace=malloc(work),.workspace_bytes=work,.builtin=builtin_value};memcpy(in.groups,c.meta+2,12);memcpy(in.local,c.meta+5,12);
 RcEffectMemo *memo=rc_effect_memo_init(malloc(rc_effect_memo_size()),rc_effect_memo_size());RcEffectRange ranges[128];size_t count;int hit=0;LARGE_INTEGER freq,a,b;QueryPerformanceFrequency(&freq);
 QueryPerformanceCounter(&a);int status=rc_effect_evaluate_memo(p,&in,memo,ranges,128,&count,&hit);QueryPerformanceCounter(&b);double cold=1e6*(b.QuadPart-a.QuadPart)/freq.QuadPart;unsigned coldreads=c.reads;
 c.reads=0;QueryPerformanceCounter(&a);for(unsigned i=0;i<1000;i++){int next=rc_effect_evaluate_memo(p,&in,memo,ranges,128,&count,&hit);if(next!=status||!hit)return 10;}QueryPerformanceCounter(&b);
 printf("{\"status\":%d,\"ranges\":%zu,\"memo_bytes\":%zu,\"cold_us\":%.3f,\"cold_reads\":%u,\"hit_us\":%.3f,\"hit_reads\":%.1f}\n",status,count,rc_effect_memo_size(),cold,coldreads,1e3*(b.QuadPart-a.QuadPart)/freq.QuadPart,(double)c.reads/1000);
 for(size_t i=0;i<count;i++)printf("range kind%u set%u binding%u begin%llu size%llu\n",ranges[i].kind,ranges[i].set,ranges[i].binding,(unsigned long long)ranges[i].begin,(unsigned long long)ranges[i].size);
 free(memo);free(in.workspace);rc_effect_free(p);free(spv);free(bytes);return 0;
}
