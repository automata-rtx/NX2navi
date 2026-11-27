from pathlib import Path
from hashlib import sha256
import json,os,subprocess
base=Path('build/resource-core-hybrid-scene-parts/inherited-uniforms-on-12c').resolve()
src=base/'lane/runtime/vk_exec.c'
s=src.read_text()
a=s.index('static void snapshot_bindings(')
b=s.index('int vk_exec_held_ready(void)',a)
head=r'''
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
typedef struct { int stage, index; uint64_t addr, size; } p_bind_buf;
typedef struct { uintptr_t rt; p_bind_buf ubo[8][18]; uintptr_t views; } VkExec;
typedef struct Cont { struct Cont *next; int has_st; uint8_t *st; } Cont;
enum { EVO_QUEUES=16 };
#define ST_LO offsetof(VkExec, rt)
static VkExec X;
static VkExec *x_cur;
static void *rw_chunk;
static struct {Cont *head;} evq[EVO_QUEUES];
static p_bind_buf seen[16];
static int nseen;
static void collect(const p_bind_buf *b) {
 assert(nseen<(int)(sizeof seen/sizeof *seen));
 seen[nseen++]=*b;
}
'''
tail=r'''
int main(void) {
 VkExec parked={0}, blocked={0};
 parked.ubo[4][11]=(p_bind_buf){4,11,0x5000,256};
 parked.ubo[5][9]=(p_bind_buf){5,9,0x8200,192};
 blocked.ubo[1][14]=(p_bind_buf){1,14,0x9000,384};
 Cont follower={NULL,1,(uint8_t *)&blocked+ST_LO};
 Cont first={&follower,1,(uint8_t *)&parked+ST_LO};
 Cont unopened={NULL,0,NULL};
 x_cur=&X;
 X.ubo[0][3]=(p_bind_buf){0,3,0x1000,256};
 X.ubo[0][4]=(p_bind_buf){0,4,0x1800,0}; // no physical read
 evq[3].head=&first;
 evq[7].head=&unopened;
 vk_exec_snapshot_inherited(collect);
 assert(nseen==3);
 assert(seen[0].addr==0x1000 && seen[0].stage==0 && seen[0].index==3);
 assert(seen[1].addr==0x5000 && seen[1].stage==4 && seen[1].index==11 && seen[1].size==256);
 assert(seen[2].addr==0x8200 && seen[2].size==192);
 X.ubo[0][3].addr=0x3000;
 rw_chunk=&parked;
 vk_exec_snapshot_inherited(collect);
 assert(nseen==3);
 rw_chunk=NULL;
 x_cur=&parked;
 vk_exec_snapshot_inherited(collect);
 assert(nseen==3);
 x_cur=&X;
 vk_exec_snapshot_inherited(collect);
 assert(nseen==6 && seen[3].addr==0x3000 && seen[4].addr==0x5000);
 puts("exact active and parked inherited UBO slot inventory; continuation follower and worker excluded");
}
'''
f=base/'inherited-uniforms-host.c'
f.write_text(head+'\n'+s[a:b]+'\n'+tail,encoding='utf8',newline='')
tool=Path(os.environ['LOCALAPPDATA'])/'Programs/2NX2Navi/toolchain/msys64/ucrt64/bin'
env=dict(os.environ,PATH=str(tool)+os.pathsep+os.environ['PATH'])
exe=f.with_suffix('.exe')
subprocess.run([str(tool/'clang.exe'),'-std=gnu11','-Wall','-Wextra','-Werror',str(f),'-o',str(exe)],env=env,check=True)
r=subprocess.run([str(exe)],capture_output=True,text=True,env=env,check=True)
(base/'host-check.json').write_text(json.dumps({'source_sha256':sha256(src.read_bytes()).hexdigest(),
 'test_sha256':sha256(f.read_bytes()).hexdigest(),'host_fixture':r.stdout.strip(),
 'scope':'actual runtime inventory functions; no native or game claim'},indent=2)+'\n')
print(r.stdout.strip())

