static void resource_seal(VkExec *ex) {
    if (rc_registry_declare_through(rc_registry_runtime(),
        (RcRegistryPosition){ex->fence, ex->resource_next * 2 + 1}) != RC_REGISTRY_OK)
        rt_fatal("vk: resource declaration prefix could not be sealed");
}
static void resource_assign(VkExec *ex, uint32_t count) {
    if (!count || ex->resource_next > (UINT64_MAX - 1) / 2 - count)
        rt_fatal("vk: resource operation identity exhausted");
    ex->resource_op = ex->resource_next + 1;
    ex->resource_next += count;
}
static void *resource_declare(VkExec *ex, const op_hdr *op, uint32_t count, int state_only) {
    CADENCE_SCOPE(cadence_declare, CAD_DECLARE_NS);
    if (!ex->resource_next) vk_native_effect_begin(ex->fence);
    resource_assign(ex, count);
    RcRegistryPosition output = {ex->fence, ex->resource_op * 2 + 1};
    if (state_only && count > 1) {
        // A compiled state block records no resource inputs. Record all of its empty outputs before
        // opening the span to readers, while every earlier writer keeps its existing declaration cut.
        vk_native_effect_publish_state(output, count);
        resource_seal(ex);
        return NULL;
    }
    // Effect inputs belong before this operation's outputs. Prior operations are already completely declared.
    if (rc_registry_declare_through(rc_registry_runtime(),
        (RcRegistryPosition){ex->fence, ex->resource_op * 2}) != RC_REGISTRY_OK)
        rt_fatal("vk: resource input prefix could not be sealed");
    void *effect = state_only ? NULL : vk_exec_effects_declare(ex, op->op, nvn_op_payload(op), output);
    if (!effect || count != 1) {
        VkNativeEffectSet effects = {.topology = vk_native_effect_topology(), .unknown = !state_only && count != 1,
                                     .observed_opcode = count == 1 ? op->op : UINT32_MAX};
        for (uint32_t i = 0; i < count; ++i) {
            vk_native_effect_publish(output, &effects);
            output.ordinal += 2;
        }
    }
    resource_seal(ex);
    return effect;
}

