"""Compose the opt-in exact-issue image-domain observer over a future production lane."""
import argparse
import json
from pathlib import Path
from shutil import copyfile

HERE = Path(__file__).resolve().parent
EFFECTIVE_08 = HERE.parent / "baseline/runtime"
FILES = ("vk_pool_image_domain_observer.h", "vk_pool_image_domain_observer.inc",
         "vk_pool_image_domain_memory.inc")


def one(source, old, new):
    count = source.count(old)
    if count != 1:
        raise ValueError(f"Expected one observer anchor, got {count}: {old!r}")
    return source.replace(old, new, 1)


def compose(overlay, baseline, output):
    output.mkdir(parents=True, exist_ok=True)

    def read(name):
        path = overlay / name
        return (path if path.is_file() else baseline / name).read_text(encoding="utf-8")

    def write(name, data):
        (output / name).write_text(data, encoding="utf-8", newline="")

    draw = read("vk_exec_draw.c")
    draw = one(draw, '#include "vk_sampler_publication_draw.inc"',
        '#include "vk_sampler_publication_draw.inc"\n'
        '#include "vk_pool_image_domain_observer.h"\n\n'
        'int vk_pool_image_domain_observer_on(void) {\n'
        '    static int enabled;\n'
        '    int result = __atomic_load_n(&enabled, __ATOMIC_RELAXED);\n'
        '    if (!result) {\n'
        '        result = 1 + (rt_knob("POOL_IMAGE_DOMAIN_OBS", "0") == 1);\n'
        '        __atomic_store_n(&enabled, result, __ATOMIC_RELAXED);\n'
        '    }\n'
        '    return result == 2;\n'
        '}\n'
        '#include "vk_pool_image_domain_observer.inc"')
    draw = one(draw, "static VkDescriptorBufferInfo ssbo_info(",
        "static void pool_domain_note_storage(VkExec *, const GfxShaderRes *, const p_bind_buf *, VkDescriptorBufferInfo);\n\n"
        "static VkDescriptorBufferInfo ssbo_info(")
    draw = one(draw, "                       written, &bi)) {\n            return bi;",
        "                       written, &bi)) {\n            pool_domain_note_storage(ex, r, b, bi);\n            return bi;")
    draw = one(draw, "    cpu_sample_draw_begin(ex);",
        "    pool_domain_begin(ex, info);\n    cpu_sample_draw_begin(ex);")
    draw = one(draw, "        sampler_pool_observer_bind(ex, index, PL.sets[index]);",
        "        sampler_pool_observer_bind(ex, index, PL.sets[index]);\n"
        "        pool_domain_bind_set(ex, (unsigned)index, PL.sets[index]);")
    draw = one(draw, "        sampler_pool_observer_prepare_draw(ex, info);",
        "        sampler_pool_observer_prepare_draw(ex, info);\n"
        "        pool_domain_prepare(ex, info, d, nd);")
    if draw.count("sampler_pool_observer_issued(ex);") != 8:
        raise ValueError("Unexpected set of actual issue hooks")
    draw = draw.replace("sampler_pool_observer_issued(ex);", "sampler_pool_observer_issued(ex); pool_domain_issued(ex);")
    write("vk_exec_draw.c", draw)

    memory = read("vk_memory.c")
    memory = one(memory, "int vk_mem_cpu_visible_span(",
        '#include "vk_pool_image_domain_observer.h"\n'
        '#include "vk_pool_image_domain_memory.inc"\n\n'
        'int vk_mem_cpu_visible_span(')
    write("vk_memory.c", memory)

    pipeline = read("vk_sampler_pool_observer_pipeline.inc")
    if pipeline.count("if (!sampler_pool_observer_on()) return;") != 2:
        raise ValueError("Unexpected native module or pipeline observation seams")
    pipeline = '#include "vk_pool_image_domain_observer.h"\n\n' + pipeline.replace(
        "if (!sampler_pool_observer_on()) return;",
        "if (!sampler_pool_observer_on() && !vk_pool_image_domain_observer_on()) return;")
    pipeline = one(pipeline, "    if (observed.bytes) observed.artifact = sampler_observer_artifact(words, &observed);",
        "    if (observed.bytes && sampler_pool_observer_on())\n"
        "        observed.artifact = sampler_observer_artifact(words, &observed);")
    write("vk_sampler_pool_observer_pipeline.inc", pipeline)
    for name in FILES:
        copyfile(HERE / name, output / name)
    return ["vk_exec_draw.c", "vk_memory.c", "vk_pipeline.c", "vk_sampler_pool_observer_pipeline.inc", *FILES]


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--overlay", type=Path, default=HERE.parent / "lane/runtime")
    p.add_argument("--baseline", type=Path, default=EFFECTIVE_08)
    p.add_argument("--output", type=Path, default=HERE / "verify/runtime")
    args = p.parse_args()
    paths = compose(args.overlay, args.baseline, args.output)
    print(json.dumps({"affected_runtime_units": paths[:3], "changed_outputs": [p for p in paths if p != "vk_pipeline.c"]}))

