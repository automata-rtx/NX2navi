"""Pin the finite mirror packet to the accepted shared graphics frontier."""
from json import loads
from pathlib import Path
from runpy import run_path

HERE = Path(__file__).resolve().parent
prior = run_path(str(HERE / "compose_on_inline.py"), run_name="finite_inline")
load, digest, original = prior["load"], prior["digest"], prior["original"]
transplant, edit = prior["transplant"], prior["replace_once"]
UNITS, SOURCE = prior["UNITS"], prior["SOURCE"]
INPUT = HERE / "combined-on-ef94-guarded"
OUT = HERE / "combined-on-8ef0-ordered-source"
PARENT = HERE.parent / "resource-core-hybrid-canonical-frontier-on-inline"
PARENT_SHA = "8ef0d12d0bdfb90e189056aaa3c9ac21d662f7ddf6a0df53d6fef7684568ead5"
INPUT_SHA = "551a219bccb6337223ff7b2df2e58dbd45287379149f20960478247363d4dd68"


def adapt_part(old, parent, finite):
    parent = edit(parent, """typedef struct {
    uint32_t refs, handover, completed;
    RcRegistryGraphicsStamp graphics;
} TextureEffectPart;""", """struct TextureEffectPart {
    uint32_t refs, handover, completed;
    RcRegistryGraphicsStamp graphics;
};""")
    at = b"static int effect_part_known_unhanded"
    refs = finite[finite.index(b"static TextureEffectPart *effect_part_ref_locked"):finite.index(at)]
    refs = edit(refs, """int vk_texture_effect_part_status(const TextureEffectPart *part, uint64_t *point) {
    *point = 0;""", """int vk_texture_effect_part_status(const TextureEffectPart *part, RcRegistryGraphicsStamp *stamp) {
    *stamp = (RcRegistryGraphicsStamp){0};""")
    refs = edit(refs, "    *point = part->queue_point;", "    *stamp = part->graphics;")
    parent = edit(parent, at.decode(), (refs + at).decode())
    parent = edit(parent, """    if (batch && !batch->effect_part) {
        batch->effect_part = malloc(sizeof *batch->effect_part);
        if (batch->effect_part) *batch->effect_part = (TextureEffectPart){.refs = 1};
    }
    TextureEffectPart *part = batch ? batch->effect_part : NULL;
    const uint64_t id = part ? batch->id : 0;
    if (part && !__atomic_add_fetch(&part->refs, 1, __ATOMIC_RELAXED))
        rt_fatal("vk: normalized effect part reference overflow");""",
        """    TextureEffectPart *part = effect_part_ref_locked(batch);
    const uint64_t id = part ? batch->id : 0;""")
    at = b"static void regular_buffer_batch_release"
    changed = finite[finite.index(b"uint64_t vk_regular_buffer_part_use("):finite.index(at)]
    old_part = old[old.index(b"uint64_t vk_regular_buffer_execute_use("):old.index(at)]
    return edit(parent, old_part.decode(), changed.decode())


