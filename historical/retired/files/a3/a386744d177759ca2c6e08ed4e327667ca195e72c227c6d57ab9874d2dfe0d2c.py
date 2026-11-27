from pathlib import Path

lane = Path(__file__).resolve().parent
base = lane.parent / "resource-core-hybrid-player-partial-prefix/inputs/runtime"
source = (base / "vk_exec_draw.c").read_text()


def change(old, new):
    global source
    assert source.count(old) == 1, (old, source.count(old))
    source = source.replace(old, new)


change("} PreparedSlot;\ntypedef struct {", """} PreparedSlot;

typedef struct {
    const CbRes *owner;
    uint64_t fence;
    VkUsnapLease lease;
    VkDescriptorBufferInfo descriptor;
} MixedUniformBinding;

typedef struct {""")
change("    unsigned inline_uniform_count, inline_uniform_binding;", """    unsigned inline_uniform_count, inline_uniform_binding;
    MixedUniformBinding mixed_uniform[8][18];""")
change("static VkDescriptorBufferInfo ubo_info(VkExec *ex, int st, int slot) {", """// Carry this submission's immutable snapshot address directly into a later mixed binding.
// Its current operation still enters regular_submit_snapshot and records its effect input.
static int mixed_uniform_descriptor(VkExec *ex, MixedUniformBinding *binding, uint64_t address,
                                     uint64_t bytes, uint64_t align, VkDescriptorBufferInfo *out,
                                     VkUsnapLease *lease) {
    if (binding && binding->owner == ex->dc->res && binding->fence == ex->fence &&
        binding->lease.addr == address && binding->lease.size == bytes && binding->lease.align == align &&
        vk_usnap_lease_valid(&binding->lease)) {
        *out = binding->descriptor;
        *lease = binding->lease;
        return 1;
    }
    if (!vk_usnap_find_lease(address, bytes, align, out, lease)) {
        if (binding) *binding = (MixedUniformBinding){0};
        return 0;
    }
    if (binding) *binding = (MixedUniformBinding){ex->dc->res, ex->fence, *lease, *out};
    return 1;
}

static VkDescriptorBufferInfo ubo_info_with_binding(VkExec *ex, int st, int slot, MixedUniformBinding *binding) {""")
change("        int snapped = extent && vk_usnap_find_lease(b->addr, extent, align, &bi, &lease);",
       "        int snapped = extent && mixed_uniform_descriptor(ex, binding, b->addr, extent, align, &bi, &lease);")
change("typedef struct ShaderBufferSelection ShaderBufferSelection;", """static VkDescriptorBufferInfo ubo_info(VkExec *ex, int st, int slot) {
    return ubo_info_with_binding(ex, st, slot, NULL);
}

typedef struct ShaderBufferSelection ShaderBufferSelection;""")
change("""    if (recipe && !prepared) recipe = NULL;
    if (plane_sample_gate_changed(ex, info, &plane_gate)) goto choose_binding_route;
    DescriptorState *state""","""    if (recipe && !prepared) recipe = NULL;
    if (plane_sample_gate_changed(ex, info, &plane_gate)) goto choose_binding_route;
    const VkBindRecipe *mixed = gfx && !recipe && (cpu_sample || exact_inputs) && !native_opcode &&
        !ex->tonemap_extent.width && !cx->mfb_stage && !cx->mo_ovr_on && resource_prep_mode() ?
        binding_recipe(ex, info) : NULL;
    // A mixed recipe fixes layout and packet boundaries. Special inputs still take their original
    // ordered resolvers, including feedback, inline uniform, storage writes and CPU-sample retry.
    DescriptorState *state""")
change("    } else for (uint32_t s = 0, i0 = 0; s < n_sets; s++) {", """    } else if (mixed) {
        n_sets = mixed->n_sets;
        need_w = mixed->need_w;
        for (uint32_t s = 0; s < n_sets; s++) {
            lo[s] = mixed->sets[s].lo, hi[s] = mixed->sets[s].hi, d0[s] = mixed->sets[s].first;
        }
    } else for (uint32_t s = 0, i0 = 0; s < n_sets; s++) {""")
change("""        if (n_sets == 2 && i == lo[1]) d0[1] = nd;
        VkDescSlot *o = &d[nd];""", """        if (!mixed && n_sets == 2 && i == lo[1]) d0[1] = nd;
        VkDescSlot *o = &d[nd];""")
change("""                o[k].buffer = ubo_info(ex, st, r->slot + (int)k);
                cx->inline_uniform_binding = 0;""", """                const int slot = r->slot + (int)k;
                MixedUniformBinding *slot_binding = mixed && slot >= 3 && slot - 3 < 18 ?
                    &cx->mixed_uniform[st][slot - 3] : NULL;
                o[k].buffer = ubo_info_with_binding(ex, st, slot, slot_binding);
                cx->inline_uniform_binding = 0;""")
change("""        if (prepared) {
            packet = prepared->set[s].packet;
            if (!packet) {""","""        if (prepared || mixed) {
            packet = prepared ? prepared->set[s].packet : NULL;
            if (!packet) {""")
change("""                prepared->set[s].packet = packet;
            }
            if (prep_mode == 2""","""                if (prepared) prepared->set[s].packet = packet;
            }
            if (prep_mode == 2""")
change("            VkDescriptorSet set = packet ? prepared->set[s].allocated : VK_NULL_HANDLE;",
       "            VkDescriptorSet set = packet && prepared ? prepared->set[s].allocated : VK_NULL_HANDLE;")
change("            if (packet) prepared->set[s].allocated = set;",
       "            if (packet && prepared) prepared->set[s].allocated = set;")

(lane / "lane/runtime/vk_exec_draw.c").write_text(source)
