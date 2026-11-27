    if (!rt_knob("NATIVE_TRANSFER_TRACE", "0") || frame_step_world_us() < 0) return;
    static unsigned reports;
    if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) >= 8) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    rt_log("resource-core transfer-plane qualification copy=t2t result=%s scene=%llu ordinal=%llu "
           "src=%p dst=%p format=%u aspect=%u width=%u height=%u",
           reason, (unsigned long long)at.scene, (unsigned long long)at.ordinal,
           (void *)s->img->image, (void *)d->img->image, (unsigned)s->img->format, (unsigned)s->aspect,
           copy->extent.width, copy->extent.height);
    const Sub *sides[] = {s, d};
    const tex_t *textures[] = {p->src, p->dst};
    const view_t *views[] = {&p->sv, &p->dv};
    const unsigned has[] = {p->has_sv, p->has_dv};
    const VkImageSubresourceLayers layers[] = {copy->srcSubresource, copy->dstSubresource};
    const VkOffset3D origin[] = {copy->srcOffset, copy->dstOffset};
    for (unsigned side = 0; side < 2; ++side) {
        const VkTexImage *img = sides[side]->img;
        const tex_t *t = textures[side];
        const view_t *v = views[side];
        const VkImageSubresourceLayers sub = layers[side];
        VkNativeMapping map;
        VkNativeMappingResult topology = vk_native_mapping_probe(t, &map);
        VkTransferPlaneFact fact = {0};
        vk_texture_transfer_fact(img->image, at, vk_exec_recording_fence(), &fact);
        static const char *const fates[] = {"unknown", "active", "sealed", "handed", "completed", "canceled"};
        const char *fate = fact.fate < sizeof fates / sizeof fates[0] ? fates[fact.fate] : fates[0];
        rt_log("resource-core transfer-plane operand scene=%llu ordinal=%llu side=%s image=%p "
               "native_format=%u native_shape=%u,%u,%u,%u,%u,%u usage=%#x bound=%u mirrored=%u scale=%u "
               "native_rect=%d,%d,%d,%u,%u,%u native_subresource=%u,%u,%u,%u "
               "guest_serial=%llu guest_target=%d guest_format=%d guest_levels=%d "
               "view=%u view_target=%u,%d view_format=%u,%d view_levels=%u,%u,%u view_layers=%u,%u,%u "
               "map_result=%u mapping=%llu backing=%llu offset=%llu size=%llu native_memory=%p "
               "native_allocation_offset=%llu native_allocation_size=%llu birth=%llu owner=%llu "
               "initialization=%u,%llu,%llu plane_prior=%llu,%llu,%llu,%d "
               "physical_seed=%llu,%llu physical_prior=%llu,%llu,%llu,%llu,%d fate=%s last_observed_write=%llu,%llu",
               (unsigned long long)at.scene, (unsigned long long)at.ordinal, side ? "destination" : "source",
               (void *)img->image, (unsigned)img->format, img->width, img->height, img->depth,
               (unsigned)img->levels, (unsigned)img->layers, (unsigned)img->samples, (unsigned)img->usage,
               (unsigned)img->bound, (unsigned)img->mirrored, (unsigned)img->scale, origin[side].x, origin[side].y,
               origin[side].z, copy->extent.width, copy->extent.height, copy->extent.depth,
               (unsigned)sub.aspectMask, sub.mipLevel, sub.baseArrayLayer, sub.layerCount,
               (unsigned long long)t->serial, t->d.target, t->d.format, t->d.levels, has[side],
               (unsigned)v->set_target, v->target, (unsigned)v->set_format, v->format,
               (unsigned)v->set_levels, (unsigned)v->base_level, (unsigned)v->nlevels,
               (unsigned)v->set_layers, (unsigned)v->min_layer, (unsigned)v->nlayers,
               (unsigned)topology, (unsigned long long)(topology == VK_NATIVE_MAP_OK ? map.interval.mapping : 0),
               (unsigned long long)(topology == VK_NATIVE_MAP_OK ? map.interval.range.backing : 0),
               (unsigned long long)(topology == VK_NATIVE_MAP_OK ? map.interval.range.offset : 0),
               (unsigned long long)(topology == VK_NATIVE_MAP_OK ? map.interval.range.size : 0),
               (void *)fact.memory, (unsigned long long)fact.offset, (unsigned long long)fact.size,
               (unsigned long long)fact.birth, (unsigned long long)fact.owner, (unsigned)fact.initialization,
               (unsigned long long)fact.initial_position.scene, (unsigned long long)fact.initial_position.ordinal,
               (unsigned long long)fact.plane_output.scene, (unsigned long long)fact.plane_output.ordinal,
               (unsigned long long)fact.plane_part, fact.plane_completed,
               (unsigned long long)fact.physical_seed.scene, (unsigned long long)fact.physical_seed.ordinal,
               (unsigned long long)fact.physical_output.scene, (unsigned long long)fact.physical_output.ordinal,
               (unsigned long long)fact.physical_part, (unsigned long long)fact.physical_version, fact.physical_completed, fate,
               (unsigned long long)fact.last_effect.scene, (unsigned long long)fact.last_effect.ordinal);
    }
