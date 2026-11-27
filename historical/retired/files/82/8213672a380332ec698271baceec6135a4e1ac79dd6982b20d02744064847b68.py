"""Stage real Vulkan command emission provenance without changing selection or recording."""
from hashlib import sha256
import json
from pathlib import Path
import sys

HERE = Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else Path(__file__).resolve().parent
PARENT = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else HERE.parent / "resource-core-hybrid-finite-gpa-footprint"
receipt = json.loads((PARENT / "input-manifest.json").read_bytes())
PIN = receipt["sha256"]
BASE = PARENT / f"baseline-{receipt['parent_exe_sha256'][:8]}" / "runtime"
OVER = PARENT / "inputs/runtime"
OUT = HERE / "lane/runtime"
OUT.mkdir(parents=True, exist_ok=True)
FILES = {}

def source(name):
    path = next(path / name for path in (OVER, BASE) if (path / name).is_file())
    raw = path.read_bytes()
    assert sha256(raw).hexdigest() == receipt["effective_source_inputs"]["runtime/" + name], name
    return raw.decode("utf-8").replace("\r\n", "\n")

def write(name, text):
    path = OUT / name
    path.write_text(text, encoding="utf-8", newline="\n")
    FILES["runtime/" + name] = {"sha256": sha256(path.read_bytes()).hexdigest()}

def replace(text, old, new):
    assert text.count(old) == 1, (old[:100], text.count(old))
    return text.replace(old, new)

def repeated(text, old, new, count):
    assert text.count(old) == count, (old[:100], text.count(old))
    return text.replace(old, new)

h = source("resource_command_effects.h")
mark = "void resource_effects_emitted(void);"
h = replace(h, mark, mark + '''
typedef struct {
    RcRegistryNativeRecording recording;
    uint64_t epoch;
    uint32_t emissions;
    int untracked, mixed;
} ResourceNativeEmission;
void resource_effects_graphics_emitted(RcRegistryNativeRecording, uint64_t epoch);
ResourceNativeEmission resource_effects_native_emission(const ResourceCommandEffects *);
int resource_effects_is_opaque(const ResourceCommandEffects *);
void resource_effects_origin(ResourceCommandEffects *, uint32_t opcode, uint64_t program,
                             uint32_t reasons, uint32_t gpa_ranges, unsigned world);
''')
h = replace(h, "void resource_effects_record_opaque_part(RcRegistryNativeRecording);",
    "void resource_effects_record_opaque_part(RcRegistryNativeRecording, int possible_linear_writes);")
write("resource_command_effects.h", h)

