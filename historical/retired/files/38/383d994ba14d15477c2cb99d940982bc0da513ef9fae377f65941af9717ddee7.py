from pathlib import Path
from hashlib import sha256
import json
HERE=Path(__file__).resolve().parent
PARENT=HERE.parent/'resource-core-hybrid-12g'
PLACED=HERE.parent/'resource-core-hybrid-placed-opaque/physical-frontier-72c6b93d/runtime'
BASE=PARENT/'inputs/runtime'
DEST=HERE/'lane/runtime'
DEST.mkdir(parents=True,exist_ok=True)
pins=json.loads((PARENT/'input-manifest.json').read_text())['effective_source_inputs']
changes={}
def get(name):
    candidate=PLACED/name
    if candidate.is_file(): return candidate.read_text(encoding='utf8')
    raw=(BASE/name).read_bytes()
    assert sha256(raw).hexdigest()==pins[f'runtime/{name}'], name
    return raw.decode('utf8').replace('\r\n','\n')
def put(name,s):
    leaf=DEST/name
    leaf.write_text(s,encoding='utf8',newline='\n')
    changes[f'runtime/{name}']={'sha256':sha256(leaf.read_bytes()).hexdigest()}
def edit(s,old,new):
    assert s.count(old)==1, (old,s.count(old))
    return s.replace(old,new)
h=get('resource_core_registry.h')
anchor='typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;'
h=edit(h,anchor,anchor+'''
typedef struct { uint64_t epoch, point, part; } RcRegistryGraphicsStamp;
typedef struct {
    RcRegistryPosition seed;
    uint64_t epoch, point, revision;
} RcRegistryOpaqueFrontier;''')
anchor='RcRegistryResult rc_registry_write_guard_accumulate(RcRegistry *, RcRegistryWrite);'
h=edit(h,anchor,anchor+'''
// Physically completed graphics work contributes to a bounded aggregate. Its written bytes remain unknown.
RcRegistryResult rc_registry_write_guard_complete_graphics(RcRegistry *, RcRegistryWrite,
    RcRegistryPosition, RcRegistryGraphicsStamp);
RcRegistryOpaqueFrontier rc_registry_opaque_frontier_before(RcRegistry *, uint64_t epoch, RcRegistryPosition full_seed);''')
anchor='''int rc_registry_placed_image_read_current(RcRegistry *, RcRegistryImageBinding, RcInterval,
    RcRegistryPosition output, RcRegistryPosition established, RcRegistryPosition read, int queued_predecessor);'''
h=edit(h,anchor,anchor+'''
int rc_registry_placed_image_read_frontier(RcRegistry *, RcRegistryImageBinding, RcInterval,
    RcRegistryPosition output, RcRegistryPosition established, RcRegistryPosition read, int queued_predecessor,
    uint64_t graphics_epoch, RcRegistryOpaqueFrontier);''')
put('resource_core_registry.h',h)
c=get('resource_core_registry.c')
c=edit(c,'    uint32_t guards, unresolved_guard;','''    uint32_t guards, unresolved_guard, completed_graphics_guard;
    uint64_t completed_graphics_epoch, completed_graphics_point;''')
c=edit(c,'        if (r->unresolved_guard==i) r->unresolved_guard=0;','''        if (r->unresolved_guard == i) r->unresolved_guard = 0;
        if (r->completed_graphics_guard == i) {
            r->completed_graphics_guard = 0;
            r->completed_graphics_epoch = r->completed_graphics_point = 0;
        }''')
c=edit(c,'''    RcRegistryPosition established;
} PlacedPhysicalRead;''','''    RcRegistryPosition established;
    RcRegistryOpaqueFrontier frontier;
} PlacedPhysicalRead;''')
c=edit(c,'''    const NativeImageRead *wanted = &state->logical;
    if (w == state->owner) return 0;''','''    const NativeImageRead *wanted = &state->logical;
    if (w == state->owner) return 0;
    const RcRegistryOpaqueFrontier cut = state->frontier;
    if (i == r->completed_graphics_guard && cut.epoch &&
        cut.epoch == r->completed_graphics_epoch && w->id <= cut.revision &&
        r->completed_graphics_point <= cut.point &&
        !rc_registry_position_compare(cut.seed, state->established) &&
        rc_registry_position_compare(w->visibility_latest, cut.seed) < 0)
        return 0;''')
