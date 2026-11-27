"""One bounded graphics preparation trace over the verified 170aa6c3 source."""
import difflib, hashlib, json, re, shutil
from pathlib import Path

repo = Path.cwd()
base = repo/"build/next-joint-foundation-wide"
dest = repo/"build/diagnostic-next7-graphics-521-attribution"
frozen = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/base.name/"worktree-frozen"
dest.mkdir(exist_ok=True)
name = "runtime/vk_exec_draw.c"
raw = (frozen/name).read_bytes()
sha = lambda data: hashlib.sha256(data).hexdigest()
capture = json.loads((base/"live-capture.json").read_text())
verified = json.loads((base/"checkpoint-verification.json").read_text())
assert verified["exe_sha256"] == "170aa6c3c3e46bf450a0c656151fb928a58984e0775bc255954f8744fd6d0190"
assert sha(raw) == capture["worktree_paths"][name]
s = raw.decode().replace("\r\n","\n")
mask_re = re.compile(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'', re.S)
masked = mask_re.sub(lambda m: "".join("\n" if c == "\n" else " " for c in m.group()), s)

def span(fn):
    signatures = list(re.finditer(r"(?m)^(?:static )?(?:inline )?(?:VkExecGraphicsResult|int)\s+"+fn+r"\s*\([^;{}]*\)\s*\{",masked))
    assert len(signatures)==1, (fn,len(signatures))
    opening=signatures[0].end()-1
    depth=0
    for token in re.finditer(r"[{}]",masked[opening:]):
        depth += 1 if token.group()=="{" else -1
        if not depth:
            return opening,opening+token.start()+1
    raise RuntimeError(fn)

functions = dict.fromkeys("""
    graphics_byte_index_select graphics_arguments graphics_prepare_index_mirror graphics_vertices_select
    graphics_stage_select graphics_sample_admit graphics_restore_sample graphics_prepare_alias_samples
    graphics_stage_samples graphics_feedback_select graphics_device_pointers_prepare device_shader_pointers_prepare
    graphics_pipeline_ready graphics_pool_restore_member graphics_pool_missing graphics_pool_alias_prepare
    vk_exec_pool_prepare_info graphics_required_device_inputs graphics_pool_capture_indices
    graphics_pool_prepare_selected graphics_pool_prepare graphics_scratch_ready graphics_standins_ready
    graphics_descriptors_ready graphics_load_peers_prepare vk_exec_storage_phase_prepare selected_storage_writers_prepare
    graphics_draw_select vk_exec_graphics_draw_prepare
""".split(), "VK_EXEC_GRAPHICS_READY")
functions.update(prepare_draw_phase="1", graphics_compat_pool_prepare="VK_EXEC_GRAPHICS_COMPAT")
observations = {
    "selected_storage_writers_prepare": [
        ("int match = selected_storage_plan(ex, &info->bindings[i], &candidate, ordered);",
         'qa_graphics_note("selected writer layout", (uint64_t)(int64_t)match, '
         '((uint64_t)info->bindings[i].stage << 32) | info->bindings[i].binding, candidate.mapping.address, candidate.native.mirror_incarnation);'),
        ("if (mirrors) {", 'qa_graphics_note("selected writer mirror class", count, mirrors, shader != NULL, dispatch != NULL);'),
        ("RcRegistryResult captured = vk_mem_span_import_input_capture(&plan->native, &plan->mapping, &hold);",
         'qa_graphics_note("selected writer host receipt", captured, plan->mapping.address, plan->mapping.size, plan->native.selected.offset);')],
    "graphics_arguments": [
        ("RcRegistryResult selected = vk_mem_span_native_input(d->ibuf, bytes, 0, &draw->index, &draw->index_hold);",
         'qa_graphics_note("index span", selected, d->ibuf, bytes, draw->index.offset);')],
    "graphics_prepare_index_mirror": [
        ("RcRegistryResult result = vk_mem_span_prepare_native_input(index->ibuf, bytes, 0, policy, &selected, &capture);",
         'qa_graphics_note("index mirror", result, index->ibuf, bytes, policy);')],
    "graphics_stage_samples": [
        ("graphics_select_sample_locked(logical, flags, &sample, &alias, &alias_shape);",
         'qa_graphics_note("sample selected status", status, (uint64_t)stage, handle, sample.registration);'),
        ("status = vk_texture_resolve_sample_locked(logical,\n                        VK_TEXTURE_READ_REQUIRED | flags, &sample);",
         'qa_graphics_note("sample resolved status", status, (uint64_t)stage, handle, sample.registration);')],
}
edits=[]
for fn,good in functions.items():
    start,end=span(fn)
    body=s[start:end]
    repl=[]
    for m in re.finditer(r"\breturn\s+([^;]+);",masked[start:end]):
        expr=body[m.start(1):m.end(1)].strip()
        line=s[:start+m.start()].count("\n")+1
        repl.append((m.start(),m.end(),f'return qa_graphics_result("{fn}", {line}, ({expr}), {good});'))
    assert repl, fn
    for a,b,value in reversed(repl):
        body=body[:a]+value+body[b:]
    for old,new in observations.get(fn,[]):
        assert body.count(old) in (1,2),(fn,old,body.count(old))
        body=body.replace(old,old+"\n        "+new)
    if fn!="vk_exec_graphics_draw_prepare":
        edits.append((start,end,body))
        continue
    signature=re.search(r"(?m)^VkExecGraphicsResult "+fn+r"\s*\(",s)
    opening=s[signature.start():start]
    impl=opening.replace(fn,"qa_graphics_draw_prepare_impl")
    wrapper=opening+r"""{
    qa_graphics.active = opcode == OP_DRAW_IDX && ex->resource_op == 521;
    qa_graphics.count = 0;
    VkExecGraphicsResult result = qa_graphics_draw_prepare_impl(ex, opcode, payload, ordered, attempted, pending, out);
    if (qa_graphics.active && result == VK_EXEC_GRAPHICS_UNAVAILABLE) {
        const VkExecGraphicsDraw *draw = *out;
        const p_draw_idx *indices = payload;
        rt_log("vk: 521 preparation trace scene %llu op %u original %llu ordered %d result %d attempted %llu/%llu "
               "program %llu index %#llx count %d type %d native buffer %p offset %llu available %llu exact %d",
               (unsigned long long)ex->fence,opcode,(unsigned long long)ex->resource_op,ordered,result,
               (unsigned long long)attempted.scene,(unsigned long long)attempted.ordinal,
               (unsigned long long)(draw ? draw->program_serial : 0),(unsigned long long)indices->ibuf,
               indices->count,indices->itype,draw ? (void *)draw->index.buffer : NULL,
               draw ? (unsigned long long)draw->index.offset : 0,
               draw ? (unsigned long long)draw->index.avail : 0,draw && draw->exact_index);
        if (draw) {
            const GfxShader *stages[]={draw->state.vs,draw->state.ts,draw->state.fs};
            char keys[3][65]={{0}};
            for (unsigned i=0;i<3;i++) if (stages[i]) {
                const uint8_t *key=gfx_shader_key(stages[i]);
                if (key) for (unsigned j=0;j<32;j++) snprintf(keys[i]+2*j,3,"%02x",key[j]);
            }
            rt_log("vk: 521 actual selected VS %s TASK %s FS %s compatibility %d bindings %u direct samples %u pass %p "
                   "pool grant %p pointers %u pointer refusal %d",
                   keys[0],keys[1],keys[2],draw->compatibility,draw->use.info ? draw->use.info->n_bindings : 0,
                   draw->sample_count,(void *)draw->pass,(void *)draw->pool_grant,draw->pointer_count,draw->pointer_target_refused);
        }
        unsigned start = qa_graphics.count > QA_GRAPHICS_LIMIT ? qa_graphics.count - QA_GRAPHICS_LIMIT : 0;
        for (unsigned i=start;i<qa_graphics.count;i++) {
            const QaGraphicsEvent *event=&qa_graphics.entries[i%QA_GRAPHICS_LIMIT];
            rt_log("vk: 521 branch %s original line %u outcome %d operands %#llx/%#llx/%#llx/%#llx",
                   event->gate,event->line,event->result,(unsigned long long)event->a,(unsigned long long)event->b,
                   (unsigned long long)event->c,(unsigned long long)event->d);
        }
    }
    qa_graphics.active=0;
    return result;
}"""
    edits.append((signature.start(),end,"static "+impl+body+"\n\n"+wrapper))