c = source("resource_command_effects.c")
c = replace(c, "    int emitted, opaque_resolved;\n", '''    int emitted, opaque_resolved;
    ResourceNativeEmission native;
    uint32_t original_opcode, opaque_reasons, gpa_ranges, origin_world;
    uint64_t original_program;
''')
c = replace(c, "void resource_effects_emitted(void) {if(current)current->emitted=1;}", '''void resource_effects_emitted(void) {
    if (!current) return;
    current->emitted = current->native.untracked = 1;
}

void resource_effects_graphics_emitted(RcRegistryNativeRecording recording, uint64_t epoch) {
    if (!current) return;
    current->emitted = 1;
    ResourceNativeEmission *native = &current->native;
    if (!recording.part || !recording.command || !epoch) {
        native->untracked = 1;
        return;
    }
    if (!native->emissions) {
        native->recording = recording;
        native->epoch = epoch;
    } else if (native->recording.part != recording.part || native->recording.command != recording.command ||
               native->epoch != epoch) native->mixed = 1;
    if (native->emissions != UINT32_MAX) native->emissions++;
}

ResourceNativeEmission resource_effects_native_emission(const ResourceCommandEffects *e) {
    return e ? e->native : (ResourceNativeEmission){0};
}

int resource_effects_is_opaque(const ResourceCommandEffects *e) {
    return e && e->opaque.ticket.id && !e->opaque_resolved;
}

void resource_effects_origin(ResourceCommandEffects *e, uint32_t opcode, uint64_t program,
                             uint32_t reasons, uint32_t gpa_ranges, unsigned world) {
    e->original_opcode = opcode;
    e->original_program = program;
    e->opaque_reasons = reasons;
    e->gpa_ranges = gpa_ranges;
    e->origin_world = !!world;
}''')
c = replace(c, """void resource_effects_record_opaque_part(RcRegistryNativeRecording recording) {
    if (current && current->emitted && !current->opaque_resolved && current->opaque.ticket.id)
        (void)rc_registry_record_opaque_native(rc_registry_runtime(), current->opaque.ticket, current->position, recording);
}""", """void resource_effects_record_opaque_part(RcRegistryNativeRecording recording, int possible_linear_writes) {
    // Physical layout aliases need a bound write envelope. A queue stamp alone is insufficient.
    if (!possible_linear_writes && current && current->emitted && !current->opaque_resolved && current->opaque.ticket.id)
        (void)rc_registry_record_opaque_native(rc_registry_runtime(), current->opaque.ticket, current->position, recording);
}""")
marker = "static void settle_opaque(ResourceCommandEffects *e, int completed, int maybe, RcRegistryGraphicsStamp stamp) {"
c = replace(c, marker, '''static void trace_unresolved_opaque(const ResourceCommandEffects *e, int completed, int maybe,
                                    RcRegistryGraphicsStamp stamp, RcRegistryResult ordered_result) {
    if (e->original_opcode >= 128) return;
    static int enabled;
    int mode = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (!mode) {
        const char *value = getenv("NX2NAVI_EFFECT_ORIGIN_TRACE");
        mode = value && *value == '1' ? 2 : 1;
        __atomic_store_n(&enabled, mode, __ATOMIC_RELAXED);
    }
    if (mode != 2) return;
    const ResourceNativeEmission *native = &e->native;
    const unsigned class = native->mixed ? 0 : native->untracked ? 1 : !native->emissions ? 2 :
        !stamp.point ? 3 : !completed ? 4 : e->opaque_resolved ? 5 : 6;
    static uint32_t samples[2][128][7];
    if (__atomic_fetch_add(&samples[e->origin_world][e->original_opcode][class], 1, __ATOMIC_RELAXED) >= 3) return;
    static const char *const classes[] = {"multiple-recordings", "unattributed-emission", "no-native-marker",
        "unstamped-part", "unknown-completion", "projected-settlement-refused", "ordered-settlement-refused"};
    uint32_t images = 0, buffers = 0, unknown = 0;
    for (const EffectClaim *claim = e->claims; claim; claim = claim->next) {
        if (claim->kind == RC_REGISTRY_IMAGE) ++images;
        else if (claim->kind == RC_REGISTRY_BUFFER) ++buffers;
        else ++unknown;
    }
    rt_log("resource-core opaque-origin unresolved reason=%s world=%u scene=%llu ordinal=%llu opcode=%u program=%llu "
           "writer=%llu reasons=%u gpa_ranges=%u images=%u buffers=%u other=%u marked=%u "
           "part=%llu epoch=%llu stamp_part=%llu stamp_epoch=%llu stamp_point=%llu completed=%d "
           "maybe=%d ordered_status=%d", classes[class], e->origin_world, (unsigned long long)e->position.scene,
           (unsigned long long)e->position.ordinal, e->original_opcode, (unsigned long long)e->original_program,
           (unsigned long long)e->opaque.ticket.id, e->opaque_reasons, e->gpa_ranges, images, buffers, unknown,
           native->emissions, (unsigned long long)native->recording.part, (unsigned long long)native->epoch,
           (unsigned long long)stamp.part, (unsigned long long)stamp.epoch,
           (unsigned long long)stamp.point, completed, maybe, ordered_result);
}

'''+marker)
c = replace(c, "        if (result != RC_REGISTRY_OK) result = rc_registry_write_guard_accumulate(r, guard);",
'''        if (result != RC_REGISTRY_OK) {
            trace_unresolved_opaque(e, completed, maybe, stamp, result);
            result = rc_registry_write_guard_accumulate(r, guard);
        }''')
