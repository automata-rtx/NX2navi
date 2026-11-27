#include <assert.h>

static int c0_on(void);
static int td_mode(void);
static int slot_still(uint32_t *, uint64_t, uint64_t, uint32_t);
static void count_use(DrawCtx *, int, int, uint64_t);
static void prepared_support(VkExec *, const VkBindRecipeOp *, PreparedBindings *, int);
static void prepared_uniforms(VkExec *, const VkBindRecipeOp *, PreparedBindings *, int);
static void prepared_storage(VkExec *, const VkBindRecipeOp *, PreparedBindings *, int);
static void prepared_images(VkExec *, const VkBindRecipeOp *, PreparedBindings *, int);
static void prepared_texels(VkExec *, const VkBindRecipeOp *, PreparedBindings *, int);
static _Thread_local int twin_dispatch;
