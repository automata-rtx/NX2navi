from pathlib import Path

root=Path(__file__).resolve().parent
lane=root/'lane/runtime'
base=root/'baseline/runtime'
def edit(name,old,new):
    path=lane/name
    src=path if path.exists() else base/name
    text=src.read_text(encoding='utf-8-sig')
    assert text.count(old)==1, (name,old,text.count(old))
    path.write_text(text.replace(old,new),encoding='utf-8',newline='\n')

edit('vk_native_effects.h','void vk_native_effect_unordered(RcRegistryPosition at);',
     'void vk_native_effect_unordered(RcRegistryPosition at);\n'
     'VkNativeEffectResult vk_native_effect_writer_check(RcSourceRange target, RcRegistryPosition output,\n'
     '    VkImage image, uint32_t storage_slot);')
edit('vk_native_effect_history.inc','VkNativeEffectResult vk_native_effect_check(RcSourceRange target, RcRegistryPosition initialized,',
     '''VkNativeEffectResult vk_native_effect_writer_check(RcSourceRange target, RcRegistryPosition output,
    VkImage image, uint32_t storage_slot) {
    if (!rc_range_valid(target) || !rc_registry_position_valid(output) || !(output.ordinal & 1) ||
        !image || !storage_slot || !rc_registry_position_open(rc_registry_runtime(), output)) return VK_NATIVE_EFFECT_UNSEALED;
    plat_mutex_lock(&native_effect_lock);
    const uint32_t slot = (uint32_t)((output.ordinal / 2) % NATIVE_EFFECT_HISTORY);
    const VkNativeEffectSet *effects = &native_effect_history[slot].effects;
    VkNativeEffectResult result = VK_NATIVE_EFFECT_UNSEALED;
    if (output.scene == native_effect_scene && native_effect_poison != native_effect_epoch &&
        native_effect_history[slot].epoch == native_effect_epoch && native_effect_history[slot].ordinal == output.ordinal) {
        result = effects->topology != vk_native_effect_topology() ? VK_NATIVE_EFFECT_TOPOLOGY :
            effects->unknown ? VK_NATIVE_EFFECT_UNKNOWN : VK_NATIVE_EFFECT_NO_EXACT_WRITER;
        if (result == VK_NATIVE_EFFECT_NO_EXACT_WRITER) {
            for (uint32_t i = 0; i < effects->count; ++i) {
                const VkNativeEffectExtent *extent = &effects->extents[i];
                if (!rc_range_overlap(target, extent->range)) continue;
                if (result != VK_NATIVE_EFFECT_NO_EXACT_WRITER || extent->image != image ||
                    extent->slot != storage_slot || !rc_range_equal(target, extent->range)) {
                    result = VK_NATIVE_EFFECT_CONFLICT;
                    break;
                }
                result = VK_NATIVE_EFFECT_READY;
            }
        }
    }
    plat_mutex_unlock(&native_effect_lock);
    return result;
}

VkNativeEffectResult vk_native_effect_check(RcSourceRange target, RcRegistryPosition initialized,''')
edit('vk_native_output_draw.inc',
     '    VkNativeOutputCoverage coverage;\n    refusal = "unproved-coverage";',
     '''    RcRegistryPosition output_cut = at;
    output_cut.ordinal |= 1;
    refusal = "unproved-canonical-writes";
    if (vk_native_effect_writer_check(target.interval.range, output_cut, image, (uint32_t)output->res->slot + 1) !=
        VK_NATIVE_EFFECT_READY) goto refused;
    VkNativeOutputCoverage coverage;
    refusal = "unproved-coverage";''')
edit('vk_native_output_draw.inc','static uint64_t windows[3];','static uint64_t windows[4];')
edit('vk_native_output_draw.inc',
     '        const unsigned reason = !strcmp(refusal, "c0-packet-unavailable") ? 0 : !strcmp(refusal, "storage-plane-unavailable") ? 1 : 2;',
     '        const unsigned reason = !strcmp(refusal, "c0-packet-unavailable") ? 0 :\n'
     '            !strcmp(refusal, "storage-plane-unavailable") ? 1 : !strcmp(refusal, "unproved-canonical-writes") ? 2 : 3;')
edit('vk_native_custody.h','    uint32_t content_slot;\n    VkNativeOutputVersion completed_output;',
     '    uint32_t content_slot;')
edit('vk_native_custody_memory.inc','    VkNativeImageFact fact;\n    unsigned uses;',
     '    VkNativeImageFact fact;\n    VkNativeOutputVersion completed_output;\n    unsigned uses;')
edit('vk_native_custody_memory.inc',
     '    hold->fact = (VkNativeImageFact){.generation = hold->fact.generation, .placement = hold->fact.placement};',
     '    hold->fact = (VkNativeImageFact){.generation = hold->fact.generation, .placement = hold->fact.placement};\n'
     '    hold->completed_output = (VkNativeOutputVersion){0};')
edit('vk_native_custody_memory.inc','    hold->fact = (VkNativeImageFact){.generation = generation, .placement = *placement};',
     '    hold->fact = (VkNativeImageFact){.generation = generation, .placement = *placement};\n'
     '    hold->completed_output = (VkNativeOutputVersion){0};')
edit('vk_native_custody_memory.inc',
     '        rc_registry_position_compare(hold->fact.completed_output.position, version->position) < 0) {\n'
     '        hold->fact.completed_output = *version;\n        hold->fact.completed_output.target.hold = NULL;',
     '        rc_registry_position_compare(hold->completed_output.position, version->position) < 0) {\n'
     '        hold->completed_output = *version;\n        hold->completed_output.target.hold = NULL;')
edit('vk_native_output_texture.inc','    const unsigned state = phase[0] == \'i\' ? 0 : phase[1] == \'o\' ? 1 : 2;',
     '    const unsigned state = !strcmp(phase, "issued") ? 0 : !strcmp(phase, "completed") ? 1 : 2;')