# A tail disposition cannot cancel unknown emissions from a known mixed recording.
c = replace(c, "    settle_opaque(e, completed, may_have_executed, stamp);", '''    if (e->emitted && unhanded && (e->native.mixed || (e->native.emissions && e->native.untracked)))
        settle_opaque(e, 0, 1, (RcRegistryGraphicsStamp){0});
    else settle_opaque(e, completed, may_have_executed, stamp);''')
write("resource_command_effects.c", c)

h = source("vk_exec.h")
marker = "void vk_exec_effects_recorded(void *declaration, int emitted);"
h = replace(h, marker, "void vk_exec_graphics_effect_emitted(VkExec *);\n" + marker)
write("vk_exec.h", h)

t = source("vk_texture_uses.h")
marker = "uint64_t vk_texture_retain_effect_part(uint64_t fence) {"
t = replace(t, marker, '''uint64_t vk_texture_marked_effect_part(uint64_t fence) {
    if (!fence || fence != vk_exec_recording_fence()) return 0;
    lock();
    TextureUseBatch *batch = texture_use_active(fence, 1);
    const uint64_t id = batch ? batch->id : 0;
    unlock();
    return id;
}

'''+marker)
write("vk_texture_uses.h", t)

for name, count in (("vk_exec.c", 3), ("vk_exec_xfer.c", 5)):
    body = source(name)
    body = repeated(body, "resource_effects_emitted();", "vk_exec_graphics_effect_emitted(ex);", count)
    write(name, body)

d = source("vk_exec_draw.c")
marker = '''    uint64_t opaque_native_command;
    unsigned actual_emissions;'''
d = replace(d, marker, '''    unsigned opaque_reasons;
    int opaque_gpa_only, companion_writes, possible_linear_writes;''')
marker = "static void storage_images_written(VkExec *ex, int ordinary_native) {"
d = replace(d, marker, '''uint64_t vk_texture_marked_effect_part(uint64_t fence);

void vk_exec_graphics_effect_emitted(VkExec *ex) {
    EffectDeclaration *d = effect_current;
    if (!d) {
        resource_effects_emitted();
        return;
    }
    const uint64_t command = vk_exec_recording_command();
    const RcRegistryPosition at = vk_exec_resource_position();
    if (command && command == (uint64_t)(uintptr_t)ex->cb && at.scene == d->position.scene &&
        at.ordinal < UINT64_MAX && at.ordinal + 1 == d->position.ordinal &&
        (resource_effects_is_opaque(d->commands) || d->gpa)) {
        const uint64_t part = vk_texture_marked_effect_part(ex->fence);
        resource_effects_graphics_emitted((RcRegistryNativeRecording){part, command}, vk_sync_graphics_queue_epoch());
    } else resource_effects_emitted();
}

'''+marker)
marker = '''    resource_effects_emitted();
    if (effect_current && effect_current->actual_emissions++ == 0 && ordinary_native && !effect_current->fallback &&
        !ex->tonemap_extent.width && !ex->dc->mo_ovr_on && !vk_dlaa_swap_img)
        effect_current->opaque_native_command = (uint64_t)(uintptr_t)ex->cb;'''
d = replace(d, marker, '''    if (ordinary_native && (!effect_current || !effect_current->fallback) && !ex->tonemap_extent.width &&
        !ex->dc->mo_ovr_on && !vk_dlaa_swap_img) vk_exec_graphics_effect_emitted(ex);
    else resource_effects_emitted();''')

# These helpers are confirmed to issue their own Vulkan writes on ex->cb. The separate vendor-scene helper remains
# on the conservative marker because it can coordinate a distinct destination and queue route.
d = replace(d, '''        ok = vk_aa_record(ex->cb, mode, sv, dv, w, hh);
        if (ok) {
            resource_effects_emitted();''', '''        ok = vk_aa_record(ex->cb, mode, sv, dv, w, hh);
        if (ok) {
            vk_exec_graphics_effect_emitted(ex);''')
