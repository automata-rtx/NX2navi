
from pathlib import Path
import difflib, hashlib, json, os, re

frozen = Path(r"D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-finite-dref-absence/worktree-frozen")
dest = Path(os.environ["TEMP"]) / "2nx2navi-tentative-producer-64f58"
dest.mkdir(exist_ok=True)
names = ("resource_command_effects.c", "resource_core_registry.c", "vk_exec_draw.c", "vk_exec.c")
before = {f"runtime/{name}": (frozen / f"runtime/{name}").read_bytes() for name in names}
new = {name: value.decode("utf-8") for name, value in before.items()}
assert all(b"\r\n" not in old for old in before.values())

def add(file, anchor, line, *, after=False, scope=None):
    file = f"runtime/{file}"
    content = new[file]
    start = content.index(scope) if scope else 0
    index = content.index(anchor, start)
    assert content.find(anchor, start, index) < 0
    if not scope:
        assert content.count(anchor) == 1, (file, anchor)
    if after:
        index += len(anchor)
    new[file] = content[:index] + line + content[index:]

event_decl = '''\nint rc_trace_image_producer_range(RcSourceRange range);
void rc_trace_image_producer_event(RcRegistryPosition, RcRegistryImageBinding, const char *, ...)
    __attribute__((format(printf, 3, 4)));
'''
effects="resource_command_effects.c"
registry="resource_core_registry.c"
draw="vk_exec_draw.c"
exec_c="vk_exec.c"
add(effects, '#include <stdlib.h>\n', '#include <stdarg.h>\n#include <stdio.h>\n', after=True)
add(effects, '    int emitted, opaque_resolved;\n', '    uint32_t trace_opcode;\n    uint64_t trace_program;\n', after=True)
add(effects, 'static _Thread_local ResourceCommandEffects *current;\n', event_decl + '''
/* This receipt ring records observation only. No retained authority or registry callback is held here. */
enum { TRACE_IMAGE_EVENTS = 2048, TRACE_IMAGE_TERMINAL_EVENTS = 40 };
typedef struct {
    RcRegistryPosition output;
    RcRegistryImageBinding binding;
    char message[384];
} TraceImageProducerEvent;
static TraceImageProducerEvent trace_image_events[TRACE_IMAGE_EVENTS];
static PlatMutex trace_image_lock = PLAT_MUTEX_INIT;
static PlatOnce trace_image_once = PLAT_ONCE_INIT;
static uint64_t trace_image_address, trace_image_offset, trace_image_count;

static void trace_image_init(void *unused) {
    (void)unused;
    const char *address = getenv("NX2NAVI_IMAGE_PRODUCER_TRACE_ADDRESS");
    const char *offset = getenv("NX2NAVI_IMAGE_PRODUCER_TRACE_OFFSET");
    if (address) trace_image_address = strtoull(address, NULL, 0);
    if (offset) trace_image_offset = strtoull(offset, NULL, 0);
}

static int trace_image_contains(RcSourceRange range, uint64_t address) {
    return address && address >= range.offset && address - range.offset < range.size;
}

int rc_trace_image_producer_range(RcSourceRange range) {
    plat_once(&trace_image_once, trace_image_init, NULL);
    return trace_image_contains(range, trace_image_address) || trace_image_contains(range, trace_image_offset);
}

void rc_trace_image_producer_origin(ResourceCommandEffects *effects, uint32_t opcode, uint64_t program) {
    effects->trace_opcode = opcode;
    effects->trace_program = program;
}

void rc_trace_image_producer_event(RcRegistryPosition output, RcRegistryImageBinding binding,
                                   const char *format, ...) {
    if (!rc_registry_position_valid(output)) return;
    TraceImageProducerEvent event = {.output = output, .binding = binding};
    va_list args;
    va_start(args, format);
    vsnprintf(event.message, sizeof event.message, format, args);
    va_end(args);
    plat_mutex_lock(&trace_image_lock);
    trace_image_events[trace_image_count++ % TRACE_IMAGE_EVENTS] = event;
    plat_mutex_unlock(&trace_image_lock);
}

void rc_trace_image_producer_report(RcRegistryPosition read, RcRegistryPosition output,
                                    RcRegistryImageBinding winner) {
    plat_once(&trace_image_once, trace_image_init, NULL);
    if ((!trace_image_address && !trace_image_offset) || !winner.hold.id || !rc_registry_position_valid(output))
        return;
    TraceImageProducerEvent kept[TRACE_IMAGE_TERMINAL_EVENTS];
    uint32_t count = 0, matches = 0, exact = 0;
    plat_mutex_lock(&trace_image_lock);
    const uint64_t end = trace_image_count, begin = end > TRACE_IMAGE_EVENTS ? end - TRACE_IMAGE_EVENTS : 0;
    for (uint64_t i = end; i > begin;) {
        const TraceImageProducerEvent *event = &trace_image_events[--i % TRACE_IMAGE_EVENTS];
        if (rc_registry_position_compare(event->output, output)) continue;
        ++matches;
        exact += event->binding.image == winner.image && event->binding.hold.id == winner.hold.id &&
                 event->binding.hold.index == winner.hold.index;
        if (count < TRACE_IMAGE_TERMINAL_EVENTS) kept[count++] = *event;
    }
    plat_mutex_unlock(&trace_image_lock);
    rt_log("vk: image producer tentative read=%llu/%llu output %llu/%llu selected=%#llx hold=%llu/%u "
           "events=%u shown=%u exact=%u history-overwritten=%u",
           (unsigned long long)read.scene, (unsigned long long)read.ordinal,
           (unsigned long long)output.scene, (unsigned long long)output.ordinal,
           (unsigned long long)winner.image, (unsigned long long)winner.hold.id, winner.hold.index,
           matches, count, exact, (unsigned)(begin != 0));
    while (count) {
        const TraceImageProducerEvent *event = &kept[--count];
        rt_log("vk: image producer tentative read=%llu/%llu output %llu/%llu image=%#llx hold=%llu/%u %s",
               (unsigned long long)read.scene, (unsigned long long)read.ordinal,
               (unsigned long long)output.scene, (unsigned long long)output.ordinal,
               (unsigned long long)event->binding.image, (unsigned long long)event->binding.hold.id,
               event->binding.hold.index, event->message);
    }
}
''', after=True)

