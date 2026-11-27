"""Relink the normal parent with a focused old/new authored table prefix probe."""

from hashlib import sha256
from pathlib import Path
import runpy
import sys


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
STAGER = BUILD / 'resource-core-hybrid-compute-part-residency/focused-native/stage.py'
FIXTURE = BUILD / 'resource-core-hybrid-immutable-compat-pool/focused-native/mutation.inc'
replace = runpy.run_path(str(STAGER))['replace']


def fixture(out, original, payloads):
    del out
    probe_code = FIXTURE.read_text(encoding='utf-8')
    start = probe_code.index('static const tex_t *focus_replacement;')
    stop = probe_code.index('static int focused_unnamed_pool_test', start)
    probe_code = probe_code[:start] + '''static const GfxBackend *focus_backend;
static const tex_t *focus_replacement;
static dpool_t focus_pool;
static unsigned focus_cuts, focus_handed;

void nvnp_nvnTexturePoolInitialize(Cpu *);
void nvnp_nvnTexturePoolRegisterTexture(Cpu *);
void nvnp_nvnTexturePoolFinalize(Cpu *);
#include "nvn_texture_pool_publication.h"

static void focus_register(unsigned cell, const tex_t *texture) {
    Cpu cpu = {0};
    cpu.x[0] = (uintptr_t)&focus_pool;
    cpu.x[1] = cell;
    cpu.x[2] = (uintptr_t)texture;
    nvnp_nvnTexturePoolRegisterTexture(&cpu);
}

int focused_named_pressure(uint64_t program, uint32_t opcode) {
    return focus_program && program == focus_program && opcode == OP_DISPATCH_IND && ++focus_cuts == 2;
}

void focused_named_handoff(uint64_t program, uint64_t point) {
    if (!focus_program || program != focus_program || focus_handed++) return;
    uint32_t blue[32 * 32];
    for (unsigned i = 0; i < sizeof blue / sizeof blue[0]; i++) blue[i] = 0xffff0000;
    if (nvn_swizzle(&focus_replacement->d, 0, 0, blue, 32 * 4, focus_replacement->mem))
        rt_fatal("probe-vkexec: replacing historical guest bytes failed");
    focus_backend->guest_written((uintptr_t)focus_replacement->mem, focus_replacement->L.size);
    focus_register(FOCUS_LEFT, focus_replacement);
    rt_log("probe-vkexec: historical cell reused after queue point=%llu", (unsigned long long)point);
}

''' + probe_code[stop:]
    probe_code = replace(probe_code, 'for (unsigned i = 0; i < 3; i++) {', 'for (unsigned i = 0; i < 2; i++) {')
    probe_code = replace(probe_code, '''    vk_texture_register(FOCUS_LEFT, &textures[0], NULL);
    vk_texture_register(FOCUS_RIGHT, &textures[1], NULL);''',
        '''    textures[2] = textures[0];
    textures[2].serial = nvn_new_serial();
    Cpu cpu = {0};
    cpu.x[0] = (uintptr_t)&focus_pool;
    cpu.x[1] = (uintptr_t)&pool;
    cpu.x[3] = 32;
    nvnp_nvnTexturePoolInitialize(&cpu);
    CHECK(cpu.x[0], "open named fixture texture pool");
    const dpool_t *token = nvn_texture_pool_publication_record(&focus_pool);
    CHECK(nvn_texture_pool_publication_token(token), "record actual authored pool incarnation");
    focus_register(FOCUS_LEFT, &textures[0]);
    focus_register(FOCUS_RIGHT, &textures[1]);''')
    probe_code = replace(probe_code, 'uint8_t *destinations[2] = {pool.mem + 0x40000, pool.mem + 0x50000};',
        'uint8_t *destinations[3] = {pool.mem + 0x40000, pool.mem + 0x50000, pool.mem + 0x60000};')
    probe_code = replace(probe_code, 'uint8_t *next = put(stream, OP_BEGIN, NULL, 0);',
        '''uint8_t *next = put(stream, OP_BEGIN, NULL, 0);
    const p_set_pool image_table = {.pool = token};
    next = put(next, OP_SET_TEX_POOL, &image_table, sizeof image_table);''')
    assert probe_code.count('phase < 2; phase++') == 2
    probe_code = probe_code.replace('phase < 2; phase++', 'phase < 3; phase++')
    probe_code = replace(probe_code, '    focus_program = program.serial;',
        '''    focus_backend = backend;
    focus_program = program.serial;''')
    probe_code = replace(probe_code, '    CHECK(focus_cuts == 2, "one original recording observed both descriptor cuts");',
        '''    CHECK(focus_handed == 1, "the original prefix handed exactly once");
    nvn_texture_pool_publication_ref(token, -1);
    cpu.x[0] = (uintptr_t)&focus_pool;
    nvnp_nvnTexturePoolFinalize(&cpu);''')
    probe_code = replace(probe_code, 'changed_cell && !phase', 'changed_cell && phase < 2')
    probe_code = replace(probe_code, 'changed_cell && phase)', 'changed_cell && phase == 2)')
    probe_code = replace(probe_code, 'immutable unnamed pool checked 64 exact RGBA values and 32 unchanged-cell controls',
        'historical named pool checked 96 exact RGBA values and 48 unchanged-cell controls')
    payloads['runtime/focused_unnamed_pool.inc'] = probe_code.encode()
    shader = (BUILD.parent / 'runtime/pool_dispatch_probe_spv.h').read_bytes()
    payloads['runtime/focused_unnamed_pool_spv.h'] = shader
    probe = original('vk_exec_probe.c')
    anchor = 'int probe_vkexec(void) {'
    probe = replace(probe, anchor, '#include "focused_unnamed_pool.inc"\n\n' + anchor)
    anchor = '    uint8_t *guest = (uint8_t *)(uintptr_t)heap;'
    probe = replace(probe, anchor, anchor + '''
    if (rt_knob("PROBE_POOL_DISPATCH", "0") == 1) {
        int bad = focused_unnamed_pool_test(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }''')
    payloads['runtime/vk_exec_probe.c'] = probe.encode()
    draw = original('vk_exec_draw.c')
    draw = replace(draw, 'void vk_exec_draw_prefix_ready(VkExec *ex, uint64_t queue_point) {',
        '''void focused_named_handoff(uint64_t program, uint64_t point);
int focused_named_pressure(uint64_t program, uint32_t opcode);

void vk_exec_draw_prefix_ready(VkExec *ex, uint64_t queue_point) {''')
    draw = replace(draw, '    draw->table_prefix = TABLE_PREFIX_READY;',
        '''    draw->table_prefix = TABLE_PREFIX_READY;
    focused_named_handoff(ex->prog ? ex->prog->serial : 0, queue_point);''')
    draw = replace(draw, '''    const uint32_t pressure = __atomic_load_n(&sampler_descriptor_pressure, __ATOMIC_ACQUIRE);
    if (!pressure || opcode == OP_UPDATE_UB || !ex->prog || ex->dc->table_prefix == TABLE_PREFIX_READY) return 1;''',
        '''    if (opcode == OP_UPDATE_UB || !ex->prog || ex->dc->table_prefix == TABLE_PREFIX_READY) return 1;
    const int force = focused_named_pressure(ex->prog->serial, opcode);
    const uint32_t pressure = __atomic_load_n(&sampler_descriptor_pressure, __ATOMIC_ACQUIRE) | (force ? 2 : 0);
    if (!pressure) return 1;''')
    draw = replace(draw, '    if (sampler_sets_available(limit) >= (fallback ? 3 : 1)) {',
        '    if (!force && sampler_sets_available(limit) >= (fallback ? 3 : 1)) {')
    payloads['runtime/vk_exec_draw.c'] = draw.encode()
    sample = original('texture_table_sample.inc')
    if CORRECTED:
        correction = BUILD / 'resource-core-hybrid-historical-table-proven/compose.py'
        sample = runpy.run_path(str(correction))['correct_sample'](sample)
    sample = replace(sample,
        '''    if (!selected || selected->finalized || selected->handle.id != registration || !held || !held->material)
        return 0;''',
        '''    if (!selected || selected->finalized || selected->handle.id != registration || !held || !held->material) {
        rt_log("probe-vkexec: prefix eligibility cell=%u selected=%u older=%u matches=%u held=%u material=%u",
            cell, selected != NULL, selected && selected->finalized, selected && selected->handle.id == registration,
            held != NULL, held && held->material);
        return 0;
    }''')
    sample = replace(sample,
        '    return entry && entry->t.serial == selected->descriptor.serial && !entry->released && !entry->superseded &&',
        '''    const typeof(ordinary_path) before = ordinary_path;
    const int exact = entry && entry->t.serial == selected->descriptor.serial && !entry->released && !entry->superseded &&''')
    sample = replace(sample,
        ('        entry->material->resident.instance == held->material->use.instance && source_binding_current(entry);' if CORRECTED else
         '        entry->material->resident.image == image && source_binding_current(entry);'),
        ('''        entry->material->resident.instance == held->material->use.instance;
''' if CORRECTED else '''        entry->material->resident.image == image;
''') + '''
    const int current = exact && source_binding_current(entry);
    rt_log("probe-vkexec: prefix eligibility cell=%u exact=%u current=%u entry=%u serial=%u same_material=%u "
           "unordered=%llu stamp=%llu feedback=%llu mapping=%llu protection=%llu registry=%llu "
           "scope=%llu unchecked=%llu race=%llu",
        cell, exact, current, entry != NULL, entry && entry->t.serial == selected->descriptor.serial,
        entry && entry->material && entry->material->resident.instance == held->material->use.instance,
        (unsigned long long)(ordinary_path.unordered - before.unordered),
        (unsigned long long)(ordinary_path.stamp - before.stamp),
        (unsigned long long)(ordinary_path.feedback - before.feedback),
        (unsigned long long)(ordinary_path.mapping - before.mapping),
        (unsigned long long)(ordinary_path.protection - before.protection),
        (unsigned long long)(ordinary_path.registry - before.registry),
        (unsigned long long)(ordinary_path.scope - before.scope),
        (unsigned long long)(ordinary_path.unchecked - before.unchecked),
        (unsigned long long)(ordinary_path.race - before.race));
    return current;''')
    payloads['runtime/texture_table_sample.inc'] = sample.encode()
    payloads['runtime/vk_texture.c'] = original('vk_texture.c').encode()
    return sha256(probe_code.encode()).hexdigest(), {'authored_pool_dispatch': sha256(shader).hexdigest()}