c=edit(c,'''    lock_registry(r);
    Writer *w = writer_of(r, image.hold);
    PlacedPhysicalRead state = {{established, read, image}, w, established};''','''    return rc_registry_placed_image_read_frontier(r, image, whole, output, established, read,
        queued_predecessor, 0, (RcRegistryOpaqueFrontier){0});
}

int rc_registry_placed_image_read_frontier(RcRegistry *r, RcRegistryImageBinding image, RcInterval whole,
        RcRegistryPosition output, RcRegistryPosition established, RcRegistryPosition read, int queued_predecessor,
        uint64_t graphics_epoch, RcRegistryOpaqueFrontier cut) {
    if (!r || !image.image || !rc_registry_position_valid(established) || !rc_registry_position_valid(output) ||
        !rc_registry_position_valid(read) || rc_registry_position_compare(established, output) > 0 ||
        rc_registry_position_compare(output, read) >= 0) return 0;
    if (cut.epoch != graphics_epoch) cut = (RcRegistryOpaqueFrontier){0};
    lock_registry(r);
    Writer *w = writer_of(r, image.hold);
    const RcRegistryNativeAttachment *version = w ? w->native_attachment : NULL;
    if (!version || !version->version || rc_registry_position_compare(version->initialized, cut.seed) ||
        rc_registry_position_compare(version->output, output))
        cut = (RcRegistryOpaqueFrontier){0};
    PlacedPhysicalRead state = {{established, read, image}, w, established, cut};''')
anchor='RcRegistryWrite rc_registry_unresolved_guard(RcRegistry *r) {'
c=edit(c,anchor,'''RcRegistryResult rc_registry_write_guard_complete_graphics(RcRegistry *r, RcRegistryWrite ticket,
        RcRegistryPosition at, RcRegistryGraphicsStamp dispatched) {
    if (!r || !rc_registry_position_valid(at) || !(at.ordinal & 1) ||
        !dispatched.epoch || !dispatched.point || !dispatched.part) return RC_REGISTRY_INVALID;
    lock_registry(r);
    Writer *w = writer_of(r, ticket);
    if (r->stats.fail_closed || !w || w->state != WRITE_PENDING || !w->guard || w->kind != RC_REGISTRY_UNKNOWN ||
        w->diagnostic_guard_reason != RC_REGISTRY_GUARD_COMMAND_OPAQUE ||
        w->opaque_recording.part != dispatched.part || !w->opaque_recording.command ||
        rc_registry_position_compare(w->position, at) ||
        (r->completed_graphics_guard && r->completed_graphics_epoch != dispatched.epoch)) {
        unlock_registry(r);
        return RC_REGISTRY_STALE;
    }
    const uint64_t revision = identity(r);
    if (!revision) {
        unlock_registry(r);
        return RC_REGISTRY_EXHAUSTED;
    }

    // Completion observations can arrive out of order. A seed captured before a late callback must
    // still reject the newly enlarged aggregate, even when its queue point and ordinal stay the same.
    invalidate(r, (RcSourceRange){0});
    if (dispatched.point > r->completed_graphics_point) r->completed_graphics_point = dispatched.point;
    if (r->completed_graphics_guard) {
        Writer *summary = &r->writers[r->completed_graphics_guard];
        summary->visibility_latest = gpu_visibility_latest(summary->visibility_latest, at);
        summary->id = summary->producer_order = revision;
        free_writer(r, ticket.index);
    } else {
        w->id = w->producer_order = revision;
        w->diagnostic_flags |= RC_REGISTRY_DIAG_COMPLETED;
        w->unordered = 1;
        w->visibility_latest = at;
        w->position = w->visibility_position = (RcRegistryPosition){0};
        w->opaque_recording = (RcRegistryNativeRecording){0};
        writer_set_state(r, w, WRITE_FOREIGN);
        r->completed_graphics_guard = ticket.index;
        r->completed_graphics_epoch = dispatched.epoch;
    }
    unlock_registry(r);
    return RC_REGISTRY_OK;
}

RcRegistryOpaqueFrontier rc_registry_opaque_frontier_before(RcRegistry *r, uint64_t epoch, RcRegistryPosition full_seed) {
    RcRegistryOpaqueFrontier cut = {0};
    if (!r || !epoch || !rc_registry_position_valid(full_seed) || !(full_seed.ordinal & 1)) return cut;
    lock_registry(r);
    if (r->completed_graphics_guard && r->completed_graphics_epoch == epoch &&
        rc_registry_position_compare(r->writers[r->completed_graphics_guard].visibility_latest, full_seed) < 0) {
        cut = (RcRegistryOpaqueFrontier){full_seed, epoch, r->completed_graphics_point,
            r->writers[r->completed_graphics_guard].id};
    }
    unlock_registry(r);
    return cut;
}

'''+anchor)
c=edit(c,'''            if (old->diagnostic_guard_reason != w->diagnostic_guard_reason)
                old->diagnostic_guard_reason = RC_REGISTRY_GUARD_UNCLASSIFIED;''','''            if (old->diagnostic_guard_reason != w->diagnostic_guard_reason)
                old->diagnostic_guard_reason = RC_REGISTRY_GUARD_UNCLASSIFIED;
            if (old->opaque_recording.part != w->opaque_recording.part ||
                old->opaque_recording.command != w->opaque_recording.command)
                old->opaque_recording = (RcRegistryNativeRecording){0};''')