add(effects, '    for(EffectClaim *c=e->claims;c;c=c->next) {\n', '''        if (c->kind == RC_REGISTRY_IMAGE && rc_trace_image_producer_range(c->effect.range)) {
            const RcRegistryWrite writer = image_ticket(c);
            rc_trace_image_producer_event(e->position, (RcRegistryImageBinding){0},
                "phase=effect opcode=%u program=%llu writer=%llu/%u resolved=%u emitted=%d "
                "effect=%#llx/%llu:%llu:%#llx+%#llx descriptor=%#llx/%llu:%llu:%#llx+%#llx pinned=%#llx",
                e->trace_opcode, (unsigned long long)e->trace_program, (unsigned long long)writer.id, writer.index,
                c->position_resolved, e->emitted,
                (unsigned long long)c->effect.address, (unsigned long long)c->effect.mapping,
                (unsigned long long)c->effect.range.backing, (unsigned long long)c->effect.range.offset,
                (unsigned long long)c->effect.range.size, (unsigned long long)c->descriptor.address,
                (unsigned long long)c->descriptor.mapping, (unsigned long long)c->descriptor.range.backing,
                (unsigned long long)c->descriptor.range.offset, (unsigned long long)c->descriptor.range.size,
                (unsigned long long)c->pinned_image);
            for (const EffectActual *a = c->actual; a; a = a->next)
                rc_trace_image_producer_event(e->position, (RcRegistryImageBinding){a->image, a->hold},
                    "phase=actual writer=%llu/%u prepared=%d recorded=%d owned=%d visible=%d "
                    "range=%#llx/%llu:%llu:%#llx+%#llx",
                    (unsigned long long)writer.id, writer.index, a->prepared, a->recorded, a->owned, a->visible,
                    (unsigned long long)a->interval.address, (unsigned long long)a->interval.mapping,
                    (unsigned long long)a->interval.range.backing, (unsigned long long)a->interval.range.offset,
                    (unsigned long long)a->interval.range.size);
        }
''', after=True, scope="void resource_effects_recorded(")
add(effects, '                a->owned=0;\n', '''                if (rc_trace_image_producer_range(a->interval.range))
                    rc_trace_image_producer_event(e->position, (RcRegistryImageBinding){a->image, a->hold},
                        "phase=lost-hold opcode=%u program=%llu", e->trace_opcode,
                        (unsigned long long)e->trace_program);
''', scope="void resource_effects_recorded(")
add(effects, '        if(!recorded)continue;\n', '''        if (rc_trace_image_producer_range(c->effect.range))
            rc_trace_image_producer_event(e->position, image,
                "phase=effect-resolve writer=%llu/%u opcode=%u program=%llu recorded=%d known=%d",
                (unsigned long long)image_writer.id, image_writer.index, e->trace_opcode,
                (unsigned long long)e->trace_program, recorded, known);
''', after=True, scope="void resource_effects_recorded(")