def adapt_graphics(files):
    def change(path, old, new):
        files["runtime/" + path] = edit(files["runtime/" + path], old, new)

    change("vk_texture_lifetime.h", '#include "resource_core_lifetime.h"',
        '#include "resource_core_lifetime.h"\n#include "resource_core_registry.h"')
    change("vk_texture_lifetime.h", "int vk_texture_effect_part_status(const TextureEffectPart *, uint64_t *queue_point);",
        "int vk_texture_effect_part_status(const TextureEffectPart *, RcRegistryGraphicsStamp *);")
    change("vk_memory.c", "    uint64_t mirror_origin_point, mirror_origin_generation;",
        "    RcRegistryGraphicsStamp mirror_origin_graphics;\n    uint64_t mirror_origin_generation;")
    change("vk_memory.c", "mirror_origin_record(r, mregions[j].dstOffset, mregions[j].size, 1);",
        "mirror_origin_record(r, mregions[j].dstOffset, mregions[j].size, MIRROR_SOURCE_IMPORT);")
    change("vk_memory.c", "mirror_origin_record(r, mregions[j].dstOffset, mregions[j].size, 2);",
        "mirror_origin_record(r, mregions[j].dstOffset, mregions[j].size, MIRROR_SOURCE_SNAPSHOT);")
    change("vk_regular_device_buffer.h", "    uint64_t origin_queue, source_generation, program;",
        "    RcRegistryGraphicsStamp origin;\n    uint64_t source_generation, program;")
    n = "vk_mirror_origin.inc"
    change(n, "typedef struct MirrorOriginSpan { uint64_t begin, end; } MirrorOriginSpan;",
        """enum { MIRROR_SOURCE_IMPORT = 1, MIRROR_SOURCE_SNAPSHOT = 2 };
typedef struct MirrorOriginSpan { uint64_t begin, end; } MirrorOriginSpan;""")
    change(n, "        fact->coherent &= mapped && !pool->wb_kept && pool->wb_fence <= vk_sync_fence_done();",
        """        // The import copy runs on the graphics queue, behind older writes and before this part's body.
        // A CPU snapshot still requires completed CPU visibility before taking its bytes.
        const int source_ready = source == MIRROR_SOURCE_IMPORT || pool->wb_fence <= vk_sync_fence_done();
        fact->coherent &= mapped && !pool->wb_kept && source_ready;""")
    change(n, "    pool->mirror_origin_point = pool->mirror_origin_generation = 0;",
        "    pool->mirror_origin_graphics = (RcRegistryGraphicsStamp){0};\n    pool->mirror_origin_generation = 0;")
    change(n, "const MirrorCopyFact *fact, uint64_t point, int full)", "const MirrorCopyFact *fact, RcRegistryGraphicsStamp stamp, int full)")
    change(n, ' coherent=%u generation=%llu sources=%u",', ' coherent=%u generation=%llu sources=%u queue_epoch=%llu part=%llu",')
    change(n, "(unsigned long long)point, (unsigned long long)pool->native_publication,",
        "(unsigned long long)stamp.point, (unsigned long long)pool->native_publication,")
    change(n, "(unsigned long long)fact->source_generation, fact->sources);",
        "(unsigned long long)fact->source_generation, fact->sources,\n        (unsigned long long)stamp.epoch, (unsigned long long)stamp.part);")
    change(n, """        uint64_t point;
        const int stage = vk_texture_effect_part_status(fact->part, &point);""",
        """        RcRegistryGraphicsStamp stamp;
        const int stage = vk_texture_effect_part_status(fact->part, &stamp);""")
    change(n, "if (fact->incarnation != pool->mirror_incarnation || (stage > 0 && point < pool->mirror_origin_point))",
        """const int ordered = stage > 0 && stamp.epoch == vk_sync_graphics_queue_epoch() && stamp.point && stamp.part;
        if (fact->incarnation != pool->mirror_incarnation ||
            (stage > 0 && (!ordered || stamp.point < pool->mirror_origin_graphics.point)))""")
    change(n, "else if (stage > 0 && point)", "else if (ordered)")
    change(n, "pool->mirror_origin_point = point;", "pool->mirror_origin_graphics = stamp;")
    change(n, "mirror_origin_trace(pool, fact, point, full);", "mirror_origin_trace(pool, fact, stamp, full);")
    change(n, "const int known = stage > 0 && point && fact->coherent;", "const int known = ordered && fact->coherent;")
    change(n, "    else if (!pending && !dirty && pool->mirror_origin_full) {",
        """    else if (!pending && !dirty && pool->mirror_origin_full &&
             pool->mirror_origin_graphics.epoch == vk_sync_graphics_queue_epoch()) {""")
    change(n, "read->origin_queue = pool->mirror_origin_point;", "read->origin = pool->mirror_origin_graphics;")
    n = "vk_regular_device_draw.inc"
    change(n, ' origin_status=%s program=%llu",', ' origin_status=%s program=%llu origin_epoch=%llu origin_part=%llu",')
    change(n, "(unsigned long long)read->origin_queue", "(unsigned long long)read->origin.point")
    change(n, "(unsigned long long)read->program);",
        """(unsigned long long)read->program, (unsigned long long)read->origin.epoch,
                   (unsigned long long)read->origin.part);""")
    change("vk_finite_buffer_trace.inc", "selected->origin_queue", "selected->origin.point")


def main():
    receipt = (INPUT / "composition-manifest.json").read_bytes()
    assert digest(receipt) == INPUT_SHA
    parent, payload = load(PARENT, PARENT_SHA)
    old, old_payload = load(prior["PARENT"], prior["PARENT_SHA"])
    files = {}
    for name, witness in loads(receipt)["files"].items():
        data = (INPUT / name).read_bytes()
        assert digest(data) == witness["sha256"], name
        if name in old["effective_source_inputs"]:
            base = original(name, old, old_payload).replace(b"\r\n", b"\n")
            target = original(name, parent, payload).replace(b"\r\n", b"\n")
            data = data.replace(b"\r\n", b"\n")
            data = adapt_part(base, target, data) if name == "runtime/vk_texture_uses.h" else transplant(base, data, target, name)
        else:
            assert name not in parent["effective_source_inputs"], name
        files[name] = data
    adapt_graphics(files)
    recipe = run_path(str(prior["OLD"] / "build_candidate.py"), run_name="binding_frontier_syntax")
    OUT.mkdir(exist_ok=True)
    spec = OUT / "composition-manifest.json"
    recipe["write_json"](spec, {"parent_exe_sha256": PARENT_SHA, "layout_changes": False,
        "files": {name: {"sha256": digest(data)} for name, data in sorted(files.items())}})
    for name, raw in files.items():
        recipe["materialize"](OUT / name, raw)
    local = OUT / "syntax"
    local.mkdir(exist_ok=True)
    roots = []
    for name, raw in sorted({**payload, **files}.items()):
        staged = local / "inputs" / name
        recipe["materialize"](staged, raw)
        roots.append({"type": "file", "name": (SOURCE / name).as_posix(), "external-contents": staged.as_posix()})
    overlay = local / "overlay.json"
    recipe["write_json"](overlay, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    hybrid = loads((recipe["HYBRID"] / "input-manifest.json").read_bytes())
    selected = recipe["read_response"](PARENT / "link.rsp")
    recipe["stage_compile_templates"](hybrid, list(UNITS), selected)
    for name in UNITS:
        obj, = (path for path in selected if path.name == "rt_" + Path(name).stem + ".o")
        template = hybrid["compile"][name]
        template[template.index("-o") + 1] = str(obj)
    recipe["compile_units"].__globals__["OUT"] = local
    flags, _ = recipe["compile_units"](hybrid, list(UNITS), overlay, selected, recipe["link_environment"](hybrid), True)
    recipe["write_json"](OUT / "source-check.json", {"parent": PARENT_SHA, "syntax": flags, "composition": digest(spec.read_bytes())})

if __name__ == "__main__":
    main()