put('resource_core_registry.c',c)
h=get('resource_command_effects.h')
c=get('resource_command_effects.c')
args='''    int (*known_handed)(const void *),
    void *owner, void (*release)(void *part, void *owner, int known_unhanded))'''
extra='''    int (*known_handed)(const void *), RcRegistryGraphicsStamp (*graphics_stamp)(const void *),
    void *owner, void (*release)(void *part, void *owner, int known_unhanded))'''
h=edit(h,args,extra)
c=edit(c,args,extra)
c=edit(c,'    int (*known_handed)(const void *);\n    void (*release)', '    int (*known_handed)(const void *);\n    RcRegistryGraphicsStamp (*graphics_stamp)(const void *);\n    void (*release)')
c=edit(c,'{current->dispositions, part, owner, known_unhanded, known_handed, release}', '{current->dispositions, part, owner, known_unhanded, known_handed, graphics_stamp, release}')
c=edit(c,'static void settle_opaque(ResourceCommandEffects *e,int completed,int maybe) {',
'''static void settle_opaque(ResourceCommandEffects *e, int completed, int maybe, RcRegistryGraphicsStamp stamp) {''')
c=edit(c,'''        if (result!=RC_REGISTRY_OK) result=rc_registry_write_guard_accumulate(r,guard);
    }
    if (result!=RC_REGISTRY_OK) rc_registry_fail_closed(r);
}
int resource_effects_was_emitted''','''        if (result != RC_REGISTRY_OK && completed && !e->opaque_resolved && stamp.part)
            result = rc_registry_write_guard_complete_graphics(r, guard, e->position, stamp);
        if (result != RC_REGISTRY_OK) result = rc_registry_write_guard_accumulate(r, guard);
    }
    if (result != RC_REGISTRY_OK) rc_registry_fail_closed(r);
}
int resource_effects_was_emitted''')
c=edit(c,'    settle_opaque(e,completed,may_have_executed);','''    RcRegistryGraphicsStamp stamp = {0};
    if (completed && (part == RC_EFFECT_PART_HANDED || part == RC_EFFECT_PART_COMPLETED) && e->dispositions &&
        e->dispositions->graphics_stamp)
        stamp = e->dispositions->graphics_stamp(e->dispositions->part);
    settle_opaque(e, completed, may_have_executed, stamp);''')
c=edit(c,'            settle_opaque(e,0,0);','            settle_opaque(e, 0, 0, (RcRegistryGraphicsStamp){0});')
put('resource_command_effects.h',h)
put('resource_command_effects.c',c)
h=get('vk.h')
anchor='void vk_sync_start(void);                  // vk_init (fatal without a device) and the completion thread; idempotent'
put('vk.h',edit(h,anchor,anchor+'\nuint64_t vk_sync_graphics_queue_epoch(void);'))
c=get('vk_sync.c')
anchor='static uint64_t actual_queue_point; // graphics queue lock; never reused during the process'
c=edit(c,anchor,anchor+'''
static uint64_t graphics_queue_epoch; // Published when a new device's graphics submission path starts.

uint64_t vk_sync_graphics_queue_epoch(void) {
    return __atomic_load_n(&graphics_queue_epoch, __ATOMIC_ACQUIRE);
}''')
anchor='''        VkCtx *c = vk_ctx();
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                      .queueFamilyIndex = c->gfx_family};'''
c=edit(c,anchor,anchor.replace('        VkCommandPoolCreateInfo', '''        if (!__atomic_add_fetch(&graphics_queue_epoch, 1, __ATOMIC_RELEASE))
            rt_fatal("vk: graphics queue incarnation exhausted");
        VkCommandPoolCreateInfo'''))
put('vk_sync.c',c)
h=get('vk_texture_uses.h')
h=edit(h,'''    uint32_t refs, handover, completed;
} TextureEffectPart;''','''    uint32_t refs, handover, completed;
    RcRegistryGraphicsStamp graphics;
} TextureEffectPart;''')
anchor='static void effect_part_dispose(void *part, void *owner, int known_unhanded) {'
h=edit(h,anchor,'''static RcRegistryGraphicsStamp effect_part_graphics_stamp(const void *opaque) {
    const TextureEffectPart *part = opaque;
    if (__atomic_load_n(&part->handover, __ATOMIC_ACQUIRE) != TEXTURE_BATCH_HANDED)
        return (RcRegistryGraphicsStamp){0};
    return part->graphics;
}

'''+anchor)
h=edit(h,'''    if (part) resource_effects_retain_part_disposition(part, effect_part_known_unhanded, effect_part_known_handed, part, effect_part_dispose);''',
'''    if (part) resource_effects_retain_part_disposition(part, effect_part_known_unhanded, effect_part_known_handed,
        effect_part_graphics_stamp, part, effect_part_dispose);''')
