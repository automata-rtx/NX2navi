from pathlib import Path
from hashlib import sha256
import json, os, subprocess
root=Path('build/resource-core-hybrid-scene-parts').resolve()
src=root/'descriptor-prefix-60e58dbb/companion-syntax/runtime'
out=root/'focused-host'
def fn(filename, signature):
 s=(src/filename).read_text()
 a=s.index(signature)
 return s[a:s.index('\n}',a)+2]
head=r'''
#include <stdint.h>
#include <stdlib.h>
#include <stddef.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
typedef struct { uint32_t op,size; } op_hdr;
typedef unsigned dpool_t;
typedef struct { const dpool_t *pool; } p_set_pool;
typedef struct { uint64_t target; } p_jump;
typedef struct { uint64_t bits; } p_set_rt;
typedef struct { p_set_rt rt; } VkExec;
typedef struct { uint64_t begin,end; uint32_t ops,draws,kind,draw_stride; } NvnRecordSpan;
typedef struct { const uint8_t *commands; size_t bytes; const NvnRecordSpan *spans; size_t nspans; } NvnRecordPlan;
typedef struct { NvnRecordSpan *v; size_t n, cap; } span_list;
enum { OP_BEGIN, OP_DRAW, OP_DRAW_IDX, OP_DRAW_IDX_IND, OP_DRAW_MESH, OP_DRAW_MESH_IND, OP_SET_RT, OP_SET_TEX_POOL,
       OP_JUMP, OP_UPDATE_UB, OP_CLEAR_COLOR, OP_CLEAR_DS, OP_END, OP_COUNT_ };
enum { NVN_PLAN_SERIAL, NVN_PLAN_RUN, NVN_PLAN_TARGET, NVN_PLAN_CLEAR, NVN_PLAN_MESH, NVN_PLAN_UPDATE };
enum { GE_RUN, GE_TARGET, GE_UB, GE_MESH, GE_LIMIT };
#define GROUP_PEEK 65536u
static struct {int mesh_fallback;} context;
static typeof(context) *vk_ctx(void) { return &context; }
static int vk_gpu_passes_capturing(void) { return 0; }
static uint32_t nvn_record_op_class(uint32_t op) {
 switch(op) {
 case OP_END:return NVN_PLAN_SERIAL;
 case OP_SET_RT:return NVN_PLAN_TARGET;
 case OP_CLEAR_COLOR:case OP_CLEAR_DS:return NVN_PLAN_CLEAR;
 case OP_DRAW_MESH:case OP_DRAW_MESH_IND:return NVN_PLAN_MESH;
 case OP_UPDATE_UB:return NVN_PLAN_UPDATE;
 default:return NVN_PLAN_RUN;
 }
}
static int run_op(uint32_t op) { return nvn_record_op_class(op)!=NVN_PLAN_SERIAL; }
static int nvn_texture_pool_publication_token(const dpool_t *token) { return (uintptr_t)token & 1; }
static const void *nvn_op_payload(const op_hdr *h) { return h + 1; }
static const op_hdr *nvn_op_next(const op_hdr *h) { return (const void *)((const uint8_t *)h+h->size); }
static void rt_fatal(const char *s) { fputs(s,stderr); abort(); }
static void *realloc_wait(void *ptr,size_t bytes,const char *name) { (void)name; return realloc(ptr,bytes); }
'''
tail=r'''
typedef struct { op_hdr h; uintptr_t p; } Cmd;
static void check(const dpool_t *token,unsigned want,const int boundary) {
 const Cmd cmd[]={{ {OP_BEGIN,sizeof(Cmd)},0},{{OP_DRAW,sizeof(Cmd)},0},
      {{OP_SET_TEX_POOL,sizeof(Cmd)},(uintptr_t)token},{{OP_DRAW_IDX,sizeof(Cmd)},0},{{OP_END,sizeof(Cmd)},0}};
 span_list spans={0};
 for (unsigned i=0;i<sizeof cmd/sizeof *cmd;i++) span_add(&spans,&cmd[i].h,&cmd[i].p,sizeof(Cmd)*i);
 NvnRecordPlan plan={(const uint8_t *)cmd,sizeof cmd,spans.v,spans.n};
 const op_hdr *raw_end=NULL, *plan_end=NULL;
 uint32_t rd=0, pd=0, raw_op=0, plan_op=0;
 int raw_reason, plan_reason;
 VkExec ex={0};
 rd=group_peek(&ex,&cmd[0].h,&raw_end,&raw_reason,&raw_op);
 assert(group_peek_plan(&ex,&plan,&cmd[0].h,&plan_end,&plan_reason,&plan_op,&pd));
 assert(raw_end==&cmd[boundary].h && rd==want && rd==pd);
 assert(raw_end==plan_end && raw_reason==GE_RUN && plan_reason==GE_RUN);
 assert(raw_op==cmd[boundary].h.op && plan_op==raw_op);
 free(spans.v);
}
int main(void) {
 check((const dpool_t *)(uintptr_t)32,2,4); // legacy pools can still share the original worker group
 check((const dpool_t *)(uintptr_t)33,1,2); // never cross the original named set
 assert(replay_span_class(OP_SET_TEX_POOL,&(p_set_pool){0})==NVN_PLAN_RUN);
 puts("planned and raw group boundaries agree for original named and legacy pools");
}
'''
functions=[('nvn_texture_pool_publication.h','static inline int nvn_texture_pool_command_ordered('),
 ('nvn_api_cmd.c','static void span_finish_draw('),('nvn_api_cmd.c','static uint32_t replay_span_class('),
 ('nvn_api_cmd.c','static void span_add('),('vk_exec.c','static uint32_t group_peek('),
 ('vk_exec.c','static int group_peek_plan(')]
test=out/'named-worker-boundaries.c'
test.write_text(head+'\n'+'\n'.join(fn(*args) for args in functions)+'\n'+tail, encoding='utf-8',newline='')
tool=Path(os.environ['LOCALAPPDATA'])/'Programs/2NX2Navi/toolchain/msys64/ucrt64/bin'
env=dict(os.environ,PATH=str(tool)+os.pathsep+os.environ['PATH'])
exe=out/'named-worker-boundaries.exe'
subprocess.run([str(tool/'clang.exe'),'-std=gnu11','-Wall','-Wextra','-Werror','-fno-strict-aliasing',str(test),'-o',str(exe)],env=env,check=True)
re=subprocess.run([str(exe)],env=env,capture_output=True,text=True,check=True)
receipt={'source_sha256':{f:sha256((src/f).read_bytes()).hexdigest() for f,_ in functions},'test_sha256':sha256(test.read_bytes()).hexdigest(),'host_fixture_stdout':re.stdout.strip(),'modeled':'actual plan construction and group boundary control with mock Vulkan state and original token identity'}
(out/'named-worker-boundaries.json').write_text(json.dumps(receipt,indent=2)+'\n')
print(re.stdout.strip())

