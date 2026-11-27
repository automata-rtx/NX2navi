"""Build the exact normal renderer with an offscreen graphics-residency witness."""

from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
STAGER = BUILD / 'resource-core-hybrid-compute-part-residency/focused-native/stage.py'
PLACED = BUILD / 'resource-core-hybrid-placed-opaque/focused-native'
ATTACHMENT = BUILD / 'resource-core-hybrid-11d/focused-native/attachment.inc'
replace = runpy.run_path(str(STAGER))['replace']


def fixture(out, original, payloads):
    from hashlib import sha256

    module, shaders = runpy.run_path(str(PLACED / 'shader.py'))['generate'](out)
    payloads['runtime/focused_placed_spv.h'] = module
    attachment = ATTACHMENT.read_text(encoding='utf-8')
    attachment = attachment[:attachment.index('// Set only for the last save-free replay')]
    draw = (PLACED / 'attachment_transfer.inc').read_text(encoding='utf-8')
    draw = draw[:draw.index('static int fp_rendered_depth(')]
    start = draw.index('static uintptr_t fp_uncertified_seed, fp_opaque_target;')
    end = draw.index('static int fp_program(', start)
    draw = draw[:start] + 'void vk_exec_probe_shader(const uint8_t *, const GfxShader *);\n\n' + draw[end:]
    scene = (HERE / 'scene.inc').read_bytes()
    helper = (HERE / 'lifecycle.inc').read_bytes()
    payloads['runtime/focused_graphics_scene.inc'] = attachment.encode() + draw.encode() + scene
    payloads['runtime/focused_graphics_lifecycle.inc'] = helper
    probe = original('vk_exec_probe.c')
    anchor = 'int probe_vkexec(void) {'
    probe = replace(probe, anchor, '#include "focused_graphics_scene.inc"\n\n' + anchor)
    anchor = '    uint8_t *guest = (uint8_t *)(uintptr_t)heap;'
    probe = replace(probe, anchor, anchor + '''
    if (rt_knob("FOCUSED_GRAPHICS_RESIDENCY", "0") == 1) {
        int bad = focused_graphics_draws(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }''')
    payloads['runtime/vk_exec_probe.c'] = probe.encode()
    pipeline = original('vk_pipeline.c')
    anchor = 'static VkPipeline graphics(const VkPipeState *s, const VkPipeInfo **info, int async, int *pending, uint32_t wait_ms,'
    pipeline = replace(pipeline, anchor, '''static void focused_graphics_selected(Pipe *, const VkPipeState *, VkPipeline, VkPipelineUse **);
''' + anchor)
    pipeline = replace(pipeline, '''    graphics_claim(p, pipe, use);
    plat_mutex_unlock(&P.lock);
    if (wait) {''', '''    graphics_claim(p, pipe, use);
    focused_graphics_selected(p, s, pipe, use);
    plat_mutex_unlock(&P.lock);
    if (wait) {''')
    payloads['runtime/vk_pipeline.c'] = pipeline.encode() + b'\n#include "focused_graphics_lifecycle.inc"\n'
    return sha256(helper + scene).hexdigest(), shaders


if __name__ == '__main__':
    source = STAGER.read_text(encoding='utf-8')
    start = source.index('def fixture(')
    stop = source.index('def archive_roots(', start)
    source = source[:start] + source[stop:]
    source = replace(source, "UNITS = {'vk_exec.c', 'vk_exec_probe.c', 'vk_pipeline.c'}",
                     "UNITS = {'vk_exec_probe.c', 'vk_pipeline.c'}")
    source = replace(source, '("stage.py", "run.py", "residency.inc", "dispatch.inc")',
                     '("stage.py", "run.py", "lifecycle.inc", "scene.inc")')
    exec(compile(source, str(STAGER), 'exec'), {'__file__': __file__, '__name__': '__main__', 'fixture': fixture})
