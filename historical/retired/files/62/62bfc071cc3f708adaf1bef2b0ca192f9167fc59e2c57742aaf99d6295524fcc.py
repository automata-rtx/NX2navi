from pathlib import Path
import difflib,hashlib,json
stage=Path("build/private-pool-index-input")
dest=stage/'batch-on-3f52161d'
dest.mkdir(exist_ok=True)
base=Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/diagnostic-next7-finite-pool-broad-fallback/archived-input/runtime')
def frag(name): return (stage/name).read_text(encoding='utf-8-sig').rstrip()
def splice(s,start,end,body):
    a=s.index(start)
    b=s.index(end,a)
    return s[:a]+body+"\n\n"+s[b:]
def draw(s):
    s=s.replace("    VkPreparedStaging readback;\n    VkBuffer buffer;","    VkBuffer buffer;",1)
    s=s.replace("    vk_staging_prepare_cancel(&snapshot->readback);\n    resource_core_vma_destroy_buffer",
                "    resource_core_vma_destroy_buffer",1)
    s=s.replace("pool_index_snapshot_create(uint64_t bytes, int host, VmaAllocationInfo *mapped)",
                "pool_index_host_snapshot_create(uint64_t bytes, VmaAllocationInfo *mapped)",1)
    s=s.replace("    if (!host) placement = (VmaAllocationCreateInfo){.usage=VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};\n","",1)
    s=s.replace("pool_index_snapshot_create(size, 1, &mapped)","pool_index_host_snapshot_create(size, &mapped)",1)
    return splice(s,"int vk_exec_pool_index_inputs_resolve(","int vk_exec_pool_index_read_word(",frag('batch-resolve.c'))
def exec_c(s):
    return splice(s,"VkSyncProgressResult vk_exec_copy_native_input(","VkMemMirrorInputPolicy vk_exec_mirror_input_policy(",frag('batch-copy.c'))
def exec_h(s):
    return splice(s,"typedef void (*VkExecNativeInputCopyRecord)", "// A copied queue/chunk state becomes",frag('batch-copy.h'))
hashes={};patch=[]
for name,fn in [('vk_exec_draw.c',draw),('vk_exec.c',exec_c),('vk_exec.h',exec_h)]:
    raw=(base/name).read_bytes()
    a=raw.decode().replace('\r\n','\n')
    b=fn((stage/'shared-on-3f52161d'/name).read_text() if name=='vk_exec_draw.c' else a)
    p=dest/name
    p.write_text(b,newline='\n')
    rel='runtime/'+name
    hashes[rel]={'input':hashlib.sha256(raw).hexdigest(),'output':hashlib.sha256(p.read_bytes()).hexdigest()}
    patch.extend(difflib.unified_diff(a.splitlines(keepends=True),b.splitlines(keepends=True),'a/'+rel,'b/'+rel))
diff=''.join(patch).encode()
(dest/'reviewed.patch').write_bytes(diff)
(dest/'hashes.json').write_text(json.dumps({'patch':hashlib.sha256(diff).hexdigest(),'sources':hashes},indent=2)+'\n')