a = d.index("if (packed_scene && vk_dlaa_scene_upscale(")
b = d.index("static void op_dispatch(VkExec",a)
prior = d[a:b]
assert prior.count("resource_effects_emitted();") == 2
last = prior.rfind("resource_effects_emitted();")
d = d[:a]+prior[:last]+prior[last:].replace("resource_effects_emitted();","vk_exec_graphics_effect_emitted(ex);",1)+d[b:]

mark = '''    write_class=gfx_shader_guest_writes(shader);
    if((write_class&RC_EFFECT_WRITES_UNKNOWN)'''
d = replace(d, mark, '''    write_class=gfx_shader_guest_writes(shader);
    d->companion_writes |= !!(write_class & (RC_EFFECT_WRITES_BUFFER | RC_EFFECT_WRITES_IMAGE));
    d->possible_linear_writes |= !!(write_class & RC_EFFECT_WRITES_BUFFER);
    if((write_class&RC_EFFECT_WRITES_UNKNOWN)''')
marker = "static int declare_canonical_image_effects(ResourceCommandEffects *commands, const VkNativeEffectSet *effects) {"
d = replace(d, marker, '''enum {
    OPAQUE_SHADER_OR_COMPAT = 1u << 0,
    OPAQUE_NATIVE_DECLARATION = 1u << 1,
    OPAQUE_COMPANION_CLAIM = 1u << 2,
    OPAQUE_GPA_INVENTORY = 1u << 3,
    OPAQUE_GPA_PROJECTION = 1u << 4,
    OPAQUE_FALLBACK = 1u << 5,
    OPAQUE_GPA_COMPANION = 1u << 6,
    OPAQUE_LINEAR_HAZARD = 1u << 7,
};

static int declare_canonical_image_effects(ResourceCommandEffects *commands, const VkNativeEffectSet *effects,
                                           int *companion_claim_failed) {''')
d = replace(d, '''        if (!interval.mapping ||
            resource_effects_add_intervals(commands, &interval, 1, &interval, 1, extent->kind) != RC_REGISTRY_OK)
            exact = 0;''','''        if (!interval.mapping ||
            resource_effects_add_intervals(commands, &interval, 1, &interval, 1, extent->kind) != RC_REGISTRY_OK) {
            if (extent->observed_roles != VN_OUT_OBS_GPA) *companion_claim_failed = 1;
            exact = 0;
        }''')
marker = "    d->gpa_effect_topology = native_effects.topology;"
d = replace(d, marker, '''    if (resource_effects_is_opaque(d->commands)) d->opaque_reasons |= OPAQUE_SHADER_OR_COMPAT;
    if (native_effects.unknown) d->opaque_reasons |= OPAQUE_NATIVE_DECLARATION;
    if (d->gpa_unknown) d->opaque_reasons |= OPAQUE_GPA_INVENTORY;
    if (d->fallback) d->opaque_reasons |= OPAQUE_FALLBACK;
    if (d->gpa_count && d->companion_writes) d->opaque_reasons |= OPAQUE_GPA_COMPANION;
'''+marker)
marker = "    declare_canonical_image_effects(d->commands, &native_effects);"
d = replace(d, marker, '''    int companion_claim_failed = 0;
    const int exact = declare_canonical_image_effects(d->commands, &native_effects, &companion_claim_failed);
    if (companion_claim_failed) d->opaque_reasons |= OPAQUE_COMPANION_CLAIM;
    // A normalized companion claim does not prove which native bytes its emitted writer can reach.
    // Only a shader-only dispatch with no other authored native output can use a GPA-only exclusion.
    if (d->gpa_count) {
        unsigned non_gpa_output = !compute;
        for (uint32_t i = 0; i < native_effects.count; ++i)
            non_gpa_output |= native_effects.extents[i].observed_roles != VN_OUT_OBS_GPA;
        if (non_gpa_output) d->opaque_reasons |= OPAQUE_GPA_COMPANION;
    }
    if (!exact && d->gpa_count && !d->opaque_reasons) {
        d->opaque_gpa_only = 1;
        d->opaque_reasons |= OPAQUE_GPA_PROJECTION;
    }
    d->possible_linear_writes |= d->gpa_unknown || d->gpa_declared || d->gpa_count || d->fallback ||
        (xfer && opcode != OP_COPY_B2T && opcode != OP_COPY_T2T && opcode != OP_CLEAR_TEX);
    if (d->possible_linear_writes && !d->opaque_gpa_only) d->opaque_reasons |= OPAQUE_LINEAR_HAZARD;''')
