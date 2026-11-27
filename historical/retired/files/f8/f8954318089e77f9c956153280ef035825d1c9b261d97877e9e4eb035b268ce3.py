from pathlib import Path
from hashlib import sha256
import json, subprocess
work=Path.cwd()
repo=work/'build'
scene=repo/'resource-core-hybrid-scene-parts'
prefix=scene/'descriptor-prefix-60e58dbb'
base=repo/'resource-core-hybrid-transfer/baseline-60e58dbb/runtime'
table=repo/'resource-core-hybrid-12c/table-source/runtime'
table_parent=repo/'resource-core-hybrid-12b/inputs/runtime'
part=scene/'rebase-60e58dbb/lane/runtime'
out=prefix/'companion-syntax'
rt=out/'runtime'
rt.mkdir(parents=True,exist_ok=True)
modified={f.name:f for f in part.iterdir()}
modified.update({f.name:f for f in (prefix/'lane/runtime').iterdir()})
all_table={f.name:f for f in table_parent.iterdir()}
all_table.update({f.name:f for f in table.iterdir()})
receipt={}
for name, shared in sorted(modified.items()):
 own=all_table.get(name)
 old=base/name
 if own and (not old.exists() or own.read_bytes()!=old.read_bytes()):
  r=subprocess.run(['git','merge-file','-p',str(own),str(old),str(shared)],capture_output=True)
  if r.returncode:
   (out/f'{name}.conflicts.txt').write_bytes(r.stdout+r.stderr)
   print(name,'conflict',r.returncode)
   continue
  fused=r.stdout
 else: fused=shared.read_bytes()
 (rt/name).write_bytes(fused)
 receipt[name]=sha256(fused).hexdigest()
(out/'composition.json').write_text(json.dumps(receipt,indent=2)+'\n')

from pathlib import Path
from hashlib import sha256
import re,json
p=Path('build/resource-core-hybrid-scene-parts/descriptor-prefix-60e58dbb/companion-syntax')
f=p/'vk_exec.c.conflicts.txt'
s=f.read_text()
both=[
'''    void **pin_leases;
    const tex_t *target_pins[9];''',
'''        if (!lease) nvn_descriptor_pool_publication_stream((const op_hdr *)copy, NULL, 1);
        c->pin_leases[k - from] = lease;''',
'''    cont_drop_target_pins(c);
    if (c->has_st) continuation_pool_refs(c->st, -1);
    for (int k = 0; k < c->n; k++) {
        if (c->pin_leases[k]) nvn_record_release_pins(c->pin_leases[k]);
        else nvn_descriptor_pool_publication_stream((const op_hdr *)(uintptr_t)c->h[k], NULL, -1);''',
'''            exec_pool_refs(ex, 1);
            if (c->has_st) {
                st_swap(ex, c->st);
                // The installed targets remain the active state until another capture or submission entry.
                cont_drop_target_pins(c);''',
'''                    cont_save_state(c, ex);''',
'''                if (c->has_st) continuation_pool_refs(c->st, -1);
                cont_drop_target_pins(c);''',
'''            cont_save_state(cont, ex);'''
]
it=iter(both)
s,n=re.subn(r'^<<<<<<< [^\n]*\n.*?^>>>>>>> [^\n]*',lambda m:next(it),s,flags=re.M|re.S)
assert n==len(both)
s=s.replace('if (c->has_st) nvn_sampler_publication_ref(cont_sampler(c->st), -1);','if (c->has_st) continuation_pool_refs(c->st, -1);')
s=s.replace('    nvn_sampler_publication_ref(ex->samp_pool, 1);\n    c->has_st = 1;', '    exec_pool_refs(ex, 1);\n    c->has_st = 1;')
assert 'cont_sampler(' not in s
path=p/'runtime/vk_exec.c'
path.write_text(s,encoding='utf8',newline='')
receipt_path=p/'composition.json'
r=json.loads(receipt_path.read_text())
r['vk_exec.c']=sha256(path.read_bytes()).hexdigest()
receipt_path.write_text(json.dumps(r,indent=2)+'\n')

from pathlib import Path
from hashlib import sha256
import json
p=Path('build/resource-core-hybrid-scene-parts/descriptor-prefix-60e58dbb/companion-syntax')
old=Path('build/resource-core-hybrid-12b/inputs/runtime')
r=p/'runtime'
def edit(s, a, b):
 assert s.count(a)==1,(a,s.count(a))
 return s.replace(a,b)
e='vk_exec.c'
n='nvn_api_cmd.c'
h='nvn_texture_pool_publication.h'
new={}
s=(r/e).read_text()
s=edit(s,'        if (!run_op(h->op)) { *why = GE_RUN, *end_op = h->op; break; }','''        if (!run_op(h->op) || nvn_texture_pool_command_ordered(h->op, a)) {
            *why = GE_RUN, *end_op = h->op;
            break;
        }''')
