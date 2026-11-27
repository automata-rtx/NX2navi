"""Link only the synthetic unnamed-pool fixture onto the exact normal renderer."""

from hashlib import sha256
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
STAGER = BUILD / 'resource-core-hybrid-compute-part-residency/focused-native/stage.py'
replace = runpy.run_path(str(STAGER))['replace']


def fixture(out, original, payloads):
    del out
    synthetic = BUILD.parent / 'runtime'
    reference = (synthetic / 'vk_exec_probe.c').read_text(encoding='utf-8')
    start = reference.index('static int test_pool_dispatch(')
    end = reference.index('\nvoid nvnp_nvnCommandBufferBindProgram', start)
    check = reference[start:end]
    start = check.index('        uint64_t exact_before, exact_after;')
    end = check.index('        CHECK(b->fence_wait', start)
    check = check[:start] + check[end:]
    start = check.index('        uint64_t after = vk_exec_pool_probe_generation')
    end = check.index('        if (pointer_table', start)
    check = check[:start] + check[end:]
    check = replace(check, 'b->pool_init(&pool, &pool)', 'b->pool_init(&pool)')
    check = replace(check, 'b->pool_init(&physical,&physical) && b->pool_init(&virtual,&virtual)',
                             'b->pool_init(&physical) && b->pool_init(&virtual)')
    scaffold = '''#include "focused_unnamed_pool_spv.h"
#include "tex.h"
void vk_exec_probe_shader(const uint8_t *, const GfxShader *);
typedef struct {
    uint8_t control[2][0x880], code[2][0x80];
    prog_t program;
} ProbeSampleProgram;

'''
    payloads['runtime/focused_unnamed_pool.inc'] = (scaffold + check).encode()
    spirv = (synthetic / 'pool_dispatch_probe_spv.h').read_bytes()
    payloads['runtime/focused_unnamed_pool_spv.h'] = spirv
    probe = original('vk_exec_probe.c')
    anchor = 'int probe_vkexec(void) {'
    probe = replace(probe, anchor, '#include "focused_unnamed_pool.inc"\n\n' + anchor)
    anchor = '    uint8_t *guest = (uint8_t *)(uintptr_t)heap;'
    probe = replace(probe, anchor, anchor + '''
    if (rt_knob("PROBE_POOL_DISPATCH", "0") == 1) {
        int bad = test_pool_dispatch(b, guest, 0);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }''')
    payloads['runtime/vk_exec_probe.c'] = probe.encode()
    return sha256(check.encode()).hexdigest(), {'unnamed_pool_dispatch': sha256(spirv).hexdigest()}


if __name__ == '__main__':
    source = STAGER.read_text(encoding='utf-8')
    start = source.index('def fixture(')
    stop = source.index('def archive_roots(', start)
    source = source[:start] + source[stop:]
    source = replace(source, "UNITS = {'vk_exec.c', 'vk_exec_probe.c', 'vk_pipeline.c'}", "UNITS = {'vk_exec_probe.c'}")
    source = replace(source, "compiled = json.loads(manifest_bytes)['compile']['vk_pipeline.c']",
                             "compiled = json.loads(manifest_bytes)['compile']['vk_exec_draw.c']")
    source = replace(source, '("stage.py", "run.py", "residency.inc", "dispatch.inc")', '("stage_pool.py",)')
    exec(compile(source, str(STAGER), 'exec'), {'__file__': __file__, '__name__': '__main__', 'fixture': fixture})
