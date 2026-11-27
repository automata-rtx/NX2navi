#include "focused_compute_issue.h"

static VkImage focused_image;
static uint64_t focused_programs[3];
static FocusedComputeIssue focused_issues[8];
static unsigned focused_issue_count;

void focused_compute_issue_arm(VkImage image, uint64_t reader, uint64_t first, uint64_t following) {
    focused_image = image;
    focused_programs[0] = reader;
    focused_programs[1] = first;
    focused_programs[2] = following;
    focused_issue_count = 0;
}

const FocusedComputeIssue *focused_compute_issue_get(unsigned *count) {
    *count = focused_issue_count;
    return focused_issues;
}

// Read the descriptor packet used at the actual Vulkan issue. Only a view belonging to the held image can match.
// The fixture runs serial replay. Compute storage emit can already hold the texture lock.
static void focused_compute_issue_record(const VkExec *ex, const VkPipeInfo *info, unsigned opcode, int texture_locked) {
    if (!focused_image || !ex->prog) return;
    const uint64_t program = ex->prog->serial;
    const int reader = program == focused_programs[0];
    if (!reader && program != focused_programs[1] && program != focused_programs[2]) return;
    if (focused_issue_count == sizeof focused_issues / sizeof focused_issues[0])
        rt_fatal("held-rgba8 probe exhausted its recording receipts");
    FocusedComputeIssue *issue = &focused_issues[focused_issue_count++];
    *issue = (FocusedComputeIssue){.read = vk_exec_resource_position(), .program = program, .opcode = opcode};
    const unsigned binding = reader ? 1 : 3, slot = reader ? 5 : 1;
    unsigned descriptor = 0;
    for (uint32_t i = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *b = &info->bindings[i];
        const unsigned count = b->count ? b->count : 1;
        if (b->set == 0 && b->binding == binding && b->kind == (reader ? GFX_RES_TEX : GFX_RES_IMG) &&
            b->res && b->res->slot == slot && count == 1) {
            const VkDescriptorImageInfo d = ex->dc->bind_d[descriptor].image;
            issue->view = d.imageView;
            issue->layout = d.imageLayout;
            issue->binding = binding;
            issue->slot = slot;
            issue->handle = reader ? ex->tex[NVN_STAGE_CS][slot] : ex->img[NVN_STAGE_CS][slot];
            if (!texture_locked) vk_texture_lock();
            const ViewNode *view = nvn_hm_get(&views_by_image, &focused_image);
            for (; view; view = view->next) {
                if (view->view != d.imageView) continue;
                issue->image = focused_image;
                issue->format = view->k.format;
                issue->aspect = view->k.aspect;
                issue->level = view->k.level0;
                issue->levels = view->k.levels;
                issue->layer = view->k.layer0;
                issue->layers = view->k.layers;
                break;
            }
            if (!texture_locked) vk_texture_unlock();
            return;
        }
        descriptor += count;
    }
}
