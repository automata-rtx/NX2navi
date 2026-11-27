from pathlib import Path
import sys
d = Path('build/private-optional-mirror/runtime')
def insert(file,old,new):
    if sys.argv[1:] and file not in sys.argv[1:]: return
    p=d/file
    s=p.read_text()
    assert s.count(old)==1,(p,s.count(old))
    p.write_text(s.replace(old,new))

insert('vk.h','int vk_mem_span_record_input(VkMemSpanCapture *, const VkMemSpan *);',
'''typedef enum {
    VK_MEM_MIRROR_EXISTING,    // no new optional decision during speculative preparation
    VK_MEM_MIRROR_IMPORT,      // keep the current import for the recording scene
    VK_MEM_MIRROR_PREPARE,     // actual ordered empty native part with prior work complete
} VkMemMirrorInputPolicy;
RcRegistryResult vk_mem_span_prepare_native_input(uint64_t address, uint64_t size, int clamp, VkMemMirrorInputPolicy,
                                                  VkMemSpan *, VkMemSpanCapture **);
int vk_mem_span_record_input(VkMemSpanCapture *, const VkMemSpan *);''')
insert('vk.h','uint64_t vk_sync_handed_fence(void);',
'''uint64_t vk_sync_handed_fence(void);
// Recorder owns an empty current part. Confirm all earlier native scene parts are already done.
int vk_sync_mirror_publication_safe(uint64_t scene);''')
insert('vk_exec.h','void vk_exec_record_native_input_provider(VkExec *, VkMemSpanCapture **);',
'''void vk_exec_record_native_input_provider(VkExec *, VkMemSpanCapture **);
VkMemMirrorInputPolicy vk_exec_mirror_input_policy(const VkExec *, int ordered);''')
insert('vk_sync.c','static int progress_capacity_ready(const RcVmaDependency *dependency,',
'''int vk_sync_mirror_publication_safe(uint64_t scene) {
    return scene && scene == recording_scene && scene == cur_fence && !progress_stopped() &&
        !npart_cbs && ordinary_parts == covered_ordinary_parts && exec_sig < scene &&
        !__atomic_load_n(&held_n, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&done, __ATOMIC_ACQUIRE) >= __atomic_load_n(&issued, __ATOMIC_ACQUIRE);
}

static int progress_capacity_ready(const RcVmaDependency *dependency,''')
insert('vk_exec.c','static int graphics_opcode(uint32_t op) {',
'''VkMemMirrorInputPolicy vk_exec_mirror_input_policy(const VkExec *ex, int ordered) {
    if (!ordered || !ex || x_cur != ex || vk_exec_shared() || Q.drained != Q.out ||
        ex->resource_op != ex->resource_next + 1 ||
        !rc_registry_provisional_read_current(rc_registry_runtime(), vk_exec_resource_position()))
        return VK_MEM_MIRROR_EXISTING;
    // A worker join alone leaves both prior open command buffers and handed parts capable of reading GPA.
    return !ex->in_pass && ex->recorded == part_start && vk_sync_mirror_publication_safe(ex->fence)
        ? VK_MEM_MIRROR_PREPARE : VK_MEM_MIRROR_IMPORT;
}

static int graphics_opcode(uint32_t op) {''')
