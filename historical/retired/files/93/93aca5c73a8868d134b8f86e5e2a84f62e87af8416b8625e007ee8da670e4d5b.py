from pathlib import Path
p=Path('build/private-bindless-bootstrap/stage.py')
s=p.read_text()
s=s.replace("""    int marks = vk_pool_marks_enabled();
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    VkResult result = VK_NOT_READY;""","""    int marks = vk_pool_marks_enabled(), marks_selected = !marks;
    VkResult result = VK_NOT_READY;""")
a=s.index("""        if (!layout) {
            if (marks) {""")
b=s.index("""        PoolTables *tables = calloc""",a)
s=s[:a]+"""        if (!marks_selected) {
            VkResult marked = pool_marks_allocate(c);
            if (marked != VK_SUCCESS && marked != VK_ERROR_DEVICE_LOST) {
                marks = 0;
                vk_pool_marks_decline();
                rt_log("vk: bindless marks unavailable (%d), retain all reachable publications", (int)marked);
            } else if (marked == VK_ERROR_DEVICE_LOST) {
                if (resource_core_budget_cancel(&ticket) != RC_ADMISSION_OK)
                    rt_fatal("vk: bindless descriptor reservation lost on device loss");
                result = marked;
                break;
            }
            marks_selected = 1;
        }
        VkDescriptorSetLayout layout = VK_NULL_HANDLE;
        result = pool_create_layout(c, marks, &layout);
        if (result != VK_SUCCESS) {
            if (resource_core_budget_cancel(&ticket) != RC_ADMISSION_OK)
                rt_fatal("vk: bindless descriptor layout reservation lost on rollback");
            break;
        }
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet sets[POOL_SETS] = {0};
        result = pool_alloc_sets(c, layout, n, marks, &pool, sets);
        if (result != VK_SUCCESS) {
            vkDestroyDescriptorSetLayout(c->device, layout, NULL);
            if (resource_core_budget_cancel(&ticket) != RC_ADMISSION_OK)
                rt_fatal("vk: bindless descriptor reservation lost on rollback");
            if (result == VK_ERROR_DEVICE_LOST) break;
            continue;
        }
"""+s[b:]
s=s.replace("""            vkDestroyDescriptorPool(c->device, pool, NULL);
            if (resource_core_budget_cancel(&ticket)""","""            vkDestroyDescriptorPool(c->device, pool, NULL);
            vkDestroyDescriptorSetLayout(c->device, layout, NULL);
            if (resource_core_budget_cancel(&ticket)""")
s=s.replace("""    if (layout) vkDestroyDescriptorSetLayout(c->device, layout, NULL);
    pool_marks_release(c);""","""    pool_marks_release(c);""")
p.write_text(s)
