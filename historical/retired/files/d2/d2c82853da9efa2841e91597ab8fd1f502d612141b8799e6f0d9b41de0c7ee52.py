from pathlib import Path
import difflib
base = Path('build/private-segmented-transfer-probe')
patch = []

def update(name, fn):
    source = Path(name)
    old = source.read_text(encoding='utf-8')
    new = fn(old)
    dest = base / name
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_text(new, encoding='utf-8', newline='\n')
    patch.extend(difflib.unified_diff(old.splitlines(keepends=True), new.splitlines(keepends=True), 'a/'+name, 'b/'+name))

def once(s, old, new):
    assert s.count(old) == 1, (s.count(old), old[:130])
    return s.replace(old,new,1)

witness = '''typedef struct {
    uint64_t copies, clears, legs, bytes, partial, mirror_twin;
} VkBufferTransferProbeStats;'''


def header(s):
    old = 'typedef struct VkExecBufferTransfer VkExecBufferTransfer;'
    return once(s, old, old + '\n' + witness + '\nvoid vk_exec_buffer_transfer_probe_arm(int arm);\nVkBufferTransferProbeStats vk_exec_buffer_transfer_probe_stats(void);')


def xfer(s):
    s = once(s, 'static void buffer_transfer_leg_release(BufferTransferLeg *leg) {', '''static int buffer_transfer_probe;
static VkBufferTransferProbeStats buffer_transfer_stats;

void vk_exec_buffer_transfer_probe_arm(int arm) {
    // Only the native probe enables these counters, at a fence after all preceding probe copies.
    if (arm) buffer_transfer_stats = (VkBufferTransferProbeStats){0};
    __atomic_store_n(&buffer_transfer_probe, arm, __ATOMIC_RELEASE);
}

VkBufferTransferProbeStats vk_exec_buffer_transfer_probe_stats(void) {
    return (VkBufferTransferProbeStats){
        .copies=__atomic_load_n(&buffer_transfer_stats.copies,__ATOMIC_RELAXED),
        .clears=__atomic_load_n(&buffer_transfer_stats.clears,__ATOMIC_RELAXED),
        .legs=__atomic_load_n(&buffer_transfer_stats.legs,__ATOMIC_RELAXED),
        .bytes=__atomic_load_n(&buffer_transfer_stats.bytes,__ATOMIC_RELAXED),
        .partial=__atomic_load_n(&buffer_transfer_stats.partial,__ATOMIC_RELAXED),
        .mirror_twin=__atomic_load_n(&buffer_transfer_stats.mirror_twin,__ATOMIC_RELAXED),
    };
}

static void buffer_transfer_leg_release(BufferTransferLeg *leg) {''')
    s = once(s, '''    transfer->recorded = 1;
    vk_gpu_gap_note(copy ? VK_GAP_COPY_B2B : VK_GAP_CLEAR_BUF, transfer->size);''', '''    transfer->recorded = 1;
    int probe = __atomic_load_n(&buffer_transfer_probe, __ATOMIC_ACQUIRE);
    uint64_t bytes = 0, twins = 0;
    vk_gpu_gap_note(copy ? VK_GAP_COPY_B2B : VK_GAP_CLEAR_BUF, transfer->size);''')
    s = once(s, '''                vkCmdFillBuffer(ex->cb, twin, leg->destination.offset, leg->size, transfer->value);
                ex->recorded++;''', '''                vkCmdFillBuffer(ex->cb, twin, leg->destination.offset, leg->size, transfer->value);
                if (probe) twins++;
                ex->recorded++;''')
    s = once(s, '''        vk_mem_count(leg->destination.cls, VK_MUSE_GPU_WRITE, leg->size);
        ex->recorded++;
    }
    resource_effects_buffers_commit();''', '''        vk_mem_count(leg->destination.cls, VK_MUSE_GPU_WRITE, leg->size);
        if (probe) bytes += leg->size;
        ex->recorded++;
    }
    if (probe) {
        uint64_t *commands = copy ? &buffer_transfer_stats.copies : &buffer_transfer_stats.clears;
        __atomic_fetch_add(commands, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&buffer_transfer_stats.legs, transfer->count, __ATOMIC_RELAXED);
        __atomic_fetch_add(&buffer_transfer_stats.bytes, bytes, __ATOMIC_RELAXED);
        __atomic_fetch_add(&buffer_transfer_stats.partial, bytes < transfer->size, __ATOMIC_RELAXED);
        __atomic_fetch_add(&buffer_transfer_stats.mirror_twin, twins, __ATOMIC_RELAXED);
    }
    resource_effects_buffers_commit();''')
    return s


def fixture(s):
    s = once(s, 'typedef struct VkExecBufferTransfer VkExecBufferTransfer;', 'typedef struct VkExecBufferTransfer VkExecBufferTransfer;\n' + witness)
    s = once(s, '    VkExec ex={7,71,0};', '    VkExec ex={7,71,0};\n    vk_exec_buffer_transfer_probe_arm(1);')
    s = once(s, '    finish(1);assert(done==3);', '''    finish(1);assert(done==3);
    VkBufferTransferProbeStats stats=vk_exec_buffer_transfer_probe_stats();
    assert(stats.copies==1 && !stats.clears && stats.legs==3 && stats.bytes==12 && stats.partial==1 && !stats.mirror_twin);''')
    s = once(s, '    finish(0);assert(!done);', '''    finish(0);assert(!done);
    stats=vk_exec_buffer_transfer_probe_stats();
    assert(stats.copies==1 && stats.clears==1 && stats.legs==5 && stats.bytes==24 && stats.partial==2 && stats.mirror_twin==1);''')
    s = once(s, '    finish(0);windows[3].mapping--;', '''    finish(0);windows[3].mapping--;
    stats=vk_exec_buffer_transfer_probe_stats();
    assert(stats.legs==5 && stats.bytes==24); // Rejected pre-emission plans are absent from the witness.
    vk_exec_buffer_transfer_probe_arm(0);''')
    return s


def probe(s):
    a = '// VRAM mirror (vk_memory.c; skipped in import mode):'
    s = once(s,a,(base/'native_probe.c').read_text()+a)
    a = '    int t2t_only = t2t_probe && !strcmp(t2t_probe, "1");'
    s = once(s,a,a+'''\n    const char *segmented_probe = cfg_get("NX2NAVI_PROBE_SEGMENTED_BUFFER_TRANSFER");
    int segmented_only = segmented_probe && !strcmp(segmented_probe,"1");''')
    a = '''    if (fallback_only) {
        bad = test_required_fallbacks(b, guest);'''
    s = once(s,a,'''    if (segmented_only) {
        bad = test_segmented_buffer_transfer(b, guest);
    } else if (fallback_only) {
        bad = test_required_fallbacks(b, guest);''')
    a = '    long errors = vk_validation_errors_total();\n    if (fallback_only) {'
    return once(s,a,'''    long errors = vk_validation_errors_total();
    if (segmented_only) {
        printf("probe-vkexec: ordered segmented buffer transfer %s (%ld validation errors)\\n", bad || errors ? "FAILED" : "passed", errors);
        return bad || errors;
    }
    if (fallback_only) {''')

update('runtime/vk_exec.h',header)
update('runtime/vk_exec_xfer.c',xfer)
update('runtime/vk_exec_probe.c',probe)
update('tests/ordered_buffer_transfer_check.py',fixture)
(base/'reviewed.patch').write_bytes(''.join(patch).encode('utf-8'))
