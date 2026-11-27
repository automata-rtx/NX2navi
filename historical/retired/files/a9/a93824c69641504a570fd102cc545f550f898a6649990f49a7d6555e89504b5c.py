from pathlib import Path
from difflib import unified_diff
stage=Path('build/private-gpa-definite')
patch=[]
def edit(name, changes):
    source=Path(name).read_bytes()
    before=source.decode().replace('\r\n','\n')
    after=before
    for old,new in changes:
        assert after.count(old)==1,(name,old,after.count(old))
        after=after.replace(old,new,1)
    data=(after.replace('\n','\r\n') if b'\r\n' in source else after).encode()
    (stage/'edit'/name).write_bytes(data)
    patch.extend(unified_diff(source.decode().splitlines(True),data.decode().splitlines(True),'a/'+name,'b/'+name))

edit('runtime/vk.h',[
('''int vk_mem_span_buffer_location(const VkMemSpanCapture *, const VkMemSpan *, RcRegistryBufferLocation *);
''','''int vk_mem_span_buffer_location(const VkMemSpanCapture *, const VkMemSpan *, RcRegistryBufferLocation *);
// An installed and already synchronized mirror with its real imported twin. This never refreshes it.
int vk_mem_span_gpa_donor(const VkMemSpanCapture *, const VkMemSpan *, RcRegistryBufferLocation *, VkBuffer *twin);
'''),
])
edit('runtime/vk_memory.c',[
('''RcRegistryResult vk_mem_span_buffer_fragments(const VkMemSpanCapture *capture, const VkMemSpan *selected,''','''int vk_mem_span_gpa_donor(const VkMemSpanCapture *capture, const VkMemSpan *selected,
                          RcRegistryBufferLocation *location, VkBuffer *twin) {
    *location = (RcRegistryBufferLocation){0};
    *twin = VK_NULL_HANDLE;
    if (!capture || !selected || !capture->native_input || !capture->mirror_incarnation) return 0;
    plat_mutex_lock_shared(&pool_lock);
    const PoolRec *owner = capture->provider;
    int current = owner->kind == POOL_IMPORT && !owner->smap && owner->buf && owner->publication &&
        owner->acc_sub == msub && span_capture_match(capture, selected);
    if (current) {
        *location = (RcRegistryBufferLocation){owner->publication, capture->mirror_incarnation, selected->offset};
        *twin = owner->buf;
    }
    plat_mutex_unlock_shared(&pool_lock);
    return current;
}

RcRegistryResult vk_mem_span_buffer_fragments(const VkMemSpanCapture *capture, const VkMemSpan *selected,'''),
])
edit('runtime/vk_gpa.h',[
('''void vk_gpa_write_note_recorded(VkGpaWriteScope *, const VkGpaWriteOrigin *);''','''void vk_gpa_write_note_recorded(VkGpaWriteScope *, const VkGpaWriteOrigin *);
// Optional donor proof from an already recorded, fully matched native primary/twin store plan.
void vk_gpa_write_record_definite(VkGpaWriteScope *, const VkGpaEffectRange *, uint32_t count);'''),
])
edit('runtime/vk_gpa.c',[
('''static GpaSceneManifest *scene_manifests;
struct VkGpaWriteScope {''','''static GpaSceneManifest *scene_manifests;
// One single-invocation effect plan has at most 32 stores, or 16 primary/twin pairs.
enum { GPA_DEFINITE_RANGES = 16, GPA_DEFINITE_SPANS = 32 };
typedef struct {
    VkMemSpanCapture *holds[GPA_DEFINITE_RANGES];
    RcRegistryBufferSpan spans[GPA_DEFINITE_SPANS];
    uint32_t held, count;
    int invalid;
} GpaDefiniteWrite;

struct VkGpaWriteScope {'''),
('''    VkGpaWriteOrigin origin;
    int origin_recorded, settled;''','''    VkGpaWriteOrigin origin;
    GpaDefiniteWrite *definite;
    int origin_recorded, settled;'''),
('''static VkGpaWriteScope *write_scopes;
static struct''','''static VkGpaWriteScope *write_scopes;
static uint32_t definite_scopes;
static struct'''),
('''    if (coverage->unknown || rc_registry_write_complete_extents(registry, &completion, 1) != RC_REGISTRY_OK)
        rc_registry_write_guard_accumulate(registry, scope->guard);''','''    const GpaDefiniteWrite *definite = scope->definite;
    if (!coverage->unknown && definite && !definite->invalid &&
        rc_registry_write_complete_gpa_projection(registry, &completion, definite->spans, definite->count) == RC_REGISTRY_OK)
        return;
    if (coverage->unknown || rc_registry_write_complete_extents(registry, &completion, 1) != RC_REGISTRY_OK)
        rc_registry_write_guard_accumulate(registry, scope->guard);'''),
('''    finish_canonical_scope(scope, fence, abandoned_execution);
    coverage_free(&scope->canonical);''','''    finish_canonical_scope(scope, fence, abandoned_execution);
    if (scope->definite) --definite_scopes;
    coverage_free(&scope->canonical);'''),
('''static void write_scope_end(VkGpaWriteScope *scope,uint64_t fence,int abandoned_execution) {''','''static void definite_release(GpaDefiniteWrite *write) {
    if (!write) return;
    for (uint32_t i = 0; i < write->held; i++) vk_mem_span_capture_release(&write->holds[i]);
    free(write);
}

static void write_scope_end(VkGpaWriteScope *scope,uint64_t fence,int abandoned_execution) {'''),
('''    if (!scope->settled) write_scope_settle_locked(scope, fence, abandoned_execution);
    plat_mutex_unlock(&gpa_lock);
    free(scope);''','''    if (!scope->settled) write_scope_settle_locked(scope, fence, abandoned_execution);
    plat_mutex_unlock(&gpa_lock);
    definite_release(scope->definite);
    free(scope);'''),
('''// Capture only virtual pages currently projected by this block. Older scopes already hold their prior coverage.''','''// Exact selected host mapping and actual primary/twin addresses for every page the emitted store can touch.
static int definite_mapping_current(RcInterval span, uint64_t primary_delta, uint64_t twin_delta) {
    const uint64_t end = span.address + span.range.size;
    for (uint64_t at = span.address; at < end;) {
        const uint64_t page_end = ((at >> PAGE_SHIFT) + 1) << PAGE_SHIFT;
        uint64_t until = page_end < end ? page_end : end;
        uint32_t word = page_word(at >> PAGE_SHIFT, 0);
        uint32_t r = word ? G.storage.cpu[word] : 0;
        if (!r || !G.authority[r].cpu_visible || G.aliases[r].alias ||
            G.authority[r].lo > at || G.authority[r].hi < until) return 0;
        const uint32_t *record = &G.storage.cpu[REC_WORD + r * REC_WORDS];
        uint64_t primary = ((uint64_t)record[1] << 32) | record[0];
        uint64_t twin = ((uint64_t)record[3] << 32) | record[2];
        if (primary != primary_delta || twin != twin_delta || twin == primary) return 0;
        const RcInterval *host = G.authority[r].host;
        for (uint32_t i = 0; i < G.authority[r].host_count && at < until; i++) {
            const RcInterval map = host[i];
            const uint64_t map_end = map.address + map.range.size;
            if (map_end <= at) continue;
            if (map.address > at || map.mapping != span.mapping || map.range.backing != span.range.backing ||
                map.range.offset + (at - map.address) != span.range.offset + (at - span.address)) return 0;
            at = map_end < until ? map_end : until;
        }
        if (at != until) return 0;
    }
    return 1;
}

void vk_gpa_write_record_definite(VkGpaWriteScope *scope, const VkGpaEffectRange *ranges, uint32_t count) {
    if (!scope || !ranges || !count || count > GPA_DEFINITE_RANGES || scope->whole_domain || !scope->guard.id)
        return;
    GpaDefiniteWrite *write = calloc(1, sizeof *write);
    if (!write) return;
    uint64_t primary[GPA_DEFINITE_SPANS], twin[GPA_DEFINITE_SPANS];
    uint64_t remaining = GPA_DEFINITE_RANGES * sizeof(uint32_t);
    for (uint32_t i = 0; i < count; i++) {
        const VkGpaEffectRange range = ranges[i];
        if (!range.size || range.size > remaining || ((range.addr | range.size) & 3) ||
            i >= scope->count || range.addr != scope->ranges[i].lo ||
            range.size != scope->ranges[i].hi - scope->ranges[i].lo) goto refuse;
        remaining -= range.size;
        VkMemSpan span;
        VkMemSpanCapture **hold = &write->holds[write->held];
        if (vk_mem_span_native_input(range.addr, range.size, 0, &span, hold) != RC_REGISTRY_OK) goto refuse;
        write->held++;
        RcRegistryBufferLocation location;
        VkBuffer twin_buffer;
        if (!vk_mem_span_gpa_donor(*hold, &span, &location, &twin_buffer)) goto refuse;
        uint64_t primary_address = vk_gpa_device_address(span.buffer), twin_address = vk_gpa_device_address(twin_buffer);
        if (!primary_address || !twin_address || primary_address == twin_address ||
            span.offset > UINT64_MAX - primary_address || span.offset > UINT64_MAX - twin_address)
            goto refuse;
        RcInterval *mapped = NULL;
        uint32_t mapped_count = vk_mem_span_input_intervals(*hold, range.addr, range.size, &mapped);
        uint64_t at = range.addr, end = range.addr + range.size;
        for (uint32_t j = 0; j < mapped_count && write->count < GPA_DEFINITE_SPANS; j++) {
            RcInterval part = mapped[j];
            if (!part.mapping || !rc_range_valid(part.range) || part.address != at || part.range.size > end - at)
                break;
            uint32_t k = write->count++;
            write->spans[k] = (RcRegistryBufferSpan){part, {location.allocation, location.incarnation,
                                                          location.offset + (at - range.addr)}};
            primary[k] = primary_address + span.offset - range.addr;
            twin[k] = twin_address + span.offset - range.addr;
            at += part.range.size;
        }
        free(mapped);
        if (at != end) goto refuse;
    }
    plat_mutex_lock(&gpa_lock);
    int current = G.ready && scope->count == count && !scope->definite;
    for (uint32_t i = 0; i < write->count && current; i++)
        current = definite_mapping_current(write->spans[i].interval, primary[i], twin[i]);
    if (current) {
        scope->definite = write;
        definite_scopes++;
    }
    plat_mutex_unlock(&gpa_lock);
    if (current) return;
refuse:
    definite_release(write);
}

// Capture only virtual pages currently projected by this block. Older scopes already hold their prior coverage.'''),
('''    if (old == r) return;
    put(w, r);
    if (!old && r)''','''    if (old == r) return;
    if (definite_scopes) {
        uint64_t page = (uint64_t)G.blk_l1[blk] * L2_N + (w - L2_WORD) % L2_N;
        for (VkGpaWriteScope *scope = write_scopes; scope; scope = scope->next) {
            GpaDefiniteWrite *write = scope->definite;
            for (uint32_t i = 0; write && !write->invalid && i < write->count; i++) {
                RcInterval span = write->spans[i].interval;
                if ((span.address >> PAGE_SHIFT) <= page && page <= ((span.address + span.range.size - 1) >> PAGE_SHIFT))
                    write->invalid = 1;
            }
        }
    }
    put(w, r);
    if (!old && r)'''),
])
(stage/'gpa-native-provider.patch').write_bytes(''.join(patch).encode())