add(registry, '#include <limits.h>\n', event_decl, after=True)
add(registry, '        p->confirmed = confirmed;\n', '''        if (rc_trace_image_producer_range(held->interval.range))
            rc_trace_image_producer_event(output, binding, "phase=confirm old=%u new=%d bound=%u completed=%u",
                                          p->confirmed, confirmed, p->physically_bound, p->completed);
''')
add(registry, '        if (p->active && p->image.image) p->projected = native_projection_confirm(r, p->image, p->position, 0);\n', '''        if (rc_trace_image_producer_range(w->interval.range))
            rc_trace_image_producer_event(p->position, p->image,
                "phase=registry-incomplete writer=%llu refs=%u unresolved=%u active=%u unknown=%u projected=%u",
                (unsigned long long)w->id, p->refs, p->unresolved, p->active, p->unknown, p->projected);
''')
add(registry, '    uint32_t at = image_position_lower(w, position);\n', '''    if (rc_trace_image_producer_range(w->interval.range))
        rc_trace_image_producer_event(position, (RcRegistryImageBinding){0},
            "phase=declare writer=%llu/%u backing=%llu offset=%#llx bytes=%#llx writer-state=%u incomplete=%u",
            (unsigned long long)ticket.id, ticket.index, (unsigned long long)w->interval.range.backing,
            (unsigned long long)w->interval.range.offset, (unsigned long long)w->interval.range.size,
            w->state, w->image_incomplete);
''', scope="RcRegistryResult rc_registry_image_producer_add(")
add(registry, '        image_position_incomplete(r, w); invalidate_content(r, w->interval.range, 0);\n', '''        if (rc_trace_image_producer_range(w->interval.range))
            rc_trace_image_producer_event(position, image ? *image : (RcRegistryImageBinding){0},
                "phase=resolve-missing writer=%llu/%u producer-index=%u producers=%u",
                (unsigned long long)ticket.id, ticket.index, at, w->image_count);
''')
add(registry, '    if (at < w->image_dirty) w->image_dirty = at;\n', '''    if (rc_trace_image_producer_range(w->interval.range))
        rc_trace_image_producer_event(position, p->image,
            "phase=resolve writer=%llu/%u input=%#llx input-hold=%llu/%u canceled=%d "
            "refs=%u unresolved=%u active=%u unknown=%u projected=%u incomplete=%u backing=%llu offset=%#llx bytes=%#llx",
            (unsigned long long)ticket.id, ticket.index, (unsigned long long)(image ? image->image : 0),
            (unsigned long long)(image ? image->hold.id : 0), image ? image->hold.index : 0, canceled,
            p->refs, p->unresolved, p->active, p->unknown, p->projected, w->image_incomplete,
            (unsigned long long)w->interval.range.backing, (unsigned long long)w->interval.range.offset,
            (unsigned long long)w->interval.range.size);
''', scope="RcRegistryResult rc_registry_image_producer_resolve(")
add(registry, '    if (rc_registry_position_compare(p->position, state->output) || !p->active || p->unresolved ||\n', '''    if (!rc_registry_position_compare(p->position, state->output) && rc_trace_image_producer_range(w->interval.range))
        rc_trace_image_producer_event(state->output, state->binding,
            "phase=associate-candidate writer=%llu/%u refs=%u unresolved=%u active=%u unknown=%u projected=%u "
            "declared-image=%#llx declared-hold=%llu/%u",
            (unsigned long long)w->id, i, p->refs, p->unresolved, p->active, p->unknown, p->projected,
            (unsigned long long)p->image.image, (unsigned long long)p->image.hold.id, p->image.hold.index);
''')
add(registry, '        p->confirmed = association.matched;\n', '''        if (rc_trace_image_producer_range(w->interval.range))
            rc_trace_image_producer_event(output, association.binding,
                "phase=projection initial-confirmed=%u bound=%u spans=%u hold-state=%u forgotten=%u "
                "address=%#llx mapping=%llu backing=%llu offset=%#llx bytes=%#llx",
                p->confirmed, p->physically_bound, p->count, w->state, w->image_forgotten,
                (unsigned long long)writes[i - 1].owner.interval.address,
                (unsigned long long)writes[i - 1].owner.interval.mapping,
                (unsigned long long)w->interval.range.backing, (unsigned long long)w->interval.range.offset,
                (unsigned long long)w->interval.range.size);
''', after=True)

add(draw, '#include "resource_command_effects.h"\n', event_decl +
    'void rc_trace_image_producer_origin(ResourceCommandEffects *, uint32_t, uint64_t);\n', after=True)
