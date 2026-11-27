
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define VK_POOL_TEX 32768
#define VK_POOL_KINDS 3
#define VK_NULL_HANDLE 0
#define RT_TRACE_PERF 1
typedef uintptr_t VkImage;
typedef uintptr_t VkImageView;
typedef struct { unsigned publication_refs; } Material;
typedef struct {
    unsigned key[3];
    void *native;
    Material *material;
    unsigned refs;
} VkTextureTableViewHold;
typedef struct {
    VkImage image;
    VkImageView view;
    VkTextureTableViewHold *hold;
} TextureTableView;
typedef struct {
    uint32_t id;
    TextureTableView views[VK_POOL_KINDS];
} TextureTableCell;
typedef struct { uint32_t kinds; int full; } Refresh;
enum { N = VK_POOL_TEX * VK_POOL_KINDS };

static uint32_t lock_owner, lock_depth;
static unsigned writes, finalized, rt_trace, pool_diag_image_changes[VK_POOL_TEX];
static int texture_table_view_holds, texture_table_view_materials;
static struct { VkImage image[N]; VkImageView view[N]; } PL;
static struct { VkTextureTableViewHold *holds[N]; unsigned native_by_kind[VK_POOL_KINDS]; } named_table;
static TextureTableCell plans[VK_POOL_TEX];
static VkTextureTableViewHold stable[N];

__attribute__((noinline)) static void lock(void) {
    uint32_t me = GetCurrentThreadId();
    if (__atomic_load_n(&lock_owner, __ATOMIC_RELAXED) == me) {
        lock_depth++;
        return;
    }
    __atomic_store_n(&lock_owner, me, __ATOMIC_RELAXED);
    lock_depth = 1;
}

__attribute__((noinline)) static void unlock(void) {
    if (--lock_depth) return;
    __atomic_store_n(&lock_owner, 0, __ATOMIC_RELAXED);
}

static void nvn_hm_del(int *map, const unsigned *key) { (void)map; (void)key; ++finalized; }
static void texture_publication_use_remove(int *map, Material *use) { (void)map; (void)use; }
static void vk_native_image_release(void *native) { (void)native; }
static void pool_write(uint32_t k, uint32_t id, VkImageView view, uintptr_t sampler) {
    (void)k; (void)id; (void)view; (void)sampler;
    writes++;
}

static void pool_set_image(uint32_t kind, uint32_t id, VkImage image, VkImageView view) {
    size_t entry = (size_t)kind * VK_POOL_TEX + id;
    int changed = PL.image[entry] != image || PL.view[entry] != view;
    PL.image[entry] = image;
    PL.view[entry] = view;
    if (changed) {
        if(rt_trace&RT_TRACE_PERF)pool_diag_image_changes[id]++;
        pool_write(kind, id, view, VK_NULL_HANDLE);
    }
}
void old_release(VkTextureTableViewHold *held) {
    if (!held) return;
    lock();
    if (!__atomic_sub_fetch(&held->refs, 1, __ATOMIC_ACQ_REL)) {
        nvn_hm_del(&texture_table_view_holds, held->key);
        if (held->material && !--held->material->publication_refs)
            texture_publication_use_remove(&texture_table_view_materials, held->material);
        vk_native_image_release(held->native);
        free(held);
    }
    unlock();
}
void new_release_locked(VkTextureTableViewHold *held) {
    if (!held) return;
    if (!__atomic_sub_fetch(&held->refs, 1, __ATOMIC_ACQ_REL)) {
        nvn_hm_del(&texture_table_view_holds, held->key);
        if (held->material && !--held->material->publication_refs)
            texture_publication_use_remove(&texture_table_view_materials, held->material);
        vk_native_image_release(held->native);
        free(held);
    }
}
static void old_install(Refresh *r, TextureTableCell *cell) {
        for (uint32_t pending = r->kinds; pending; pending &= pending - 1) {
            uint32_t k = (uint32_t)__builtin_ctz(pending);
            uint32_t entry = k * VK_POOL_TEX + cell->id;
            TextureTableView *view = &cell->views[k];
            VkTextureTableViewHold *old = named_table.holds[entry];
            named_table.holds[entry] = view->hold;
            view->hold = NULL;
            if (!r->full) named_table.native_by_kind[k] -= PL.image[entry] != VK_NULL_HANDLE;
            named_table.native_by_kind[k] += view->image != VK_NULL_HANDLE;
            // The selected source can change custody while the Vulkan image and view stay equal.
            // Send that new use through the same descriptor history as a changed Vulkan view.
            if (old != named_table.holds[entry] && PL.image[entry] == view->image && PL.view[entry] == view->view)
                pool_write(k, cell->id, view->view, VK_NULL_HANDLE);
            else pool_set_image(k, cell->id, view->image, view->view);
            if (old) old_release(old);
        }
}
static void new_install(Refresh *r, TextureTableCell *cell) {
        for (uint32_t pending = r->kinds; pending; pending &= pending - 1) {
            uint32_t k = (uint32_t)__builtin_ctz(pending);
            uint32_t entry = k * VK_POOL_TEX + cell->id;
            TextureTableView *view = &cell->views[k];
            VkTextureTableViewHold *old = named_table.holds[entry];
            const int same_binding = PL.image[entry] == view->image && PL.view[entry] == view->view;
            if (same_binding && old == view->hold) {
                // Preserve the installed reference and drop the plan's duplicate under the lock above.
                if (r->full) named_table.native_by_kind[k] += view->image != VK_NULL_HANDLE;
                if (old) new_release_locked(old);
                view->hold = NULL;
                continue;
            }
            named_table.holds[entry] = view->hold;
            view->hold = NULL;
            if (!r->full) named_table.native_by_kind[k] -= PL.image[entry] != VK_NULL_HANDLE;
            named_table.native_by_kind[k] += view->image != VK_NULL_HANDLE;
            // The selected source can change custody while the Vulkan image and view stay equal.
            // Send that new use through the same descriptor history as a changed Vulkan view.
            if (same_binding) pool_write(k, cell->id, view->view, VK_NULL_HANDLE);
            else pool_set_image(k, cell->id, view->image, view->view);
            if (old) new_release_locked(old);
        }
}