h=edit(h,'''    if (batch->effect_part)
        __atomic_store_n(&batch->effect_part->handover, TEXTURE_BATCH_HANDED, __ATOMIC_RELEASE);''',
'''    if (batch->effect_part) {
        batch->effect_part->graphics = (RcRegistryGraphicsStamp){vk_sync_graphics_queue_epoch(), queue_point, batch->id};
        __atomic_store_n(&batch->effect_part->handover, TEXTURE_BATCH_HANDED, __ATOMIC_RELEASE);
    }''')
put('vk_texture_uses.h',h)
h=get('vk_native_custody_memory.inc')
h=edit(h,'    VkPlacedLayout placed_layout;', '    VkPlacedLayout placed_layout;\n    RcRegistryOpaqueFrontier placed_frontier;')
h=edit(h,'    VkNativeImageHold *hold = native_image_register(image);','    VkNativeImageHold *hold = native_image_register(image, 1);')
put('vk_native_custody_memory.inc',h)
c=get('vk_native_image_plane_memory.inc')
c=edit(c,'        peer->placed_layout = (VkPlacedLayout){0};',
       '        peer->placed_layout = (VkPlacedLayout){0};\n        peer->placed_frontier = (RcRegistryOpaqueFrontier){0};')
c=edit(c,'''    const int current = retained && rc_registry_placed_image_read_current(registry, binding, plane->interval,
        version->output, hold->placed_layout.at.initialized, read, 0);''',
'''    const int current = retained && rc_registry_placed_image_read_frontier(registry, binding, plane->interval,
        version->output, hold->placed_layout.at.initialized, read, 0, vk_sync_graphics_queue_epoch(), hold->placed_frontier);''')
c=edit(c,'''        hold->placed_layout = (VkPlacedLayout){.at = plane->initialization};''',
'''        hold->placed_layout = (VkPlacedLayout){.at = plane->initialization};
        hold->placed_frontier = rc_registry_opaque_frontier_before(registry, vk_sync_graphics_queue_epoch(), output);''')
c=edit(c,'''        rc_registry_placed_image_read_current(rc_registry_runtime(), plane_binding(hold), hold->plane.interval,
            version.output, hold->placed_layout.at.initialized, read, already_queued)) {''',
'''        rc_registry_placed_image_read_frontier(rc_registry_runtime(), plane_binding(hold), hold->plane.interval,
            version.output, hold->placed_layout.at.initialized, read, already_queued,
            vk_sync_graphics_queue_epoch(), hold->placed_frontier)) {''')
c=edit(c,'''        native_plane_watch_lost(&hold->plane, "compatibility-write-before-load");''',
       '''        native_plane_watch_lost(&hold->plane, "compatibility-write-before-load");
        hold->placed_frontier = (RcRegistryOpaqueFrontier){0};''')
c=edit(c,'''        rc_registry_native_attachment_discard(registry, binding);
        plane->output = (RcRegistryPosition){0};
        return 0;''','''        rc_registry_native_attachment_discard(registry, binding);
        plane->output = (RcRegistryPosition){0};
        hold->placed_frontier = (RcRegistryOpaqueFrontier){0};
        return 0;''')
c=edit(c,'''        if (!published) {
            rc_registry_native_attachment_discard(registry, binding);
            plane->output = (RcRegistryPosition){0};
        }''','''        if (!published) {
            rc_registry_native_attachment_discard(registry, binding);
            plane->output = (RcRegistryPosition){0};
            hold->placed_frontier = (RcRegistryOpaqueFrontier){0};
        }''')
put('vk_native_image_plane_memory.inc',c)
for file in sorted(PLACED.iterdir()):
    if file.is_file() and f'runtime/{file.name}' not in changes:
        target=DEST/file.name
        target.write_bytes(file.read_bytes())
        changes[f'runtime/{file.name}']={'sha256':sha256(target.read_bytes()).hexdigest()}
manifest={'parent_exe_sha256':'72c6b93db1d23c2defcdcf4dd2ff78f1529aa24ba33fb8521a50fa58a0260795','layout_changes':False,'files':dict(sorted(changes.items()))}
(HERE/'lane.json').write_text(json.dumps(manifest,indent=2)+'\n')
print(f'{len(changes)} exact source overrides')

