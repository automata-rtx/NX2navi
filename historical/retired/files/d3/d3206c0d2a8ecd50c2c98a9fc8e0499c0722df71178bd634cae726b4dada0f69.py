"""Amortize native writable-range proof and only run early results at a requested writer cut."""

from hashlib import sha256
import json
from pathlib import Path
import sys


def edit(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f'Expected one source anchor: {old[:100]!r}')
    return source.replace(old, new, 1)


WRITABLE = '''typedef struct {
    uint64_t lo, hi, mapping, protection;
} CpuResultWritableRun;

// Under frz_lock. Each receipt covers only an actually queried writable native run inside one ordinary
// guest mapping region. Mapping and protection mutations have independent version stamps.
enum { CPU_RESULT_WRITABLE_RUNS = 32 };
static CpuResultWritableRun cpu_result_writable[CPU_RESULT_WRITABLE_RUNS];

static int cpu_result_native_writable(uint64_t address, uint64_t end, uint64_t mapped_end, int ordinary) {
    const uint32_t region = (uint32_t)(address >> FRZ_SHIFT);
    if (!ordinary || (end - 1) >> FRZ_SHIFT != region) {
        uint64_t native_end;
        return plat_mem_state(address, end, &native_end) == PLAT_PROT_RW && native_end >= end;
    }
    const uint64_t mapping_now = mem_mapping_region(region);
    const uint64_t protection_now = mem_protection_region(region);
    if (!mapping_now || !protection_now) return 0;
    CpuResultWritableRun *known = &cpu_result_writable[region % CPU_RESULT_WRITABLE_RUNS];
    if (address >= known->lo && end <= known->hi && known->mapping == mapping_now &&
        known->protection == protection_now) return 1;

    const uint64_t region_end = ((uint64_t)region + 1) << FRZ_SHIFT;
    const uint64_t limit = mapped_end < region_end ? mapped_end : region_end;
    const uint64_t lo = address & ~(PAGE - 1);
    uint64_t native_end;
    if (plat_mem_state(lo, limit, &native_end) != PLAT_PROT_RW || native_end < end) return 0;
    *known = (CpuResultWritableRun){lo, native_end, mapping_now, protection_now};
    return 1;
}

'''


def memory(source):
    anchor = '// A result recorded against an old mapping must not write its replacement.'
    source = edit(source, anchor, WRITABLE + anchor)
    source = edit(source, '''    if (!mem_mapping_range_unchanged(address, size, mapping)) goto invalid;
    for (uint64_t at = address; at < end;) {''', '''    if (!mem_mapping_range_unchanged(address, size, mapping)) goto invalid;
    uint64_t mapped_end = 0;
    int ordinary = 0;
    for (uint64_t at = address; at < end;) {''')
    source = edit(source, '''            region.base + region.size <= at) goto invalid;
        at = region.base + region.size;''', '''            region.base + region.size <= at) goto invalid;
        if (at == address) {
            mapped_end = region.base + region.size;
            ordinary = region.state == ST_NORMAL && end <= mapped_end;
        }
        at = region.base + region.size;''')
    return edit(source, '''    uint64_t native_end;
    if (plat_mem_state(address, end, &native_end) == PLAT_PROT_RW && native_end >= end) return 1;
protected:''', '''    if (cpu_result_native_writable(address, end, mapped_end, ordinary)) return 1;
protected:''')


def sync(source):
    source = edit(source, 'int has_commands, uint64_t *completed_queue_point) {',
                  'int has_commands, int writer_progress, uint64_t *completed_queue_point) {')
    source = edit(source, '    if (has_commands || npart_cbs || open_result_count) *tail = split_part(0, through);',
                  '    if (has_commands || npart_cbs || (writer_progress && open_result_count)) *tail = split_part(0, through);')
    return edit(source, '    results_run_prefix(vk_sync_graphics_queue_epoch(), point);', '''    // The executed-scene wait still runs the public result FIFO. An unrelated descriptor reclamation marker
    // neither advances the guest fence nor needs to assemble the host values of its prefix.
    if (writer_progress) results_run_prefix(vk_sync_graphics_queue_epoch(), point);''')


def replay(source):
    source = edit(source, 'static int exec_earlier_prefix(VkExec *ex, RcRegistryPosition through, uint64_t *point) {',
                  'static int exec_earlier_prefix(VkExec *ex, RcRegistryPosition through, int writer_progress, uint64_t *point) {')
    source = edit(source, 'vk_sync_descriptor_prefix(ex->cb, &tail, through, has_commands, point);',
                  'vk_sync_descriptor_prefix(ex->cb, &tail, through, has_commands, writer_progress, point);')
    source = edit(source, 'exec_earlier_prefix(ex, (RcRegistryPosition){read.scene, read.ordinal - 1}, point)',
                  'exec_earlier_prefix(ex, (RcRegistryPosition){read.scene, read.ordinal - 1}, 0, point)')
    return edit(source, 'if (!exec_earlier_prefix(ex, through, &point)) prefix_refusal(ex, through,',
                'if (!exec_earlier_prefix(ex, through, 1, &point)) prefix_refusal(ex, through,')


def compose(base, out):
    files = {}
    transforms = {'memory.c': memory, 'vk_exec.c': replay, 'vk_sync.c': sync,
                  'vk.h': lambda s: edit(s, 'int has_commands, uint64_t *completed_queue_point);',
                                        'int has_commands, int writer_progress, uint64_t *completed_queue_point);')}
    (out / 'runtime').mkdir(parents=True, exist_ok=True)
    for name, transform in transforms.items():
        before = (base / name).read_bytes()
        after = transform(before.decode()).encode()
        (out / 'runtime' / name).write_bytes(after)
        files[f'runtime/{name}'] = {'before': sha256(before).hexdigest(), 'after': sha256(after).hexdigest()}
    (out / 'composition-manifest.json').write_text(json.dumps({'files': files}, indent=2) + '\n')


if __name__ == '__main__':
    compose(Path(sys.argv[1]), Path(sys.argv[2]))
