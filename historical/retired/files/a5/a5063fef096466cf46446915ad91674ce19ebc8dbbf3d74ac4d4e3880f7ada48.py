from difflib import unified_diff
from pathlib import Path

private = Path("build/private-ordered-buffer-transfer-migration")
rel = "tests/ordered_buffer_transfer_check.py"
before = Path(rel).read_bytes().decode("utf-8")
text = before.replace("\r\n", "\n")
def change(old,new):
    global text
    assert text.count(old)==1,old
    text=text.replace(old,new)

change('end = xfer.index("static void copy_b2b(", begin)', 'end = xfer.index("// ---- texture clears", begin)')
change('    uint64_t addr,size,fence;\n    int back,gpu_only,cpu_visible;', '    uint64_t addr,size;\n    int back,gpu_only;')
change('static RcRegistryResult vk_mem_span_native_input(uint64_t address,uint64_t size,int clamp,VkMemSpan *out,\n                                                 VkMemSpanCapture **capture) {\n    assert(clamp&&size&&!*capture);',
'''enum { VK_MEM_MIRROR_IMPORT = 1 };
static RcRegistryResult vk_mem_span_prepare_native_input(uint64_t address,uint64_t size,int clamp,int mirror_policy,
                                                         VkMemSpan *out,VkMemSpanCapture **capture) {
    assert(clamp&&size&&!*capture&&mirror_policy==VK_MEM_MIRROR_IMPORT);''')
change('static RcRegistryResult vk_texture_alias_buffer_capture(const VkMemSpan *span, uint64_t address, uint64_t size,\n    VkTextureAliasRead **out, VkTextureAliasFailure *failure) {\n    assert(span->buffer && !*out && size == 4 && failure);',
'''static RcRegistryResult vk_texture_alias_buffer_capture(const VkMemSpanCapture *capture, const VkMemSpan *span,
    uint64_t address, uint64_t size, VkTextureAliasRead **out, VkTextureAliasFailure *failure) {
    assert(capture->recorded==0 && capture->window->buffer==span->buffer && capture->address==address);
    assert(span->buffer && !*out && size == 4 && failure);''')
change('    assert(count==1&&(visible==0||visible==1));', '    assert(count==1 && visible==!lookup(parts->address)->mirror);')
change('    assert(effects.raw&&address>=64&&count&&(visible==0||visible==1));return 1;', '    assert(effects.raw&&address>=64&&count&&visible==!lookup(address)->mirror);return 1;')
change('    Range *r=p;assert(r->provider&&r->fence==7&&r->size&&!r->gpu_only);done++;free(r);', '    Range *r=p;assert(r->provider&&r->size&&!r->gpu_only);done++;free(r);')
change('    VkExec ex={.fence=7,.cb=71,.resource_op=4};\n    vk_exec_buffer_transfer_probe_arm(1);',
'''    VkExec ex={.fence=7,.cb=71,.resource_op=4};
    const RcRegistryPosition read={7,8}, output={7,9};
    vk_exec_buffer_transfer_probe_arm(1);''')
change('        assert(callbacks[i].range->cpu_visible==(i==0)&&callbacks[i].range->back==(i!=0));',
       '        assert(callbacks[i].range->back==(i!=0));')
text = text.replace(', &copy,&plan)', ', &copy,read,&plan)')
import re
text,n=re.subn(r'(vk_exec_buffer_transfer_prepare\(OP_(?:COPY_B2B|CLEAR_BUF),&\w+),&plan\)',r'\1,read,&plan)',text)
assert n==11,n
assert text.count('vk_exec_buffer_transfer_declare(plan,&effects)') == 8
text = text.replace('vk_exec_buffer_transfer_declare(plan,&effects)','vk_exec_buffer_transfer_declare(plan,&effects,output)')
change('    puts("Ordered buffer transfer: issued prefix, retained mappings, mirror twin, handoff and cancellation passed");',
'''    reset();
    const p_clear_buf unaligned={65,4,0x12345678};
    assert(vk_exec_buffer_transfer_prepare(OP_CLEAR_BUF,&unaligned,read,&plan)==RC_REGISTRY_OK);
    assert(plan->stop==BUFFER_TRANSFER_UNALIGNED&&!plan->count&&!native_lookups);
    assert(vk_exec_buffer_transfer_declare(plan,&effects,(RcRegistryPosition){7,11})==RC_REGISTRY_STALE);
    assert(!effects.count&&!effects.raw&&!emitted);
    assert(vk_exec_buffer_transfer_declare(plan,&effects,output)==RC_REGISTRY_OK);
    buffer_transfer_record(&ex,plan);vk_exec_buffer_transfer_release(plan);plan=NULL;
    assert(!effects.count&&!effects.raw&&!effects.commits&&!pass_ends&&!pending&&!emitted&&!batches&&warnings==1);
    finish(0);

    reset();
    assert(vk_exec_buffer_transfer_prepare(OP_COPY_B2B,&copy,read,&plan)==RC_REGISTRY_OK);
    ex.resource_op++;
    assert(vk_exec_buffer_transfer_sources_prepare(&ex,plan)==RC_REGISTRY_STALE);
    assert(!effects.count&&!emitted&&!alias_owners);
    vk_exec_buffer_transfer_release(plan);plan=NULL;
    finish(0);
    puts("Ordered buffer transfer: exact position, typed no-op, issued prefix, retained mappings, mirror twin, handoff and cancellation passed");''')
if "\r\n" in before: text = text.replace("\n","\r\n")
out=private/rel
out.parent.mkdir(exist_ok=True)
out.write_bytes(text.encode("utf-8"))
(private/"tests.patch").write_bytes("".join(unified_diff(before.splitlines(True),text.splitlines(True),fromfile="a/"+rel,tofile="b/"+rel)).encode("utf-8"))
