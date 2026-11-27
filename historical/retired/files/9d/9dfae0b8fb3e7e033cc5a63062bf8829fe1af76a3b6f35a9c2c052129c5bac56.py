"""Stage exact-part writer settlement and bounded recorder progress."""
from pathlib import Path
from hashlib import sha256
import argparse
import json

HERE = Path(__file__).resolve().parent
BASE = HERE.with_name("resource-core-hybrid-admission-residual-on-resident") / "baseline-0645592e" / "runtime"
PARENT = "938557ff80bf042289ab96929b449a578169bb093d44b83be347e4771d208708"

def edit(source, old, new):
    if source.count(old) != 1:
        raise ValueError("expected one anchor for " + old[:100])
    return source.replace(old, new)

def effects(source):
    source = edit(source, "    int (*known_unhanded)(const void *);", 
                  "    void (*retain)(void *);\n    int (*known_unhanded)(const void *);")
    target = """int resource_effects_need_part_disposition(const ResourceCommandEffects *e) {"""
    source = edit(source, target, """// These GPU writes carry no pending host projection. Their raw byte exclusion must
// survive physical retirement as foreign coverage until a real visibility proof.
static int raw_prefix_claim(const EffectClaim *claim) {
    if (claim->kind != RC_REGISTRY_BUFFER || claim->descriptor.mapping || !claim->ticket.id ||
        claim->opaque || claim->shared) return 0;
    int recorded = 0;
    for (const EffectActual *a = claim->actual; a; a = a->next) {
        if (a->raw_readback.owner || (a->recorded && (a->visible || a->owned))) return 0;
        recorded |= a->recorded;
    }
    return recorded;
}

""" + target)
    source = edit(source, "        if (claim->descriptor.mapping && (claim->ticket.id || (claim->shared && claim->shared->ticket.id)))",
                  "        if (raw_prefix_claim(claim) ||\n"
                  "            (claim->descriptor.mapping && (claim->ticket.id || (claim->shared && claim->shared->ticket.id))))")
    source = edit(source, "void resource_effects_retain_part_disposition(void *part, int (*known_unhanded)(const void *),",
                  "void resource_effects_retain_part_disposition(void *part, void (*retain)(void *),\n"
                  "    int (*known_unhanded)(const void *),")
    source = edit(source, "!part || !known_unhanded || !known_handed", "!part || !retain || !known_unhanded || !known_handed")
    source = edit(source, "{current->dispositions, part, owner, known_unhanded, known_handed, graphics_stamp, release}",
                  "{current->dispositions, part, owner, retain, known_unhanded, known_handed, graphics_stamp, release}")
    start = "void resource_effects_release(ResourceCommandEffects *e) {"
    source = edit(source, start, """static int raw_prefix_ready(void *arg, uint64_t epoch, uint64_t point) {
    const ResourceCommandEffects *e = arg;
    const EffectPartDisposition *part = e->dispositions;
    if (part->known_handed(part->part) != RC_EFFECT_PART_COMPLETED) return 0;
    RcRegistryGraphicsStamp stamp = part->graphics_stamp(part->part);
    return stamp.epoch == epoch && stamp.point && stamp.point <= point;
}

static void detach_raw_prefix_claims(ResourceCommandEffects *e) {
    EffectPartDisposition *part = e->dispositions;
    if (!part || !part->graphics_stamp || part->owner != part->part) return;
    ResourceCommandEffects *prefix = NULL;
    EffectClaim **tail = NULL;
    uint32_t writers = 0;
    for (EffectClaim **link = &e->claims; *link;) {
        EffectClaim *claim = *link;
        if (!raw_prefix_claim(claim)) {
            link = &claim->next;
            continue;
        }
        if (!prefix) {
            EffectPartDisposition *copy = malloc(sizeof *copy);
            if (!copy) return;
            *copy = *part;
            copy->next = NULL;
            copy->retain(copy->part);
            prefix = resource_effects_create(e->position);
            prefix->emitted = 1;
            prefix->dispositions = copy;
            tail = &prefix->claims;
        }
        *link = claim->next;
        claim->next = NULL;
        *tail = claim;
        tail = &claim->next;
        writers++;
    }
    if (prefix)
        vk_completion_add_graphics_owned(e->position.scene, completed, canceled, prefix, raw_prefix_ready, writers);
}

""" + start)
    return edit(source, "    resource_effects_recorded(e,0);\n    int recorded=e->recorded_owner",
                "    resource_effects_recorded(e,0);\n    detach_raw_prefix_claims(e);\n    int recorded=e->recorded_owner")

