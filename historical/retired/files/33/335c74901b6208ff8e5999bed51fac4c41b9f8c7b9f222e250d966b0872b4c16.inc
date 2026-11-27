typedef struct {
    VkImage image;
    VkDescriptorImageInfo desc;
    unsigned set;
    RcRegistryPosition position;
} FocusedC0Read;
static _Thread_local FocusedC0Read focused_c0_read;

static void focused_c0_reader_pack(VkExec *ex, const VkPipeInfo *info, const VkDescSlot *slots) {
    if (info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return;
    focused_c0_read = (FocusedC0Read){0};
    for (unsigned i = 0, j = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        if (b->stage == GFX_STAGE_FS && b->binding == 5 && b->kind == GFX_RES_TEX &&
            b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->count <= 1) {
            focused_c0_read = (FocusedC0Read){ex->dc->bind_images[j], slots[j].image, b->set, vk_exec_resource_position()};
            return;
        }
        j += b->count ? b->count : 1;
    }
}

static void focused_c0_reader_consume(VkExec *ex) {
    const FocusedC0Read r = focused_c0_read;
    focused_c0_read = (FocusedC0Read){0};
    if (!r.image || rc_registry_position_compare(r.position, vk_exec_resource_position()) || r.position.scene != ex->fence)
        return;
    extern void focused_c0_read_issued(VkImage, VkImageView, VkImageLayout, unsigned, uint64_t);
    focused_c0_read_issued(r.image, r.desc.imageView, r.desc.imageLayout, r.set, r.position.scene);
}
