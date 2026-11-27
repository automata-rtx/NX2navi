"""Small CPU-only proof using the frozen diagnostic helper and production block addressing/SHA256."""
from pathlib import Path
import argparse,importlib.util,os,subprocess

HERE=Path(__file__).resolve().parent
ROOT=HERE.parents[2]/'.worktrees/resource-path'

def function(source,name):
    start=source.index(name+'(')
    start=source.rfind('\n',0,start)+1
    body=source.index('{',start);end=body+1;depth=1
    while depth:
        depth+=(source[end]=='{')-(source[end]=='}');end+=1
    return source[start:end]+'\n'

def prepare():
    spec=importlib.util.spec_from_file_location('observer',HERE/'texture_identity_overlay_v1.py')
    m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
    production=(ROOT/'runtime/tex_deswizzle.c').read_text()
    addressing='\n'.join(function(production,n) for n in ['gob_nvn2','gob_off','nvn_bl_offset'])
    prefix=r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sha256.h"
static int rt_nvn_api_version[] = {200};
static uint64_t tick;
static uint64_t kern_now_ns(void) { return ++tick; }
static void rt_fatal(const char *s) { fprintf(stderr, "%s\n", s); abort(); }
static struct { uint64_t frames; } gfx_counters;
typedef struct { uint32_t format,width,height,depth,target,samples,swizzle_r,swizzle_g,swizzle_b,swizzle_a; } nvn_texdesc;
typedef struct {
    struct { uint64_t addr; uint8_t other[16]; } key;
    struct { nvn_texdesc d; } t;
    struct { uint32_t levels,layers,skip,gpu_owned,mirrored; } pub;
    struct { uint32_t vk; } f;
    uint64_t bytes,tid_id,tid_bytes;
    uint32_t n_up;
    int gpu_dirty,sfill,bound_to,overwritten,superseded;
    uint8_t tid_hash[32],tid_valid;
    const char *tid_status;
} Tex;
'''
    main=r'''
static Tex make_tex(uint64_t address) {
    Tex e={0};e.key.addr=address;e.t.d=(nvn_texdesc){.format=123,.width=19,.height=13,.depth=2,.target=2};
    e.pub.levels=e.pub.layers=e.pub.mirrored=1;e.bytes=4096;e.f.vk=137;return e;
}
static void hash_tex(Tex *e,const uint8_t *p,int linear,int level,int partial,int success) {
    TidUpload t=tid_begin(e,partial,1);
    tid_region(&t,p,linear?640:4096,(uint32_t)level,0,19,13,2,4,4,16,!linear,1,1);
    tid_finish(e,&t,success);
}
int main(void) {
    tid_init_done=1;tid_file=tmpfile();assert(tid_file);
    uint8_t a[4096],b[4096],linear[640];memset(a,0xa5,sizeof a);memset(b,0x5a,sizeof b);
    for(unsigned z=0;z<2;z++)for(unsigned y=0;y<4;y++)for(unsigned x=0;x<80;x++) {
        unsigned i=(z*4+y)*80+x;uint8_t v=(uint8_t)(i*37+11);
        uint64_t at=nvn_bl_offset(x,y,z,80,4,1,1);assert(at<sizeof a);
        a[at]=b[at]=linear[i]=v;
    }
    Tex x=make_tex(0x10000),y=make_tex(0x90000),z=make_tex(0x200000);
    hash_tex(&x,a,0,0,0,1);hash_tex(&y,b,0,0,0,1);hash_tex(&z,linear,1,0,0,1);
    assert(x.tid_valid&&y.tid_valid&&z.tid_valid);
    assert(!memcmp(x.tid_hash,y.tid_hash,32)&&!memcmp(x.tid_hash,z.tid_hash,32));
    assert(x.tid_bytes==640&&y.tid_bytes==640);
    b[nvn_bl_offset(17,2,1,80,4,1,1)]^=1;
    hash_tex(&y,b,0,0,0,1);assert(memcmp(x.tid_hash,y.tid_hash,32));
    hash_tex(&y,a,0,1,0,1);assert(memcmp(x.tid_hash,y.tid_hash,32));
    y.t.d.swizzle_r=2;hash_tex(&y,a,0,0,0,1);assert(memcmp(x.tid_hash,y.tid_hash,32));
    y=make_tex(2);hash_tex(&y,a,0,0,1,1);assert(!y.tid_valid&&!strcmp(y.tid_status,"partial_upload"));
    hash_tex(&y,a,0,0,0,0);assert(!y.tid_valid&&!strcmp(y.tid_status,"upload_failed_or_unhandled"));
    y.pub.gpu_owned=1;hash_tex(&y,a,0,0,0,1);assert(!y.tid_valid);
    tid_invalidate(&x,"WriteTexels_image_update");assert(!x.tid_valid);
    y=make_tex(2);TidUpload t=tid_begin(&y,0,2);tid_region(&t,linear,sizeof linear,0,0,19,13,2,4,4,16,0,0,0);
    tid_finish(&y,&t,1);assert(!y.tid_valid&&!strcmp(y.tid_status,"incomplete_regions"));
    tid_close();puts("identity canonical content/address/padding/channel/mip/invalid coverage: passed");
    return 0;
}
'''
    dest=HERE/'identity_check.c';dest.write_text(prefix+addressing+m.HELPER+main)
    return dest

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--run',action='store_true');a=p.parse_args();src=prepare()
    if a.run:
        cc=Path(os.environ.get('CC',r'C:\Users\Andrew\AppData\Local\Programs\2NX2Navi\toolchain\msys64\ucrt64\bin\clang.exe'))
        exe=HERE/'identity_check.exe';env=dict(os.environ);env['PATH']=str(cc.parent)+os.pathsep+env.get('PATH','')
        subprocess.run([str(cc),'-std=gnu11','-O1','-g','-fsanitize=undefined','-fsanitize-trap=all',
            '-I'+str(ROOT/'runtime'),str(src),str(ROOT/'runtime/sha256.c'),'-o',str(exe)],check=True,env=env)
        subprocess.run([str(exe)],check=True,env=env)
    else:print('Prepared fixture only; no compilation or execution: '+str(src))
