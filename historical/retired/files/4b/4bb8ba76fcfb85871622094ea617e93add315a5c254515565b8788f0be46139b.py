"""Layer independent real graphics effects around the verified placed depth probe."""
from pathlib import Path


HERE = Path(__file__).resolve().parent
MODES = {"settled": 1, "later": 2, "unstamped": 3, "canceled": 4}


def one(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f"Focused frontier substrate changed: {before[:100]}")
    return source.replace(before, after, 1)


def attachment(source):
    anchor = "static int fp_rendered_depth(const GfxBackend *b, uint8_t *guest, int keep_in_flight, int opaque) {"
    helpers = (HERE / "frontier_effect.inc").read_text(encoding="utf-8")
    source = one(source, anchor, helpers + "\n" + anchor)
    anchor = "    if (fp_program(&program)) return 1;"
    source = one(source, anchor, anchor + '''
    FpProgram other = {0};
    tex_t outsider;
    RcRegistryOpaqueFrontier previous = {0};
    uint64_t superseding = 0;
    if (fp_frontier_case) {
        if (fp_program(&other)) return 1;
        xi_init_texture(&outsider, &host, 0x70000, NVN_FORMAT_RGBA8);
        fp_frontier_program = &other.program;
        // Every arm has a genuinely issued and physically completed unresolved graphics effect.
        const uint64_t settled = fp_frontier_draw(b, &other, &outsider, 1, 0);
        CHECK(settled && fp_frontier_stat.stamped && fp_frontier_stat.closed && fp_frontier_stat.completed && !fp_frontier_stat.maybe,
              "actual earlier opaque draw settled with a real graphics queue stamp");
        previous = rc_registry_opaque_frontier_before(rc_registry_runtime(), vk_sync_graphics_queue_epoch(),
            (RcRegistryPosition){settled + 1, 1});
        CHECK(previous.epoch && previous.point && previous.revision, "actual closed opaque prefix confirmed");
        if (fp_frontier_case == 3 || fp_frontier_case == 4) {
            superseding = fp_frontier_draw(b, &other, &outsider, fp_frontier_case, fp_frontier_case == 4);
            CHECK(superseding && (fp_frontier_case == 4 ? fp_frontier_stat.unhanded && !fp_frontier_stat.completed :
                  !fp_frontier_stat.closed && fp_frontier_stat.completed), "actual unknown or canceled later effect");
        }
    }
''')
    anchor = '    CHECK(seed_scene, "real known full source and destination Vulkan initialization");'
    source = one(source, anchor, anchor + '''
    if (fp_frontier_case == 2) {
        superseding = fp_frontier_draw(b, &other, &outsider, 2, 0);
        CHECK(superseding > seed_scene && fp_frontier_stat.stamped && fp_frontier_stat.closed && fp_frontier_stat.completed,
              "different real completed opaque output after source initialization");
    }
''')
    anchor = "    fp_uncertified_seed = 0;"
    return one(source, anchor, '''    if (fp_frontier_case) {
        const RcRegistryWrite unknown = rc_registry_unresolved_guard(rc_registry_runtime());
        printf("focused-placed-frontier: mode=%u seed=%llu reader=%llu superseding=%llu settled_epoch=%llu "
               "settled_point=%llu settled_revision=%llu unresolved=%llu source_birth=%llu pixels=%u guards=%u\\n",
               fp_frontier_case, (unsigned long long)seed_scene, (unsigned long long)reader,
               (unsigned long long)superseding, (unsigned long long)previous.epoch, (unsigned long long)previous.point,
               (unsigned long long)previous.revision, (unsigned long long)unknown.id,
               (unsigned long long)in.generation, XI_WIDTH * XI_HEIGHT, 2 * XI_GUARD + XI_HEIGHT*(XI_PITCH-XI_WIDTH*4));
    }
''' + anchor)


def execute(source):
    anchor = "    return focused_transfer_disposition(ex->fence, ex->recorded - part_start);"
    return one(source, anchor, "    extern int focused_frontier_disposition(uint64_t, int);\n"
        "    return focused_frontier_disposition(ex->fence, focused_transfer_disposition(ex->fence, ex->recorded - part_start));")


def draw(source):
    anchor = "    declare_canonical_image_effects(d->commands, &native_effects);"
    source = one(source, anchor, "    extern unsigned focused_frontier_guard(const prog_t *, unsigned);\n"
        "    if (focused_frontier_guard(d->program, opcode)) native_effects.unknown = 1;\n" + anchor)
    anchor = "static void storage_images_written(VkExec *ex, int ordinary_native) {"
    source = one(source, anchor, anchor + '''
    extern unsigned focused_frontier_guard(const prog_t *, unsigned);
    if (effect_current && focused_frontier_guard(ex->prog, effect_current->opcode) == 3) ordinary_native = 0;
''')
    return source


def effects(source):
    anchor = "    settle_opaque(e, completed, may_have_executed, stamp);"
    source = one(source, anchor, '''    extern void focused_frontier_note(RcRegistryPosition at, int opaque, int completed, int maybe,
                                    int unhanded, RcRegistryGraphicsStamp stamp);
    focused_frontier_note(e->position, e->opaque.ticket.id && !e->opaque_resolved, completed, may_have_executed, unhanded, stamp);
''' + anchor)
    start = source.index("static void settle_opaque(")
    end = source.index("\nint resource_effects_was_emitted", start)
    section = source[start:end]
    section = one(section, "    RcRegistryResult result=RC_REGISTRY_STALE;", "    int closed = 0;\n    RcRegistryResult result=RC_REGISTRY_STALE;")
    section = one(section, "        if (result != RC_REGISTRY_OK && completed && !e->opaque_resolved && stamp.part)\n"
                           "            result = rc_registry_write_guard_complete_graphics(r, guard, e->position, stamp);",
        "        if (result != RC_REGISTRY_OK && completed && !e->opaque_resolved && stamp.part) {\n"
        "            result = rc_registry_write_guard_complete_graphics(r, guard, e->position, stamp);\n"
        "            closed = result == RC_REGISTRY_OK;\n        }")
    section = one(section, "    if (result != RC_REGISTRY_OK) rc_registry_fail_closed(r);",
        "    extern void focused_frontier_settled(RcRegistryPosition, int, RcRegistryResult);\n"
        "    focused_frontier_settled(e->position, closed, result);\n    if (result != RC_REGISTRY_OK) rc_registry_fail_closed(r);")
    return source[:start] + section + source[end:]


def entry(source):
    anchor = '    const char *placed = getenv("NX2NAVI_PLACED_PROBE");'
    return one(source, anchor, '''    const char *frontier = getenv("NX2NAVI_PLACED_FRONTIER_PROBE");
    if (frontier) fp_frontier_case = (unsigned)atoi(frontier);
''' + anchor)


def augment(original, payloads, put):
    key = "runtime/focused_placed_attachment.inc"
    put("focused_placed_attachment.inc", attachment(payloads[key].decode()))
    put("vk_exec_probe.c", entry(payloads["runtime/vk_exec_probe.c"].decode()))
    put("vk_exec.c", execute(payloads["runtime/vk_exec.c"].decode()))
    put("vk_exec_draw.c", draw(original("vk_exec_draw.c")))
    put("resource_command_effects.c", effects(original("resource_command_effects.c")))
