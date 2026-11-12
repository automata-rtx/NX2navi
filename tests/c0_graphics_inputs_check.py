"""Compare production c0 updates with and without graphics-only input bookkeeping."""
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
source = (root / 'runtime/vk_exec_draw.c').read_text()
fill = source[source.index('static void c0_table('):source.index('static int c0_on(')]
update = source[source.index('static VkDescriptorBufferInfo c0_info('):source.index('// The buffer range limits,')]
harness = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <vulkan/vulkan.h>
#define VK_C0_BYTES 2048
enum { NVN_STAGE_VS, NVN_STAGE_FS, NVN_STAGE_CS, NVN_STAGE_TASK, NVN_STAGE_MESH };
typedef struct { uint64_t addr, size; } p_bind_buf;
typedef struct { p_bind_buf ssbo[5][16], ubo[5][18]; uint8_t cs_push[1024]; void *prog; } VkExec;
typedef struct {
    uint8_t c0[3][VK_C0_BYTES];
    VkBuffer c0_buf[3]; VkDeviceSize c0_off[3]; int c0_valid[3];
    struct { p_bind_buf ssbo[16], ubo[16]; uint32_t dim[3], binst; uint8_t push[1024]; } c0_in[3];
} Bank;
static Bank B;
static uint32_t c0_dim[3], c0_binst;
static int fast, allocations;
static uint8_t destination[VK_C0_BYTES], control[128];
static int c0_graphics_inputs_only(void) { return fast; }
static int find_stage(void *p, int st, const uint8_t **ctl, const uint8_t **code, uint32_t *len) {
    control[0]=(uintptr_t)p==2; *ctl=control; *code=control; *len=sizeof control; return 1;
}
static int ctl_nvn2(const uint8_t *p) { return p[0]; }
static void nvn2_cs_tables(const uint8_t *p, uint32_t *nu, uint32_t *ns) { *nu=2; *ns=3; }
static uint32_t nvn2_cs_tables_at(const uint8_t *p) { return 0x200; }
static void *scratch(VkExec *ex, uint64_t n, VkBuffer *b, VkDeviceSize *o) {
    assert(n==VK_C0_BYTES); *b=(VkBuffer)(uintptr_t)1; *o=(uint64_t)++allocations*n; return destination;
}
''' + fill + update + r'''
static uint32_t rng=0x87654321;
static uint32_t random32(void) { rng^=rng<<13; rng^=rng>>17; rng^=rng<<5; return rng; }
int main(void) {
    Bank states[2]={0}; int counts[2]={0}; VkExec ex={0};
    for(int i=0;i<20000;i++) {
        int st=i%5, slot=random32()%16;
        if(i%17==0) memset(states,0,sizeof states); // command-buffer state invalidation
        if(i%7==0) states[0].c0_valid[2]=states[1].c0_valid[2]=0; // indirect dispatch
        if(i%3) {
            ex.ssbo[st][slot].addr=((uint64_t)random32()<<12);
            ex.ssbo[st][slot].size=((uint64_t)random32()<<32)|random32();
            ex.ubo[st][slot]=(p_bind_buf){random32(),random32()};
            c0_binst=random32(); c0_dim[i%3]=random32(); ex.cs_push[i%1024]=(uint8_t)i;
        }
        ex.prog=(void *)(uintptr_t)(1+(i/9)%2);
        VkDescriptorBufferInfo results[2]; uint8_t uploaded[2][VK_C0_BYTES];
        for(fast=0;fast<2;fast++) {
            B=states[fast]; allocations=counts[fast]; memset(destination,0,sizeof destination);
            results[fast]=c0_info(&ex,st);
            // An identical second request must reuse the same range without allocating.
            int n=allocations; VkDescriptorBufferInfo again=c0_info(&ex,st);
            assert(!memcmp(&again,&results[fast],sizeof again) && allocations==n);
            states[fast]=B; counts[fast]=allocations; memcpy(uploaded[fast],destination,sizeof destination);
        }
        assert(!memcmp(results,results+1,sizeof results[0]));
        assert(!memcmp(states[0].c0,states[1].c0,sizeof states[0].c0));
        assert(!memcmp(uploaded[0],uploaded[1],sizeof uploaded[0]));
        assert(counts[0]==counts[1]);
    }
    printf("c0 inputs: 20000 paired updates, all stages, repeated inputs, resets and uploads match; %d allocations each\n",counts[0]);
}
'''
out = root / 'build/test/c0_graphics_inputs'
out.mkdir(parents=True, exist_ok=True)
c = out / 'check.c'
c.write_text(harness)
exe = out / 'check.exe'
clang = sys.argv[1] if len(sys.argv) > 1 else 'C:/msys64/ucrt64/bin/clang.exe'
subprocess.run([clang, '-std=gnu11', '-O2', str(c), '-o', str(exe)], check=True)
subprocess.run([str(exe)], check=True)