def effects_header(source):
    return edit(source, "void resource_effects_retain_part_disposition(void *part, int (*known_unhanded)(const void *),",
                "void resource_effects_retain_part_disposition(void *part, void (*retain)(void *),\n"
                "    int (*known_unhanded)(const void *),")

def texture(source):
    source = edit(source, "static void effect_part_dispose(void *part, void *owner, int known_unhanded) {",
                  """static void effect_part_retain(void *opaque) {
    TextureEffectPart *part = opaque;
    if (!__atomic_add_fetch(&part->refs, 1, __ATOMIC_RELAXED))
        rt_fatal("vk: recording part reference overflow");
}

static void effect_part_dispose(void *part, void *owner, int known_unhanded) {""")
    return edit(source, "if (part) resource_effects_retain_part_disposition(part, effect_part_known_unhanded, effect_part_known_handed,",
                "if (part) resource_effects_retain_part_disposition(part, effect_part_retain,\n"
                "        effect_part_known_unhanded, effect_part_known_handed,")

def sync(source):
    source = edit(source, "typedef struct { uint64_t fence; void (*fn)(void *); void *arg; void (*cancel)(void *, int); } Pending;",
                  """typedef struct {
    uint64_t fence;
    void (*fn)(void *);
    void *arg;
    void (*cancel)(void *, int);
    int (*prefix_ready)(void *, uint64_t epoch, uint64_t point);
    uint32_t prefix_writers;
} Pending;""")
    source = edit(source, "static int qhead, qn, qcap;",
                  """static int qhead, qn, qcap;
static uint64_t graphics_prefix_writers;

// The caller removes this item from the completion queue while holding st_lock.
static void graphics_owned_removed(Pending pending) {
    if (pending.prefix_writers)
        __atomic_sub_fetch(&graphics_prefix_writers, pending.prefix_writers, __ATOMIC_RELAXED);
}

uint64_t vk_completion_graphics_writes_pending(void) {
    return __atomic_load_n(&graphics_prefix_writers, __ATOMIC_RELAXED);
}""")
    source = edit(source, "            Pending p = queue[qhead++];\n            qn--;",
                  "            Pending p = queue[qhead++];\n            qn--;\n            graphics_owned_removed(p);")
    source = edit(source, "static void descriptor_prefix_recycle(uint64_t scene) {", (HERE/"settle.inc").read_text() +
                  "\nstatic void descriptor_prefix_recycle(uint64_t scene) {")
    source = edit(source, "    vk_texture_uses_prefix_complete(point, upload_completed);",
                  "    vk_texture_uses_prefix_complete(point, upload_completed);\n"
                  "    complete_graphics_prefix(through.scene, vk_sync_graphics_queue_epoch(), point);")
    source = edit(source, "void vk_completion_add(uint64_t fence, void (*fn)(void *), void *arg) {",
                  """void vk_completion_add_graphics_owned(uint64_t fence, void (*fn)(void *),
                                      void (*cancel)(void *, int), void *arg,
                                      int (*ready)(void *, uint64_t, uint64_t), uint32_t writers) {
    plat_mutex_lock(&st_lock);
    pending_push(&queue, &qhead, &qn, &qcap, (Pending){fence, fn, arg, cancel, ready, writers});
    __atomic_add_fetch(&graphics_prefix_writers, writers, __ATOMIC_RELAXED);
    if (fence <= done) plat_cond_broadcast(&cv_work);
    plat_mutex_unlock(&st_lock);
}

void vk_completion_add(uint64_t fence, void (*fn)(void *), void *arg) {""")
    return edit(source, "        Pending p = (*q)[*head + at];",
                "        Pending p = (*q)[*head + at];\n        graphics_owned_removed(p);")