marker = '''    const int exact_command = d->actual_emissions == 1 && d->opaque_native_command &&
                              d->opaque_native_command == vk_exec_recording_command();'''
d = replace(d, marker, '''    if (resource_effects_is_opaque(d->commands))
        resource_effects_origin(d->commands, d->opcode, d->program_serial, d->opaque_reasons, d->gpa_count,
                                frame_step_world_us() >= 0);
    const ResourceNativeEmission emitted_native = resource_effects_native_emission(d->commands);
    const uint64_t active_part = emitted_native.recording.part ? vk_regular_buffer_current_part(d->position.scene) : 0;
    const int exact_command = emitted_native.emissions && !emitted_native.untracked && !emitted_native.mixed &&
        emitted_native.recording.part == active_part && active_part &&
        emitted_native.epoch == vk_sync_graphics_queue_epoch() &&
        emitted_native.recording.command == vk_exec_recording_command();''')
marker = '''        if (part && exact_command) {
            resource_effects_record_opaque_part((RcRegistryNativeRecording){part, d->opaque_native_command});'''
d = replace(d, marker, '''        if (part && exact_command && part == active_part) {
            resource_effects_record_opaque_part(emitted_native.recording, d->possible_linear_writes);
            // The physical footprint attaches here after this exact actual native command is stamped.''')
write("vk_exec_draw.c", d)

(HERE/"lane.json").write_text(json.dumps({"parent_exe_sha256": PIN, "layout_changes": False,
    "files": dict(sorted(FILES.items()))}, indent=2)+"\n")
print(PIN[:8], len(FILES), "exact emission provenance inputs")

