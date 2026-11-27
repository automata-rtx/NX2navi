"""Build a two-dispatch immutable pool witness on the verified normal parent."""

from hashlib import sha256
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
STAGER = BUILD / 'resource-core-hybrid-compute-part-residency/focused-native/stage.py'
replace = runpy.run_path(str(STAGER))['replace']


def fixture(out, original, payloads):
    del out
    mutation = (HERE / 'mutation.inc').read_bytes()
    shader = (BUILD.parent / 'runtime/pool_dispatch_probe_spv.h').read_bytes()
    payloads['runtime/focused_unnamed_pool.inc'] = mutation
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
    anchor = 'static VkDescriptorSet pool_sync_draw(VkExec *ex, const VkPipeInfo *info) {'
    draw = replace(draw, anchor, 'void focused_unnamed_pool_change(uint64_t program);\n\n' +
                   anchor + '\n    focused_unnamed_pool_change(ex->prog ? ex->prog->serial : 0);')
    payloads['runtime/vk_exec_draw.c'] = draw.encode()
    return sha256(mutation).hexdigest(), {'unnamed_pool_dispatch': sha256(shader).hexdigest()}


if __name__ == '__main__':
    source = STAGER.read_text(encoding='utf-8')
    start = source.index('def fixture(')
    stop = source.index('def archive_roots(', start)
    source = source[:start] + source[stop:]
    source = replace(source, "UNITS = {'vk_exec.c', 'vk_exec_probe.c', 'vk_pipeline.c'}",
                             "UNITS = {'vk_exec_draw.c', 'vk_exec_probe.c'}")
    source = replace(source, "compiled = json.loads(manifest_bytes)['compile']['vk_pipeline.c']",
                             "compiled = json.loads(manifest_bytes)['compile']['vk_exec_draw.c']")
    source = replace(source, "('pin-' + args.expected_sha256[:16])",
                             "('pin-' + args.expected_sha256[:16] + '-warm')")
    source = replace(source, "('driver-' + args.expected_sha256[:8])",
                             "('driver-' + args.expected_sha256[:8] + '-warm')")
    source = replace(source, '("stage.py", "run.py", "residency.inc", "dispatch.inc")',
                             '("stage_pool.py", "mutation.inc")')
    exec(compile(source, str(STAGER), 'exec'), {'__file__': __file__, '__name__': '__main__', 'fixture': fixture})