typedef void (*Install)(Refresh *, TextureTableCell *);

static void correctness(Install install) {
    Refresh refresh = {.kinds=7};
    TextureTableCell cell = {0};
    VkTextureTableViewHold *added = calloc(1, sizeof *added);
    VkTextureTableViewHold *removed = calloc(1, sizeof *removed);
    VkTextureTableViewHold **keep = named_table.holds;
    assert(added && removed);
    stable[0].refs=2;
    added->refs=1;
    removed->refs=1;
    keep[0]=&stable[0];
    keep[VK_POOL_TEX]=removed;
    PL.image[0]=11;
    PL.view[0]=21;
    PL.image[VK_POOL_TEX]=12;
    PL.view[VK_POOL_TEX]=22;
    PL.image[2*VK_POOL_TEX]=0;
    PL.view[2*VK_POOL_TEX]=99;
    cell.views[0]=(TextureTableView){11,21,&stable[0]};
    cell.views[1]=(TextureTableView){12,22,added};
    cell.views[2]=(TextureTableView){0,92,NULL};
    named_table.native_by_kind[0]=named_table.native_by_kind[1]=1;
    named_table.native_by_kind[2]=0;
    writes=finalized=0;
    lock();
    install(&refresh,&cell);
    assert(lock_depth==1);
    unlock();
    assert(writes==2 && finalized==1);
    assert(stable[0].refs==1 && keep[0]==&stable[0]);
    assert(keep[VK_POOL_TEX]==added && added->refs==1);
    assert(!keep[2*VK_POOL_TEX] && PL.view[2*VK_POOL_TEX]==92);
    assert(named_table.native_by_kind[0]==1 && named_table.native_by_kind[1]==1 &&
           !named_table.native_by_kind[2]);
    for (unsigned k=0;k<VK_POOL_KINDS;k++) assert(!cell.views[k].hold);
    keep[VK_POOL_TEX]=NULL;
    free(added);
}

static double elapsed(Install install) {
    LARGE_INTEGER frequency, begin, end;
    QueryPerformanceFrequency(&frequency);
    Refresh refresh={.kinds=7,.full=1};
    double nanoseconds=0;
    for (unsigned rep=0;rep<12;rep++) {
        memset(named_table.native_by_kind,0,sizeof named_table.native_by_kind);
        for (unsigned id=0;id<VK_POOL_TEX;id++) {
            plans[id].id=id;
            for (unsigned k=0;k<VK_POOL_KINDS;k++) {
                size_t index=k*VK_POOL_TEX+id;
                VkImage image=(id%8)==0 ? 0 : index+1;
                VkImageView view=index+1;
                VkTextureTableViewHold *owner=image ? &stable[index] : NULL;
                stable[index].refs=owner?2:0;
                named_table.holds[index]=owner;
                PL.image[index]=image;
                PL.view[index]=view;
                plans[id].views[k]=(TextureTableView){image,view,owner};
            }
        }
        writes=finalized=0;
        lock();
        QueryPerformanceCounter(&begin);
        for (unsigned id=0;id<VK_POOL_TEX;id++) install(&refresh,&plans[id]);
        QueryPerformanceCounter(&end);
        assert(lock_depth==1);
        unlock();
        nanoseconds+=(double)(end.QuadPart-begin.QuadPart)*1e9/frequency.QuadPart;
        assert(!writes && !finalized);
        for (unsigned k=0;k<VK_POOL_KINDS;k++) assert(named_table.native_by_kind[k]==VK_POOL_TEX*7/8);
        for (unsigned i=0;i<N;i++) assert(stable[i].refs==(i%8?1:0));
    }
    return nanoseconds/(12*N);
}

int main(void) {
    correctness(old_install);
    correctness(new_install);
    puts("Ownership, no-op descriptor writes, changed-owner descriptor writes, default-view changes and full-install native counts passed.");
    for (unsigned trial=0;trial<7;trial++) {
        double before, after;
        if (trial%2) { after=elapsed(new_install); before=elapsed(old_install); }
        else { before=elapsed(old_install); after=elapsed(new_install); }
        printf("trial %u old %.3f ns/entry new %.3f ns/entry\n",trial+1,before,after);
    }
}