s=edit(s,'''static const op_hdr *group_start(VkExec *ex, const op_hdr *h, int depth, const NvnRecordPlan *plan) {
    const op_hdr *end;''','''static const op_hdr *group_start(VkExec *ex, const op_hdr *h, int depth, const NvnRecordPlan *plan) {
    // A named table can require real queue progress at its original draw. Its draws remain on the ordered owner.
    if (nvn_texture_pool_publication_token(ex->tex_pool)) return h;
    const op_hdr *end;''')
s=edit(s,'''        vk_exec_effects_recorded(g->effects[effect_index],0);''','''        if (vk_exec_draw_prefix_requested(ex)) rt_fatal("vk: named descriptor prefix escaped to a replay worker");
        vk_exec_effects_recorded(g->effects[effect_index],0);''')
new[e]=s
s=(r/n).read_text()
s=edit(s,'''static void span_add(span_list *s, const op_hdr *h, size_t at) {
    uint32_t kind = nvn_record_op_class(h->op);''','''static uint32_t replay_span_class(uint32_t opcode, const void *payload) {
    return nvn_texture_pool_command_ordered(opcode, payload) ? NVN_PLAN_SERIAL : nvn_record_op_class(opcode);
}

static void span_add(span_list *s, const op_hdr *h, const void *payload, size_t at) {
    const uint32_t kind = replay_span_class(h->op, payload);''')
s=edit(s,'            span_add(spans, &h, at);','            span_add(spans, &h, p + at + sizeof h, at);')
s=edit(s,'            if (nvn_record_op_class(h->op) != s->kind) rt_fatal("nvn: replay plan operation mismatch");','            if (replay_span_class(h->op, nvn_op_payload(h)) != s->kind) rt_fatal("nvn: replay plan operation mismatch");')
new[n]=s
s=(old/h).read_text()
s=edit(s,'int nvn_texture_pool_publication_token(const dpool_t *);','''int nvn_texture_pool_publication_token(const dpool_t *);
static inline int nvn_texture_pool_command_ordered(uint32_t opcode, const void *payload) {
    return opcode == OP_SET_TEX_POOL && nvn_texture_pool_publication_token(((const p_set_pool *)payload)->pool);
}''')
new[h]=s
receipt_path=p/'composition.json'
receipt=json.loads(receipt_path.read_text())
for name, contents in new.items():
 f=r/name
 f.write_text(contents,encoding='utf-8',newline='')
 receipt[name]=sha256(f.read_bytes()).hexdigest()
receipt_path.write_text(json.dumps(receipt,indent=2)+'\n')

from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json, os, subprocess
here=Path.cwd()/'build/resource-core-hybrid-scene-parts'
p=here.parent/'resource-core-hybrid-transfer'
original=p/'baseline-60e58dbb/runtime'
base=here/'rebase-60e58dbb/lane/runtime'
prefix=here/'descriptor-prefix-60e58dbb'
capture=json.loads((here.parent/'compatibility-9e33-current-allocator/input-manifest.json').read_text())
template=capture['compile']['vk_texture.c']
source=Path(template[-1]).parent
env=dict(os.environ,PATH=str(Path(template[0]).parent)+os.pathsep+os.environ['PATH'])
def verify(name, updates):
 dest=here/name
 dest.mkdir(exist_ok=True)
 roots=[{'type':'file','name':str(source/f.name),'external-contents':str(f)} for f in sorted(updates.values())]
 overlay=dest/'overlay.json'
 overlay.write_text(json.dumps({'version':0,'use-external-names':False,'case-sensitive':False,'roots':roots}))
 units=sorted({f for f in updates if f.endswith('.c') and Path(f) in set(Path(x) for x in units_names)})
 def run(f):
  args=capture['compile'].get(f,template).copy()
  args[args.index('-ivfsoverlay')+1]=str(overlay)
  i=args.index('-o')
  args[i:i+2]=['-fsyntax-only']
  args.remove('-c')
  args[-1]=str(source/f)
  subprocess.run(args,cwd=dest,env=env,check=True)
 with ThreadPoolExecutor(max_workers=2) as pool: list(pool.map(run,units))
 report={'status':'syntax passed','units':units,'source_hashes':{k:sha256(v.read_bytes()).hexdigest() for k,v in updates.items() if (here in v.parents)}}
 if name.endswith('companion-stub'): report['status']='syntax passed with declaration-compatible sampler stub only'
 (dest/'source-check.json').write_text(json.dumps(report,indent=2)+'\n')
 print(name,units,flush=True)
units_names='vk_backend.c vk_sync.c vk_usnap.c vk_exec.c vk_exec_draw.c vk_exec_xfer.c vk_texture.c resource_command_effects.c nvn_api_cmd.c'.split()
updates={f.name:f for f in original.iterdir() if f.is_file()}
for layer in (here.parent/'resource-core-hybrid-12b/inputs/runtime',here.parent/'resource-core-hybrid-12c/table-source/runtime',prefix/'companion-syntax/runtime'):
 updates.update({f.name:f for f in layer.iterdir() if f.is_file()})
verify('syntax-12c-companion', updates)