# The registry alias lane owns the matching lower-level interface, applied below only when composing both.
if len(sys.argv) > 2 and sys.argv[2] == "--physical-scope":
    h = source("vk_gpa.h")
    mark = "uint32_t vk_gpa_footprint_count(const VkGpaNativeFootprint *);"
    h = replace(h, mark, mark + "\nint vk_gpa_footprint_range(const VkGpaNativeFootprint *, uint32_t, VkGpaNativeRange *);")
    write("vk_gpa.h", h)
    footprint = source("vk_gpa_native_footprint.inc")
    mark = "VkGpaFootprintRelation vk_gpa_footprint_query("
    footprint = replace(footprint, mark, '''int vk_gpa_footprint_range(const VkGpaNativeFootprint *proof, uint32_t index, VkGpaNativeRange *range) {
    if (!proof || !range || index >= proof->count) return 0;
    *range = proof->ranges[index];
    return 1;
}

'''+mark)
    write("vk_gpa_native_footprint.inc", footprint)
    h = (OUT/"resource_command_effects.h").read_text()
    marker = "int resource_effects_is_opaque(const ResourceCommandEffects *);"
    h = replace(h, marker, marker + '''
// A transferred proof belongs to this exact original issued guard. Other writers retain their own claims.
RcRegistryResult resource_effects_attach_physical(RcRegistryPhysicalWriter);
''')
    write("resource_command_effects.h", h)
    c = (OUT/"resource_command_effects.c").read_text()
    marker = "int resource_effects_is_opaque(const ResourceCommandEffects *e) {"
    c = replace(c, marker, '''RcRegistryResult resource_effects_attach_physical(RcRegistryPhysicalWriter proof) {
    if (!current || !current->emitted || !resource_effects_is_opaque(current) ||
        current->native.untracked || current->native.mixed || !current->native.recording.part)
        return RC_REGISTRY_UNSUPPORTED;
    for (const EffectClaim *c = current->claims; c; c = c->next) {
        if (c->opaque || c->kind == RC_REGISTRY_UNKNOWN) return RC_REGISTRY_UNSUPPORTED;
        if (!c->descriptor.mapping) return RC_REGISTRY_UNSUPPORTED;
        if (c->kind == RC_REGISTRY_IMAGE ? !image_ticket(c).id : !c->ticket.id) return RC_REGISTRY_UNSUPPORTED;
    }
    return rc_registry_write_guard_physical(rc_registry_runtime(), current->opaque.ticket, current->position,
                                             current->native.recording, proof);
}

'''+marker)
    write("resource_command_effects.c", c)
    d = (OUT/"vk_exec_draw.c").read_text()
    marker = "void vk_exec_effects_recorded(void *declaration, int emitted) {"
    d = replace(d, marker, '''static int gpa_effect_disjoint(const void *opaque, uint64_t memory, uint64_t offset, uint64_t bytes) {
    return vk_gpa_footprint_query(opaque, (VkDeviceMemory)(uintptr_t)memory, offset, bytes, 1) ==
        VK_GPA_FOOTPRINT_DISJOINT;
}

static uint32_t gpa_effect_proof_count(const void *opaque) {
    return vk_gpa_footprint_count(opaque);
}

static int gpa_effect_proof_range(const void *opaque, uint32_t index, RcRegistryPhysicalRange *out) {
    VkGpaNativeRange range;
    if (!vk_gpa_footprint_range(opaque, index, &range)) return 0;
    *out = (RcRegistryPhysicalRange){(uint64_t)(uintptr_t)range.memory, range.offset, range.size, range.external};
    return 1;
}

static void gpa_effect_proof_release(void *opaque) {
    vk_gpa_footprint_release(opaque);
}

'''+marker)
    d = replace(d, "            // The physical footprint attaches here after this exact actual native command is stamped.", '''
            if (d->opaque_gpa_only && d->gpa_recorded && d->gpa_binding_part == part) {
                const VkGpaNativeFootprint *scope = vk_gpa_write_footprint(d->gpa);
                if (scope) {
                    vk_gpa_footprint_retain(scope);
                    RcRegistryResult status = resource_effects_attach_physical((RcRegistryPhysicalWriter){
                        .owner = (void *)scope, .disjoint = gpa_effect_disjoint, .release = gpa_effect_proof_release,
                        .count = gpa_effect_proof_count, .range = gpa_effect_proof_range});
                    if (status != RC_REGISTRY_OK) vk_gpa_footprint_release(scope);
                    if (rt_knob("EFFECT_ORIGIN_TRACE", "0")) {
                        static unsigned sampled[2][2];
                        const unsigned world = frame_step_world_us() >= 0;
                        const int attached = status == RC_REGISTRY_OK;
                        if (__atomic_fetch_add(&sampled[world][attached], 1, __ATOMIC_RELAXED) < 12)
                            rt_log("resource-core opaque-origin finite-gpa world=%u scene=%llu ordinal=%llu part=%llu "
                                   "native_ranges=%u attached=%d result=%d", world, (unsigned long long)d->position.scene,
                                   (unsigned long long)d->position.ordinal, (unsigned long long)part,
                                   vk_gpa_footprint_count(scope), status == RC_REGISTRY_OK, status);
                    }
                }
            }''')
    write("vk_exec_draw.c", d)

(HERE/"lane.json").write_text(json.dumps({"parent_exe_sha256": PIN, "layout_changes": False,
    "files": dict(sorted(FILES.items()))}, indent=2)+"\n")
print(PIN[:8], len(FILES), "exact emission provenance inputs")

