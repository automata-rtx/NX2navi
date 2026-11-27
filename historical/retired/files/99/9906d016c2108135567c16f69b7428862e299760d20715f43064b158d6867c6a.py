"""Compose the read-only sampler witness over already-staged stage 07 inputs."""

import argparse
import json
from pathlib import Path
import re

root = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("baseline", type=Path, help="Verified effective parent directory containing runtime/")
parser.add_argument("production", type=Path, help="Stage 07 production lane directory containing runtime/")
parser.add_argument("output", type=Path, help="Separate proposal output directory")
args = parser.parse_args()
baseline = args.baseline.resolve()
production = args.production.resolve()
output = args.output.resolve()
if root not in output.parents or output == production or output == baseline:
    raise SystemExit("Output must be a separate directory under sampler-observer")
runtime = output / "runtime"
runtime.mkdir(parents=True, exist_ok=True)
files = []


def get(name):
    changed = production / "runtime" / name
    return (changed if changed.is_file() else baseline / "runtime" / name).read_text(encoding="utf-8")


def save(name, code):
    (runtime / name).write_text(code, encoding="utf-8", newline="\n")
    files.append("runtime/" + name)


def edit(name, pairs):
    data = get(name)
    for old, new in pairs:
        assert data.count(old) == 1, (name, repr(old), data.count(old))
        data = data.replace(old, new)
    return data


save("nvn_api_obj.c", edit("nvn_api_obj.c", [
    ('#include "platform/platform.h"', '#include "platform/platform.h"\n#include "vk_sampler_pool_observer.h"\n'
     '#include "vk_sampler_pool_observer_nvn.inc"'),
    ('    NVN_LOG("SamplerPool n=%d", (int)arg_x(c, 3));',
     '    sampler_pool_observer_init(arg_p(c, 0));\n    NVN_LOG("SamplerPool n=%d", (int)arg_x(c, 3));'),
    ('NVN_API(nvnSamplerPoolFinalize) { (void)c; }',
     'NVN_API(nvnSamplerPoolFinalize) { sampler_pool_observer_fini(arg_p(c, 0)); }'),
    ('''    gfx_backend()->sampler_register((int)arg_x(c, 1), &((const samp_t *)arg_p(c, 2))->p);''',
     '''    const dpool_t *pool = arg_p(c, 0);
    int slot = (int)arg_x(c, 1);
    uint64_t incarnation = sampler_pool_observer_register_begin(pool, slot);
    gfx_backend()->sampler_register(slot, &((const samp_t *)arg_p(c, 2))->p);
    sampler_pool_observer_register_end(pool, incarnation);'''),
]))

save("vk_pipeline.c", edit("vk_pipeline.c", [
    ('#include "vk_warm_progress.h"', '#include "vk_warm_progress.h"\n#include "vk_sampler_pool_observer.h"'),
    ('''static VkResult pipe_create_one(int kind, void *ci, VkPipeline *pipe, VkPipelineCache cache) {
    return kind == 2 ? vkCreateComputePipelines(P.device, cache, 1, ci, NULL, pipe)
                     : vkCreateGraphicsPipelines(P.device, cache, 1, ci, NULL, pipe);
}''',
     '''#include "vk_sampler_pool_observer_pipeline.inc"

static VkResult pipe_create_one(int kind, void *ci, VkPipeline *pipe, VkPipelineCache cache) {
    if (kind == 2) return vkCreateComputePipelines(P.device, cache, 1, ci, NULL, pipe);
    VkResult result = vkCreateGraphicsPipelines(P.device, cache, 1, ci, NULL, pipe);
    if (result == VK_SUCCESS && *pipe) sampler_pool_observer_pipeline(*pipe, ci);
    return result;
}'''),
    ('''    VkResult r = vkCreateShaderModule(P.device, &ci, NULL, &m);
    free(fixed);
    return r == VK_SUCCESS ? m : VK_NULL_HANDLE;''',
     '''    VkResult r = vkCreateShaderModule(P.device, &ci, NULL, &m);
    if (r == VK_SUCCESS && m) sampler_pool_observer_module(m, w, words);
    free(fixed);
    return r == VK_SUCCESS ? m : VK_NULL_HANDLE;'''),
    ('''        if (budget < 0 || vkCreateGraphicsPipelines(P.device, VK_NULL_HANDLE, 1, &pi, NULL, &pipe) != VK_SUCCESS)
            pipe = VK_NULL_HANDLE;''',
     '''        if (budget < 0 || vkCreateGraphicsPipelines(P.device, VK_NULL_HANDLE, 1, &pi, NULL, &pipe) != VK_SUCCESS)
            pipe = VK_NULL_HANDLE;
        else if (pipe) sampler_pool_observer_pipeline(pipe, &pi);'''),
]))

