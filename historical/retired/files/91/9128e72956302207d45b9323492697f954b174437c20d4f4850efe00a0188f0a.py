"""Compose the original whole-depth transfer pair on the exact cap-service build."""

from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
BASE = HERE.parent / 'resource-core-hybrid-d32-transfer-custody/compose.py'
TRANSFORM = runpy.run_path(str(HERE / 'pair.py'))
replace = runpy.run_path(str(BASE))['replace']


if __name__ == '__main__':
    source = BASE.read_text(encoding='utf-8')
    source = replace(source, "PARENT = HERE.parent / 'resource-core-hybrid-compute-part-residency'",
                     "PARENT = HERE.parent / 'resource-core-hybrid-shared-retained-cap'")
    source = replace(source, "PARENT_SHA = '4849956c867b8c8ef76a287469a0c3d28dcff03cda15a8eb5a85aac3c29120ec'",
                     "PARENT_SHA = '4525f7769e4a88ee6e03fbb86b07a2f0cea60c5615b44955461b323bd6b879bf'")
    start, stop = source.index('def header('), source.index('def compose():')
    source = source[:start] + source[stop:]
    source = replace(source, '''    transforms = {'vk_native_image_plane.h': header, 'vk_native_image_plane_memory.inc': memory,
                  'vk_texture_uses.h': texture, 'vk_exec_xfer.c': xfer}''', '''    transforms = {
        'vk_native_image_plane.h': 'header', 'vk_native_image_plane_memory.inc': 'memory',
        'vk_texture_uses.h': 'texture_uses', 'vk_texture.c': 'texture', 'vk_exec_xfer.c': 'xfer',
    }''')
    source = replace(source, 'payloads[name] = transform(raw.decode()).encode()',
                     'payloads[name] = TRANSFORM[transform](raw.decode(), replace).encode()')
    source = source.replace('baseline-79fab347', 'baseline-e502f739')
    source = source.replace('baseline-4849956c', 'baseline-4525f776')
    source = source.replace('CUSTODY_', 'PAIR_').replace('PART_', 'CAP_')
    source = replace(source, "(\"NATIVE_UNITS = {'vk_exec_draw.c', 'vk_pipeline.c'}\",",
                     "(\"NATIVE_UNITS = {'resource_core_budget.c', 'vk_texture.c'}\",")
    exec(compile(source, str(BASE), 'exec'), {'__file__': __file__, '__name__': '__main__', 'TRANSFORM': TRANSFORM})