# Identity is attached before any output declarations, independent of which command emits the selected image.
key = f"runtime/{draw}"
sources = [
    "void *vk_exec_effects_declare_dispatch(", "void *vk_exec_effects_declare_texture_write(",
    "void *vk_exec_effects_declare_projected_transfer(", "void *vk_exec_effects_declare_texture_buffer(",
    "void *vk_exec_effects_declare_buffer_transfer(", "void *vk_exec_effects_declare(VkExec *ex"
]
for fn in sources:
    text = new[key]
    header = text.index(fn)
    assignment = re.search(r"^    d->opcode\s*=\s*[^;\n]+;\n", text[header:], re.M)
    assert assignment and assignment.start() < 720, fn
    end = header + assignment.end()
    new[key] = text[:end] + "    rc_trace_image_producer_origin(d->commands, d->opcode, d->program_serial);\n" + text[end:]

add(draw, '    if (reconstructed) return;\n', '''    if (reconstructed && rc_trace_image_producer_range((RcSourceRange){1, dst_addr, 1})) {
        RcRegistryPosition output = vk_exec_resource_position();
        if (rc_registry_position_valid(output)) ++output.ordinal;
        rc_trace_image_producer_event(output, (RcRegistryImageBinding){(uint64_t)(uintptr_t)di, {0}},
            "phase=scene-resolve opcode=%u program=%llu captured=%u address=%#llx extent=%ux%u->%ux%u "
            "source-format=%u destination-format=%u",
            effect_current ? effect_current->opcode : 0, (unsigned long long)(ex->prog ? ex->prog->serial : 0),
            captured != NULL, (unsigned long long)dst_addr, sw, sh, dw, dh, sf, df);
    }
''', scope="static void untranslated_dispatch_fallback(")
add(draw, '    effect_emit(d,candidate.output.addr,candidate.size,RC_REGISTRY_IMAGE);\n', '''    if (rc_trace_image_producer_range((RcSourceRange){1, candidate.output.addr, candidate.size}))
        rc_trace_image_producer_event(d->position, (RcRegistryImageBinding){(uint64_t)(uintptr_t)candidate.output.image, {0}},
            "phase=fallback-declaration opcode=%u program=%llu slot=%d address=%#llx bytes=%#llx "
            "capture-hold=%u mapping-count=%u",
            d->opcode, (unsigned long long)d->program_serial, slot, (unsigned long long)candidate.output.addr,
            (unsigned long long)candidate.size, candidate.blit.hold != NULL, candidate.blit.mapping_count);
''')

add(exec_c, '#include "resource_command_effects.h"\n', '''
void rc_trace_image_producer_report(RcRegistryPosition, RcRegistryPosition, RcRegistryImageBinding);
''', after=True)
add(exec_c, '    char details[448];\n', '''    // Keep the standard attachment/image terminal lines adjacent to the final refusal.
    if (failure && failure->coverage.gate == RC_NATIVE_IMAGE_READ_TENTATIVE) {
        const uint64_t operation = ex->resource_op ? ex->resource_op : ex->resource_next + 1;
        const RcRegistryPosition read = {ex->fence, operation * 2};
        rc_trace_image_producer_report(read, failure->coverage.selected_output, failure->coverage.selected);
    }
''', after=True, scope="static void graphics_preparation_unavailable(VkExec *ex")

def digest(data):
    return hashlib.sha256(data).hexdigest()

files, delta = {}, []
for name in sorted(new):
    payload = new[name].encode("utf-8")
    assert payload != before[name]
    lines = list(difflib.unified_diff(before[name].decode().splitlines(True), new[name].splitlines(True),
                                      "a/" + name, "b/" + name, n=3))
    assert not any(line.startswith("-") and not line.startswith("---") for line in lines), name
    delta.extend(lines)
    path = dest / name
    path.parent.mkdir(exist_ok=True)
    path.write_bytes(payload)
    files[name] = {"original": digest(before[name]), "result": digest(payload)}
patch = dest / "tentative-producer.patch"
patch.write_bytes("".join(delta).encode("utf-8"))
packet = {
    "patch": patch.name, "patch_sha256": digest(patch.read_bytes()), "files": files,
    "settings": {"IMAGE_PRODUCER_TRACE_ADDRESS": "0x80185d7e00",
                 "IMAGE_PRODUCER_TRACE_OFFSET": "0x185d7e00"},
    "markers": {"tentative_image_producer": ["image producer tentative"]},
}
(dest / "packet.json").write_text(json.dumps(packet, indent=2) + "\n", encoding="utf-8", newline="\n")
print(dest, packet["patch_sha256"], sum(line.startswith("+") and not line.startswith("+++") for line in delta))

