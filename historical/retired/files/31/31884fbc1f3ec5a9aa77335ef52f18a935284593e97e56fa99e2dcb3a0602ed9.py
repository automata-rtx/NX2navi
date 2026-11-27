from pathlib import Path
p=Path('build/private-bindless-bootstrap/stage.py')
s=p.read_text()
old="""            if (result != VK_ERROR_DEVICE_LOST) result = pool_create_layout(c, marks, &layout);
        }
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet sets[POOL_SETS] = {0};
        if (layout) result = pool_alloc_sets(c, layout, n, marks, &pool, sets);
"""
new="""            if (result != VK_ERROR_DEVICE_LOST) {
                VkDescriptorSetLayout created = VK_NULL_HANDLE;
                result = pool_create_layout(c, marks, &created);
                if (result == VK_SUCCESS) layout = created;
            }
        } else {
            result = VK_SUCCESS;
        }
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet sets[POOL_SETS] = {0};
        if (result == VK_SUCCESS) result = pool_alloc_sets(c, layout, n, marks, &pool, sets);
"""
assert s.count(old)==1
p.write_text(s.replace(old,new))