CORRECTED = '--corrected' in sys.argv


if __name__ == '__main__':
    if CORRECTED:
        sys.argv.remove('--corrected')
    source = STAGER.read_text(encoding='utf-8')
    start = source.index('def fixture(')
    stop = source.index('def archive_roots(', start)
    source = source[:start] + source[stop:]
    source = replace(source, "UNITS = {'vk_exec.c', 'vk_exec_probe.c', 'vk_pipeline.c'}",
                             "UNITS = {'vk_exec_draw.c', 'vk_exec_probe.c', 'vk_texture.c'}")
    source = replace(source, "compiled = json.loads(manifest_bytes)['compile']['vk_pipeline.c']",
                             "compiled = json.loads(manifest_bytes)['compile']['vk_exec_draw.c']")
    source = replace(source, '("stage.py", "run.py", "residency.inc", "dispatch.inc")', '("stage_history.py",)')
    suffix = '-corrected' if CORRECTED else '-gate'
    source = replace(source, "('pin-' + args.expected_sha256[:16])", f"('pin-' + args.expected_sha256[:16] + {suffix!r})")
    source = replace(source, "('driver-' + args.expected_sha256[:8])", f"('driver-' + args.expected_sha256[:8] + {suffix!r})")
    exec(compile(source, str(STAGER), 'exec'), {'__file__': __file__, '__name__': '__main__', 'fixture': fixture})

