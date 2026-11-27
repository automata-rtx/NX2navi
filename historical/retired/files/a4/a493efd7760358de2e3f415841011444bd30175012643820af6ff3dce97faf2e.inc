static int xi_final_cut_armed;
static uint64_t xi_final_cut_version;
static VkImage xi_final_cut_image;
static VkImageView xi_final_cut_view;

void focused_native_attachment_intervening(VkExec *ex, uint64_t selected) {
    if (!xi_final_cut_armed || !selected) return;
    xi_final_cut_armed = 0;
    const VkExecTarget *target = &ex->color[0];
    xi_final_cut_image = target->image;
    xi_final_cut_view = vk_exec_target_view(target->img, target->format, target->view_type,
        target->aspect, target->level, target->base_layer, target->layers, target->blocks);
    xi_final_cut_version = selected;
    const VkClearColorValue yellow = {.float32 = {1, 1, 0, 1}};
    const VkImageSubresourceRange subresource = {target->aspect, target->level, 1, target->base_layer, target->layers};
    vk_exec_barrier(ex);
    vkCmdClearColorImage(ex->cb, target->image, VK_IMAGE_LAYOUT_GENERAL, &yellow, 1, &subresource);
    vk_native_plane_attachment_discard(target->image);
    vk_exec_barrier(ex);
}

void focused_native_attachment_observed(VkExec *ex, VkImageView actual, uint64_t selected) {
    if (!xi_final_cut_version) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    printf("focused-native-attachment-final-cut: scene=%llu ordinal=%llu old_version=%llu current_version=%llu image_same=%d view_same=%d\n",
           (unsigned long long)at.scene, (unsigned long long)at.ordinal, (unsigned long long)xi_final_cut_version,
           (unsigned long long)selected, ex->color[0].image == xi_final_cut_image, actual && actual == xi_final_cut_view);
    xi_final_cut_version = 0;
}