anchor="static _Thread_local DrawDescriptorGrant *descriptor_binding_grant;"
assert s.count(anchor)==1
add=r"""
enum { QA_GRAPHICS_LIMIT = 96 };
typedef struct {
    const char *gate;
    uint64_t a,b,c,d;
    unsigned line;
    int result;
} QaGraphicsEvent;
static _Thread_local struct {
    QaGraphicsEvent entries[QA_GRAPHICS_LIMIT];
    unsigned count;
    int active;
} qa_graphics;

static void qa_graphics_note(const char *gate,uint64_t a,uint64_t b,uint64_t c,uint64_t d) {
    if (qa_graphics.active)
        qa_graphics.entries[qa_graphics.count++%QA_GRAPHICS_LIMIT]=(QaGraphicsEvent){gate,a,b,c,d,0,0};
}

static int qa_graphics_result(const char *gate,unsigned line,int result,int ready) {
    if (qa_graphics.active && result!=ready)
        qa_graphics.entries[qa_graphics.count++%QA_GRAPHICS_LIMIT]=(QaGraphicsEvent){.gate=gate,.line=line,.result=result};
    return result;
}
"""
i=s.index(anchor)+len(anchor)
edits.append((i,i,"\n"+add))
for a,b,replacement in sorted(edits,reverse=True):
    s=s[:a]+replacement+s[b:]
if b"\r\n" in raw:
    s=s.replace("\n","\r\n")
staged=dest/"archive-overlay"/name
staged.parent.mkdir(parents=True,exist_ok=True)
edited=s.encode()
staged.write_bytes(edited)
patch="".join(difflib.unified_diff(raw.decode().splitlines(keepends=True),s.splitlines(keepends=True),"a/"+name,"b/"+name)).encode()
(dest/"reviewed.patch").write_bytes(patch)
spec={"label":"Bounded original DrawIndexed operation 521 manifest and input branch trace",
      "chain":[{"directory":base.name,"exe_sha256":verified["exe_sha256"],"archive_sha256":verified["archive_sha256"]}],
      "files":{name:{"original":sha(raw),"result":sha(edited),"payload":str(staged)}},"recompile":[name],
      "patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(spec,indent=2)+"\n")
for n in ("run_correctness.py","fg_companion.py","resource-path-game-stage.json","terminal_report.py"):
    shutil.copy2(base/n,dest/n)
r=dest/"run_correctness.py"
t=r.read_text()
a='r"probe graphics|graphics sample revalidation'
assert t.count(a)==1
t=t.replace(a,'r"521 preparation trace|521 actual selected|521 branch|probe graphics|graphics sample revalidation')
compile(t,str(r),"exec")
r.write_text(t)
print(dest,sha(patch))