draw = edit("vk_exec_draw.c", [
    ('#include "vk_cpu_sample.h"', '#include "vk_cpu_sample.h"\n#include "vk_sampler_pool_observer.h"\n'
     '#include "vk_converted_staging.h"'),
    ('} PL;\n\nstatic void pool_marks_make(void);',
     '} PL;\n\n#include "vk_sampler_pool_observer_draw.inc"\n\nstatic void pool_marks_make(void);'),
    ('''    pool_order_publish();
    __atomic_store_n(&pool_ready_authority, PL.authority, __ATOMIC_RELEASE);''',
     '''    pool_order_publish();
    sampler_pool_observer_install();
    __atomic_store_n(&pool_ready_authority, PL.authority, __ATOMIC_RELEASE);'''),
    ('''    *from = PL.set_synced[i];
    PL.cur = i, PL.set = PL.sets[i], PL.cur_fence = ex->fence, PL.set_fence[i] = ex->fence, PL.sealed = 0;''',
     '''    *from = PL.set_synced[i];
    sampler_pool_observer_rotate(i);
    PL.cur = i, PL.set = PL.sets[i], PL.cur_fence = ex->fence, PL.set_fence[i] = ex->fence, PL.sealed = 0;'''),
    ('''    if (PL.nsets < 2 || PL.set_fence[(PL.cur + 1) % PL.nsets] == fence) return 0;
    PL.sealed = 1;''',
     '''    if (PL.nsets < 2 || PL.set_fence[(PL.cur + 1) % PL.nsets] == fence) return 0;
    PL.sealed = 1;
    if (sampler_pool_observer_on()) sampler_observed_sets[PL.cur].sealed = 1;'''),
    ('''        vk_texture_publication_use(PL.publication[i]);
        break;''',
     '''        vk_texture_publication_use(PL.publication[i]);
        sampler_pool_observer_bind(ex, i, set);
        break;'''),
    ('''        flat3d_pool_consuming = cx->flat3d_pool_ready;
        VkDescriptorSet pool = pool_sync_draw(ex);''',
     '''        flat3d_pool_consuming = cx->flat3d_pool_ready;
        sampler_pool_observer_prepare_draw(ex, info);
        VkDescriptorSet pool = pool_sync_draw(ex);'''),
])
draw, issues = re.subn(r"(?m)^([ ]+)cpu_sample_draw_issued\(ex\);$",
                       r"\1sampler_pool_observer_issued(ex);\n\1cpu_sample_draw_issued(ex);", draw)
assert issues == 8, issues
save("vk_exec_draw.c", draw)

for name in ("vk_sampler_pool_observer.h", "vk_sampler_pool_observer_nvn.inc",
             "vk_sampler_pool_observer_pipeline.inc", "vk_sampler_pool_observer_draw.inc"):
    save(name, (root / name).read_text(encoding="utf-8"))
(output / "observer-files.json").write_text(json.dumps({"files": sorted(files), "layout_changes": False}, indent=2) + "\n",
                                            encoding="utf-8")
