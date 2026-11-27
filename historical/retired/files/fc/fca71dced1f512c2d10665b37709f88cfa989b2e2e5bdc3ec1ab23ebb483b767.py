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

edit('tests/gpa_check.c',[
('''static int out_of_blocks_lines;''','''// Test the real table owner. These adapters stand in only for the selected pool span pin.
struct VkMemSpanCapture { uint64_t address, size; };
static RcInterval donor_mapping;
static VkBuffer donor_mirror, donor_import;
static unsigned donor_refs;
RcRegistryResult vk_mem_span_native_input(uint64_t address, uint64_t size, int clamp, VkMemSpan *span,
                                          VkMemSpanCapture **hold) {
    *hold = NULL;
    uint64_t start = donor_mapping.address;
    if (clamp || !donor_mirror || address < start || address - start > donor_mapping.range.size ||
        size > donor_mapping.range.size - (address - start)) return RC_REGISTRY_UNSUPPORTED;
    VkMemSpanCapture *capture = malloc(sizeof *capture);
    if (!capture) return RC_REGISTRY_CAPACITY;
    *capture = (VkMemSpanCapture){address, size};
    *span = (VkMemSpan){.buffer = donor_mirror, .offset = address - start, .avail = size};
    *hold = capture;
    donor_refs++;
    return RC_REGISTRY_OK;
}
void vk_mem_span_capture_release(VkMemSpanCapture **hold) {
    if (!*hold) return;
    free(*hold);
    *hold = NULL;
    donor_refs--;
}
uint32_t vk_mem_span_input_intervals(const VkMemSpanCapture *hold, uint64_t address, uint64_t size, RcInterval **out) {
    if (!hold || address != hold->address || size != hold->size) { *out = NULL; return 0; }
    return resource_host_interval_slice(&donor_mapping, 1, address, size, out);
}
int vk_mem_span_gpa_donor(const VkMemSpanCapture *hold, const VkMemSpan *span,
                          RcRegistryBufferLocation *location, VkBuffer *twin) {
    CHECK(hold && span->buffer == donor_mirror, "same selected native mirror");
    *location = (RcRegistryBufferLocation){31, 3, span->offset};
    *twin = donor_import;
    return 1;
}

static int out_of_blocks_lines;'''),
('''static void partial_remap_refuses(void) {''','''static void definite_mirror_stores(void) {
    RcRegistry *registry = rc_registry_runtime();
    const uint64_t page = 4096;
    for (unsigned mode = 0; mode < 4; mode++) {
        const uint64_t base = UINT64_C(0x420000000) + mode * (page * 4), scene = 500 + mode;
        const RcInterval mapping = {base, 120 + mode, {90100 + mode, 0, page}};
        donor_mapping = mapping;
        donor_import = new_buf();
        donor_mirror = new_buf();
        uint32_t imported = vk_gpa_map(base, base + page, donor_import, base, 1, &mapping, 1);
        int twin;
        uint32_t live = vk_gpa_remap_exact(base, base + page, imported, donor_mirror, base, 1, 1, &twin);
        CHECK(live && twin, "actual table has both routes");
        const VkGpaEffectRange ranges[] = {{base + 36, 4}, {base + 68, 4}};
        const RcRegistryPosition producer = {scene, 3}, read = {scene, 8};
        RcRegistryGpuCapture capture = {0};
        CHECK(rc_registry_gpu_capture_begin(registry, &mapping.range, 1, &capture) == RC_REGISTRY_OK,
              "immutable base precedes the actual writer");
        VkGpaWriteScope *scope = vk_gpa_write_begin_at(ranges, 2, 1, producer);
        const VkBuffer saved = donor_import;
        if (mode == 3) donor_import = new_buf();
        vk_gpa_write_record_definite(scope, ranges, 2);
        donor_import = saved;
        CHECK(donor_refs == (mode == 3 ? 0u : 2u), "retain both exact affected native spans, wrong twin refuses");
        const RcInterval extra = {base + page, 130 + mode, {90200 + mode, 0, page}};
        uint32_t disjoint = vk_gpa_map(base + page, base + 2 * page, new_buf(), base + page, 1, &extra, 1);
        CHECK(disjoint, "unrelated page edit while the writer still has live mappings");
        uint32_t replacement = 0;
        if (mode == 1) {
            replacement = vk_gpa_map(base, base + page, new_buf(), base, 1, &mapping, 1);
            CHECK(replacement && record_of(base) == replacement, "a relevant projection now has a different primary");
        }
        CHECK(rc_registry_declare_through(registry, read) == RC_REGISTRY_OK, "declare future original read");
        if (mode == 2) {
            vk_gpa_write_cancel(scope);
            CHECK(!donor_refs, "an unsubmitted recorded claim releases both provider captures");
        } else {
            RcRegistryReadBlocker blocker;
            CHECK(rc_registry_diagnose_read_blocker(registry, mapping.range, read, &blocker), "prior GPA guard still active");
            const VkGpaPrefixRequest request = {blocker.sample.writer, producer, read, mapping};
            vk_gpa_write_note_recorded(scope, &(VkGpaWriteOrigin){.program = 1});
            CHECK(rc_registry_handoff_through(registry, (RcRegistryPosition){scene, 7}) == RC_REGISTRY_OK &&
                  vk_gpa_write_prefix_complete(&request), "only real earlier prefix settles the projection");
            if (mode == 0) CHECK(donor_refs == 2, "completion callback still owns the recorded provider");
        }
        const RcRegistryBufferSpan demand = {mapping, {31, 3, 0}};
        RcRegistryBufferFragment fragments[2];
        uint32_t count = 31;
        const RcRegistryResult result = rc_registry_gpu_capture_buffer_fragments(registry, capture, &demand, 1, read,
                                                                                   fragments, 2, &count);
        if (mode == 0) {
            CHECK(result == RC_REGISTRY_OK && count == 2 && fragments[0].interval.range.offset == 36 &&
                  fragments[1].interval.range.offset == 68 && fragments[0].interval.range.size == 4 &&
                  fragments[1].interval.range.size == 4 &&
                  rc_registry_position_compare(fragments[1].output, producer) == 0,
                  "both genuine written words remain exact at the original read, no claim on immutable gaps");
        } else if (mode == 2) CHECK(result == RC_REGISTRY_OK && count == 0, "canceled writer contributes no output");
        else CHECK(result == RC_REGISTRY_BLOCKED && count == 0, "wrong or replaced projection cannot donate bytes");
        if (mode != 2) vk_gpa_write_complete(scope, scene);
        CHECK(donor_refs == 0, "each provider pin is released after the scope's actual lifetime");
        CHECK(rc_registry_gpu_capture_end(registry, &capture) == RC_REGISTRY_OK, "retire the original capture once");
        vk_gpa_unmap(base, base + page, replacement ? replacement : live, NULL);
        if (replacement) vk_gpa_unmap(base, base + page, live, NULL);
        vk_gpa_unmap(base + page, base + 2 * page, disjoint, NULL);
        gpu_done();
    }
    donor_mirror = donor_import = VK_NULL_HANDLE;
}

static void partial_remap_refuses(void) {'''),
('''    ordered_prefix();
    partial_remap_refuses();''','''    ordered_prefix();
    definite_mirror_stores();
    partial_remap_refuses();'''),
])
edit('tests/resource_writer_check.py',[
('''typedef struct VkGpaWriteScope VkGpaWriteScope;
''','''typedef struct VkGpaWriteScope VkGpaWriteScope;
typedef struct VkMemSpanCapture VkMemSpanCapture;
static void vk_mem_span_capture_release(VkMemSpanCapture **hold) { assert(!*hold); }
'''),
])
edit('tests/resource_effect_memo_consumer_check.py',[
('''typedef struct {VkExec *ex;const GfxShader *shader;int stage;uint32_t groups[3];int value,current,reads;} EffectInputCapture;''','''typedef struct {VkExec *ex;const GfxShader *shader;int stage;uint32_t groups[3];int value,current,reads;
 int mirrored_gpa;uint32_t gpa_set,gpa_binding;} EffectInputCapture;
enum {NVN_STAGE_CS=5};'''),
('''int rc_effect_supported(const RcEffectProgram *p){return p->supported;}''','''int rc_effect_supported(const RcEffectProgram *p){return p->supported;}
int rc_effect_has_mirrored_gpa_store_plan(const RcEffectProgram *p){(void)p;return 0;}
RcEffectResult rc_effect_evaluate_definite_stores(const RcEffectProgram *p,const RcEffectInputs *in,
 RcEffectRange *ranges,size_t capacity,size_t *count) {
 (void)p;(void)in;(void)ranges;(void)capacity;(void)count;abort();
}'''),
('''"effect_memo_for","effect_memo_release","effect_shader_ranges"''','''"effect_memo_for","effect_memo_release","effect_mirrored_gpa","effect_shader_ranges"'''),
])
(stage/'gpa-native-test.patch').write_bytes(''.join(patch).encode())
