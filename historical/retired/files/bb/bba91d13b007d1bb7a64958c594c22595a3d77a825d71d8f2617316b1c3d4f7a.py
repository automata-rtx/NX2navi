"""Compose a test-only sample of prepared compute allocators without booting guest gameplay."""

from hashlib import sha256
import json
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
PARENT = HERE.with_name('resource-core-hybrid-area-result-cadence')
edit = runpy.run_path(str(HERE / 'compose.py'))['edit']


def main():
    manifest = json.loads((PARENT / 'input-manifest.json').read_bytes())
    runtime = PARENT / 'baseline-d2ce226d/runtime'
    sources = {}
    for name in ('vk_pipeline.c', 'vk_exec_probe.c', 'gfx_shader.c'):
        path = PARENT / 'inputs/runtime' / name
        if not path.is_file():
            path = runtime / name
        original = path.read_bytes()
        assert sha256(original).hexdigest() == manifest['effective_source_inputs']['runtime/' + name]
        sources[name] = original.decode()
    sources['vk_pipeline.c'] += '\n#include "focused_prewarm_probe.inc"\n'
    sources['gfx_shader.c'] = edit(sources['gfx_shader.c'],
        '''    snprintf(p, sizeof p, "%s/shader-cache.pack", cache_dir);
    PlatFile *h = plat_file_open(p);''', '''    const char *test_pack = getenv("NX2NAVI_PROBE_PREWARM_PACK");
    if (test_pack && *test_pack) snprintf(p, sizeof p, "%s", test_pack);
    else snprintf(p, sizeof p, "%s/shader-cache.pack", cache_dir);
    PlatFile *h = plat_file_open(p);''')
    sources['vk_exec_probe.c'] = edit(sources['vk_exec_probe.c'], '    uint64_t first = 0, last = 0;', '''    if (getenv("NX2NAVI_PROBE_PREWARM_MEMORY")) {
        extern int focused_prewarm_pressure(void);
        pool_t pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
                       .game_mem = guest + 0x800000, .size = 0x100000};
        CHECK(b->pool_init(&pool), "original backend device initialized by a small private pool");
        const int result = focused_prewarm_pressure();
        b->pool_fini(&pool);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return result || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;''')
    sources['focused_prewarm_probe.inc'] = (HERE / 'prewarm_probe.inc').read_text(encoding='utf8')
    out = HERE / 'prewarm-fixture'
    (out / 'runtime').mkdir(parents=True, exist_ok=True)
    names = {}
    for name, body in sources.items():
        data = body.encode()
        (out / 'runtime' / name).write_bytes(data)
        names[name] = sha256(data).hexdigest()
    (out / 'manifest.json').write_text(json.dumps({'parent': manifest['sha256'], 'files': names,
                                                'maximum_pipelines': 8, 'max_spirv_words': 32768}, indent=2) + '\n')


if __name__ == '__main__':
    main()
