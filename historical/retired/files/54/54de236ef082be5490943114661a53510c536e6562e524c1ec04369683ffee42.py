from pathlib import Path
p=Path('build/private-pending-mirror/runtime/vk_memory.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('    uint64_t address, size, mirror_incarnation;','    uint64_t address, size, mirror_incarnation, pending_mirror_scene;')
marker='static int host_interval_vectors_match(const MemBackingCapture *source, const MemBackingCapture *provider,'
assert s.count(marker)==2
s=s.replace(marker,'static uint64_t mirror_pending_scene(const PoolRec *pool);\n'+marker,1)
one('''        if (capture->native_input && !capture->mirror_incarnation && vk_mirror_on &&
            window->mstate != MS_REFUSED) return 0;''',
    '''        if (capture->native_input && !capture->mirror_incarnation && vk_mirror_on) {
            if (capture->pending_mirror_scene) {
                if (mirror_pending_scene(window) != capture->pending_mirror_scene) return 0;
            } else if (window->mstate != MS_REFUSED) return 0;
        }''')
one('''    *result = RC_REGISTRY_STALE;
    if (native_input && window && window->kind == POOL_IMPORT && vk_mirror_on &&
        window->mstate != MS_ON && window->mstate != MS_REFUSED) {''',
    '''    *result = RC_REGISTRY_STALE;
    if (native_input && window && window->kind == POOL_IMPORT && vk_mirror_on)
        capture->pending_mirror_scene = mirror_pending_scene(window);
    if (native_input && window && window->kind == POOL_IMPORT && vk_mirror_on &&
        window->mstate != MS_ON && window->mstate != MS_REFUSED && !capture->pending_mirror_scene) {''')
one('''static void mem_use_locked(VkMemSpan *sp);
void vk_mem_use(VkMemSpan *sp) {''',
    '''// A failed optional mirror preparation chooses the import for this whole mirror scene.
static uint64_t mirror_pending_scene(const PoolRec *pool) {
    return pool->mstate == MS_PENDING && pool->mirror_checked_sub == msub ? (uint64_t)msub + 1 : 0;
}

static void mem_use_locked(VkMemSpan *sp);
void vk_mem_use(VkMemSpan *sp) {''')
one('''    int state = r->mstate;
    if (state == MS_REFUSED || (state == MS_PENDING && r->mirror_checked_sub == msub)) return;''',
    '''    if (r->mstate == MS_REFUSED || mirror_pending_scene(r)) return;''')
p.write_text(s)