def vk(source):
    before = "void vk_completion_add_owned(uint64_t fence, void (*fn)(void *), void (*cancel)(void *, int), void *arg);"
    return edit(source, before, before + """
// These resource-only owners can settle at a real earlier graphics marker, leaving scene results pending.
void vk_completion_add_graphics_owned(uint64_t fence, void (*fn)(void *),
                                      void (*cancel)(void *, int), void *arg,
                                      int (*ready)(void *, uint64_t, uint64_t), uint32_t writers);
uint64_t vk_completion_graphics_writes_pending(void);""")

def registry(source):
    source = edit(source, "    uint32_t guards, unresolved_guard, completed_graphics_guard;",
                  "    uint32_t guards, unresolved_guard, completed_graphics_guard;\n"
                  "    uint32_t writer_headroom_low;")
    source = edit(source, "static void free_writer(RcRegistry *r, uint32_t i) {",
                  """static void writer_update_headroom(RcRegistry *r) {
    const uint32_t low = r->stats.writers >= r->capacity.writers - r->capacity.writers / 4;
    if (low != __atomic_load_n(&r->writer_headroom_low, __ATOMIC_RELAXED))
        __atomic_store_n(&r->writer_headroom_low, low, __ATOMIC_RELAXED);
}

int rc_registry_writer_headroom_low(const RcRegistry *r) {
    return r && __atomic_load_n(&r->writer_headroom_low, __ATOMIC_RELAXED);
}

static void free_writer(RcRegistry *r, uint32_t i) {""")
    source = edit(source, "    r->stats.writers--;\n}", "    r->stats.writers--;\n    writer_update_headroom(r);\n}")
    return edit(source, "    if (++r->stats.writers > r->stats.writer_peak) r->stats.writer_peak = r->stats.writers;",
                "    if (++r->stats.writers > r->stats.writer_peak) r->stats.writer_peak = r->stats.writers;\n"
                "    writer_update_headroom(r);")

def registry_header(source):
    return edit(source, "RcRegistryStats rc_registry_stats(RcRegistry *);",
                """RcRegistryStats rc_registry_stats(RcRegistry *);
int rc_registry_writer_headroom_low(const RcRegistry *);""")

def recorder(source):
    start = source.index("int vk_exec_descriptor_prefix(")
    end = source.index("// Before the front pass of a new group:", start)
    source = source[:start] + (HERE/"progress.inc").read_text() + "\n" + source[end:]
    return edit(source, "        if (RW.skip_to[depth] == h) RW.skip_to[depth] = NULL;",
                """        if (!ex->resource_op && ex->resource_next && !evo_in &&
            rc_registry_writer_headroom_low(rc_registry_runtime()) &&
            vk_completion_graphics_writes_pending() >= 128)
            vk_exec_writer_prefix(ex);
        if (RW.skip_to[depth] == h) RW.skip_to[depth] = NULL;""")

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", type=Path, default=BASE)
    parser.add_argument("--overlay", type=Path, action="append", default=[])
    parser.add_argument("--parent", default=PARENT)
    args = parser.parse_args()
    transforms = {"resource_command_effects.c":effects, "resource_command_effects.h":effects_header,
                  "vk_texture_uses.h":texture, "vk_sync.c":sync, "vk.h":vk,
                  "resource_core_registry.c":registry, "resource_core_registry.h":registry_header,
                  "vk_exec.c":recorder}
    runtime = HERE/"lane"/"runtime"
    runtime.mkdir(parents=True, exist_ok=True)
    files = {}
    for name, transform in transforms.items():
        inputs = [p/name for p in [args.base, *args.overlay] if (p/name).is_file()]
        data = transform(inputs[-1].read_text(encoding="utf8")).encode()
        (runtime/name).write_bytes(data)
        files[f"runtime/{name}"] = {"sha256":sha256(data).hexdigest()}
    receipt = {"parent_exe_sha256":args.parent, "layout_changes":False, "files":files}
    (HERE/"lane.json").write_text(json.dumps(receipt, indent=2)+"\n",encoding="utf8")

if __name__ == "__main__":
    main()
