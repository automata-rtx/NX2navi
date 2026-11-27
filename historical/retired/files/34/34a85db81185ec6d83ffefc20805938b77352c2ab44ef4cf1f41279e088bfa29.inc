#include "focused_c0_probe_spv.h"
#include "hdr_fullscreen_spv.h"
#include "vk_native_custody.h"

enum {
    C0_WIDTH = 29, C0_HEIGHT = 19, C0_GUARD = 32, C0_PITCH = (C0_WIDTH + 8) * 4,
    C0_REPORT_SIZE = C0_PITCH * C0_HEIGHT + C0_GUARD * 2,
    C0_IMAGE_WRITER = 17, C0_IMAGE_READER = 18, C0_SAMPLER = 3, C0_ALIAS_OFFSET = 0x10200,
};
typedef struct {
    uint32_t offset, size;
    int32_t max_x, max_y, origin_x, origin_y;
    uint32_t first, second;
} FocusedPush;

enum { R11_RED = 0x000003c0, R11_GREEN = 0x001e0000, R11_BLUE = 0x78000000 };
static const FocusedPush c0_full = {0x58, 24, C0_WIDTH - 1, C0_HEIGHT - 1, 0, 0, R11_RED, R11_BLUE};
static const FocusedPush c0_partial = {0x58, 24, 12, 6, 3, 5, R11_GREEN, 0};
static const FocusedPush c0_successor = {0x58, 24, C0_WIDTH - 1, C0_HEIGHT - 1, 0, 0, R11_GREEN, R11_GREEN};

typedef struct {
    prog_t program;
    uint8_t controls[2][0x880], code[2][0x80];
} FocusedC0Program;

static int c0_cancel, c0_discarded, c0_mutate, c0_mutations;
static unsigned c0_reader_issues;
static VkImage c0_sample_image;
static VkImageView c0_sample_view;
static VkImageLayout c0_sample_layout;
static unsigned c0_sample_set;
static uint64_t c0_sample_scene;
static VkDescriptorBufferInfo c0_packets[8];
static unsigned c0_npackets;
static uint64_t c0_queue_fence;
static int c0_queue_recorded;
void vk_exec_probe_shader(const uint8_t *control, const GfxShader *shader);
uint64_t vk_sync_handed_final_fence(void);
int focused_c0_image_fact(VkImage image, VkNativeImageFact *fact);

void focused_c0_queue_part(uint64_t fence, int contains_commands) {
    c0_queue_fence = fence;
    c0_queue_recorded = contains_commands;
}

int focused_c0_finish_recording(int n) {
    if (!n || !c0_cancel) return n;
    c0_cancel = 0;
    c0_discarded = n;
    return 0;
}

void focused_c0_after_packet(uint8_t *push, VkDescriptorBufferInfo bound, const int32_t original[4]) {
    if (c0_npackets >= sizeof c0_packets / sizeof *c0_packets) rt_fatal("focused C0 packet inventory");
    c0_packets[c0_npackets++] = bound;
    if (!c0_mutate) return;
    if (memcmp(original, &c0_full.max_x, 4 * sizeof *original) ||
        memcmp(push + c0_full.offset, &c0_full.max_x, c0_full.size))
        rt_fatal("focused C0 full command did not capture the original words");
    c0_mutate = 0;
    ++c0_mutations;
    memcpy(push + c0_partial.offset, &c0_partial.max_x, c0_partial.size);
    printf("focused-c0: mutate-after-capture buffer=%p offset=%llu size=%llu original-max=%d,%d "
           "replay-max=%d,%d replay-origin=%d,%d\n", (void *)bound.buffer, (unsigned long long)bound.offset,
           (unsigned long long)bound.range, original[0], original[1], c0_partial.max_x, c0_partial.max_y,
           c0_partial.origin_x, c0_partial.origin_y);
}

void focused_c0_read_issued(VkImage img, VkImageView view, VkImageLayout layout, unsigned set, uint64_t scene) {
    ++c0_reader_issues;
    c0_sample_image = img;
    c0_sample_view = view;
    c0_sample_layout = layout;
    c0_sample_set = set;
    c0_sample_scene = scene;
    printf("focused-c0: actual-reader scene=%llu opcode=26 set=%u binding=5 image=%p view=%p layout=%u\n",
           (unsigned long long)scene, set, (void *)img, (void *)view, layout);
}

static int c0_programs(FocusedC0Program *reader, FocusedC0Program *writer) {
    const GfxShader *vs = gfx_shader_own(hdr_fullscreen_spv, sizeof hdr_fullscreen_spv / sizeof(uint32_t),
        "{\"key\":\"focused-c0-vs\",\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[]}");
    const GfxShader *fs = gfx_shader_own(focused_c0_reader_spv, sizeof focused_c0_reader_spv / sizeof(uint32_t),
        "{\"key\":\"focused-c0-fs\",\"stage\":\"ps\",\"cbufs\":[],\"sbufs\":[],\"images\":[],"
        "\"textures\":[{\"binding\":5,\"cbuf_slot\":2,\"handle\":8,\"type\":3}]}");
    const GfxShader *cs = gfx_shader_own(focused_c0_store_spv, sizeof focused_c0_store_spv / sizeof(uint32_t),
        "{\"key\":\"focused-c0-cs\",\"stage\":\"cs\",\"cbufs\":[{\"binding\":4,\"slot\":0}],\"sbufs\":[],\"textures\":[],"
        "\"images\":[{\"binding\":3,\"cbuf_slot\":-1,\"handle\":76,\"type\":3,\"format\":\"R32Uint\",\"flags\":4}]}");
    CHECK(vs && fs && cs, "authored graphics and C0 compute Vulkan modules");
    const uint32_t length = sizeof writer->code[0];
    reader->program = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 2};
    for (uint32_t stage = 0; stage < 2; ++stage) {
        memcpy(reader->controls[stage] + 0x704, &length, sizeof length);
        memcpy(reader->controls[stage] + 0x714, &stage, sizeof stage);
        reader->program.sd[stage] = (NVNshaderData){.data = (uintptr_t)reader->code[stage], .control = reader->controls[stage]};
        vk_exec_probe_shader(reader->controls[stage], stage == NVN_STAGE_FS ? fs : vs);
    }
    const uint32_t magic = 0x98761234, stage = (uint32_t)GFX_STAGE_CS << 16;
    const uint32_t local[3] = {128, 1, 1};
    memcpy(writer->controls[0], &magic, sizeof magic);
    memcpy(writer->controls[0] + 0x38, &length, sizeof length);
    memcpy(writer->controls[0] + 0x54, &stage, sizeof stage);
    memcpy(writer->controls[0] + 0x58, local, sizeof local);
    writer->program = (prog_t){.magic = NVN_PROG_MAGIC, .serial = nvn_new_serial(), .nstage = 1,
        .sd = {{.data = (uintptr_t)writer->code[0], .control = writer->controls[0]}}};
    vk_exec_probe_shader(writer->controls[0], cs);
    return 0;
}

static void c0_texture(tex_t *texture, pool_t *pool, uint64_t offset, int format, int image) {
    init_tex(texture, pool, offset, format);
    texture->serial = nvn_new_serial();
    texture->d.width = C0_WIDTH;
    texture->d.height = C0_HEIGHT;
    if (image) texture->d.flags |= NVN_TEXTURE_FLAGS_IMAGE;
    nvn_tex_layout(&texture->d, &texture->L);
}

static uint64_t c0_submit(const GfxBackend *b, uint8_t *stream, uint8_t *end) {
    put(end, OP_END, NULL, 0);
    const uint64_t handle = (uintptr_t)stream;
    const uint64_t f = b->submit(&handle, 1);
    return f && b->fence_wait(f, UINT64_C(5000000000)) ? f : 0;
}

static uint8_t *c0_record_write(uint8_t *end, const prog_t *writer, const FocusedPush *push) {
    const p_bind_program program = {writer, 1 << GFX_STAGE_CS};
    end = put(end, OP_BIND_PROGRAM, &program, sizeof program);
    const p_bind_handles image = {.stage = GFX_STAGE_CS, .first = 2, .n = 1, .h = {C0_IMAGE_WRITER}};
    end = put(end, OP_BIND_IMG, &image, sizeof image);
    end = put(end, OP_PUSH_CC, push, sizeof *push);
    const p_dispatch groups = {2, 2, 1, 0};
    return put(end, OP_DISPATCH, &groups, sizeof groups);
}

static int c0_write(const GfxBackend *b, const prog_t *writer, const FocusedPush *push, int mutation,
                    int cancel, uint64_t *fence) {
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    end = c0_record_write(end, writer, push);
    const unsigned packets = c0_npackets;
    c0_mutate = mutation;
    c0_cancel = cancel;
    c0_discarded = 0;
    *fence = c0_submit(b, stream, end);
    const uint64_t handed = vk_sync_handed_final_fence();
    CHECK(*fence && !c0_cancel && !c0_mutate && c0_npackets == packets + 1,
          "recorded dispatch captured one genuine C0 packet, scene=%llu packets=%u",
          (unsigned long long)*fence, c0_npackets - packets);
    CHECK(c0_queue_fence == *fence && handed >= *fence &&
          (cancel ? c0_discarded && !c0_queue_recorded : !c0_discarded && c0_queue_recorded),
          "independent queue disposition scene=%llu handover=%llu canceled=%d recorded=%d",
          (unsigned long long)*fence, (unsigned long long)handed, cancel, c0_discarded);
    printf("focused-c0: writer-disposition scene=%llu handed=%llu known-unhanded=%d recorded=%d\n",
           (unsigned long long)*fence, (unsigned long long)handed, cancel, c0_discarded);
    return 0;
}

static uint32_t c0_color(const FocusedPush *push, unsigned x, unsigned y, uint32_t preceding) {
    const int sx = (int)x - push->origin_x, sy = (int)y - push->origin_y;
    if (sx < 0 || sy < 0 || sx > push->max_x || sy > push->max_y) return preceding;
    return sx % 16 < 8 ? push->first : push->second;
}

static uint32_t c0_rgba(uint32_t word) {
    return UINT32_C(0xff000000) | (word == R11_RED ? 0xff : word == R11_GREEN ? 0xff00 :
                                 word == R11_BLUE ? 0xff0000 : 0);
}

typedef struct {
    const prog_t *writer;
    const FocusedPush *push;
    uint64_t foreign_address;
} FocusedC0Prefix;

static int c0_read(const GfxBackend *b, const prog_t *program, const tex_t *target, VkImage input,
                   uint8_t *report, const uint32_t wanted[], const char *phase, uint64_t after,
                   const FocusedC0Prefix *prefix) {
    memset(report, 0xac, C0_REPORT_SIZE);
    b->guest_written((uintptr_t)report, C0_REPORT_SIZE);
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    const unsigned packets = c0_npackets;
    if (prefix) {
        end = c0_record_write(end, prefix->writer, prefix->push);
        if (prefix->foreign_address) {
            const p_clear_buf change = {.addr = prefix->foreign_address, .size = 4, .value = UINT32_C(0x5184726f)};
            end = put(end, OP_CLEAR_BUF, &change, sizeof change);
        }
    }
    const p_set_rt attachments = {.n = 1, .color = {target}};
    end = put(end, OP_SET_RT, &attachments, sizeof attachments);
    const p_scissor region = {0, 0, C0_WIDTH, C0_HEIGHT};
    end = put(end, OP_SCISSOR, &region, sizeof region);
    const p_clear_color clear = {0, 15, {1, 0, 1, 1}};
    end = put(end, OP_CLEAR_COLOR, &clear, sizeof clear);
    p_viewports viewport = {.n = 1};
    viewport.v[0][2] = C0_WIDTH;
    viewport.v[0][3] = C0_HEIGHT;
    viewport.v[0][5] = 1;
    end = put(end, OP_VIEWPORTS, &viewport, sizeof viewport);
    const p_bind_program shader = {program, 3};
    end = put(end, OP_BIND_PROGRAM, &shader, sizeof shader);
    const p_bind_handles image = {.stage = NVN_STAGE_FS, .n = 1, .h = {C0_IMAGE_READER | ((uint64_t)C0_SAMPLER << 20)}};
    end = put(end, OP_BIND_TEX, &image, sizeof image);
    const p_draw_idx draw = {.prim = NVN_DRAW_PRIMITIVE_TRIANGLES, .itype = NVN_INDEX_TYPE_UNSIGNED_SHORT,
                             .count = 3, .ibuf = (uintptr_t)(target->pool->mem + 0x70000)};
    end = put(end, OP_DRAW_IDX, &draw, sizeof draw);
    const int64_t stride = C0_PITCH;
    end = put(end, OP_COPY_STRIDE, &stride, sizeof stride);
    const p_copy_b2t readback = {.src = (uintptr_t)(report + C0_GUARD), .tex = target, .r = {0, 0, 0, C0_WIDTH, C0_HEIGHT, 1}};
    end = put(end, OP_COPY_T2B, &readback, sizeof readback);
    const unsigned issues = c0_reader_issues;
    const uint64_t fence = c0_submit(b, stream, end);
    CHECK(fence && fence > after && c0_sample_scene == fence && c0_reader_issues == issues + 1 &&
          c0_sample_image == input && c0_sample_view && c0_sample_set == 1 &&
          c0_sample_layout == VK_IMAGE_LAYOUT_GENERAL, "%s actual compatible Vk122 reader on held image", phase);
    CHECK(c0_npackets == packets + !!prefix, "%s exact writer cut count", phase);
    b->guest_read((uintptr_t)report, C0_REPORT_SIZE);
    for (unsigned y = 0; y < C0_HEIGHT; ++y) {
        for (unsigned x = 0; x < C0_WIDTH; ++x) {
            uint32_t actual;
            memcpy(&actual, report + C0_GUARD + y * C0_PITCH + x * 4, sizeof actual);
            CHECK(actual == c0_rgba(wanted[y * C0_WIDTH + x]), "%s x=%u y=%u got=%#x expected=%#x",
                  phase, x, y, actual, c0_rgba(wanted[y * C0_WIDTH + x]));
        }
        for (unsigned byte = C0_WIDTH * 4; byte < C0_PITCH; ++byte)
            CHECK(report[C0_GUARD + y * C0_PITCH + byte] == 0xac, "%s pitch guard y=%u byte=%u", phase, y, byte);
    }
    for (unsigned i = 0; i < C0_GUARD; ++i)
        CHECK(report[i] == 0xac && report[C0_REPORT_SIZE - 1 - i] == 0xac, "%s leading/trailing guard", phase);
    printf("focused-c0: %s pixels=%u guards=%u reader=%llu after=%llu\n", phase, C0_WIDTH * C0_HEIGHT,
           2 * C0_GUARD + (C0_PITCH - C0_WIDTH * 4) * C0_HEIGHT,
           (unsigned long long)fence, (unsigned long long)after);
    return 0;
}

static int c0_map(const GfxBackend *b, pool_t *window, const pool_t *physical) {
    const nvn_mapping_t mapping = {(const NVNmemoryPool *)(const void *)physical, 0, 0, 0x100000, 0, 0};
    return b->pool_map_virtual(window, 1, &mapping);
}

static int c0_alias_write(const GfxBackend *b, uint64_t address, uint8_t *report, int discard, uint64_t *fence) {
    memset(report, 0xac, C0_GUARD * 2 + 4);
    b->guest_written((uintptr_t)report, C0_GUARD * 2 + 4);
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    const uint32_t canary = UINT32_C(0x7b3c5926);
    const p_clear_buf change = {.addr = address, .size = 4, .value = canary};
    end = put(end, OP_CLEAR_BUF, &change, sizeof change);
    const p_copy_b2b check = {address, (uintptr_t)(report + C0_GUARD), 4};
    end = put(end, OP_COPY_B2B, &check, sizeof check);
    c0_cancel = discard;
    c0_discarded = 0;
    *fence = c0_submit(b, stream, end);
    const uint64_t handed = vk_sync_handed_final_fence();
    CHECK(*fence && !c0_cancel && c0_queue_fence == *fence && handed >= *fence &&
          (discard ? c0_discarded && !c0_queue_recorded : !c0_discarded && c0_queue_recorded),
          "cross-batch buffer write disposition scene=%llu handed=%llu discard=%d",
          (unsigned long long)*fence, (unsigned long long)handed, discard);
    b->guest_read((uintptr_t)report, C0_GUARD * 2 + 4);
    uint32_t actual;
    memcpy(&actual, report + C0_GUARD, sizeof actual);
    CHECK(actual == (discard ? UINT32_C(0xacacacac) : canary),
          "real buffer write and report got=%#x discard=%d", actual, discard);
    for (unsigned i = 0; i < C0_GUARD; ++i)
        CHECK(report[i] == 0xac && report[C0_GUARD + 4 + i] == 0xac, "actual alias raw report guards");
    printf("focused-c0: alias-write scene=%llu guest=%#llx bytes=4 value=%#x discard=%d\n",
           (unsigned long long)*fence, (unsigned long long)address, actual, discard);
    return 0;
}

static int focused_native_c0(const GfxBackend *b, uint8_t *guest) {
    FocusedC0Program reader = {0}, writer = {0};
    if (c0_programs(&reader, &writer)) return 1;
    pool_t physical = {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .mem = guest + 0xa00000,
        .game_mem = guest + 0xa00000, .size = 0x100000};
    pool_t window = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1,
        .mem = (uint8_t *)(uintptr_t)RT_GPU_VA_BASE, .size = 0x100000};
    pool_t alias = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1,
        .mem = (uint8_t *)(uintptr_t)(RT_GPU_VA_BASE + 0x200000), .size = 0x100000};
    pool_t host = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
        .game_mem = guest + 0x800000, .size = 0x100000};
    CHECK(vk_fix_zero() && b->pool_init(&physical) && b->pool_init(&window) && b->pool_init(&alias) &&
          b->pool_init(&host) && c0_map(b, &window, &physical) && c0_map(b, &alias, &physical),
          "MapVirtual over one original canonical backing and independent guarded report");
    const uint16_t indices[3] = {0, 1, 2};
    memcpy(host.mem + 0x70000, indices, sizeof indices);
    b->guest_written((uintptr_t)(host.mem + 0x70000), sizeof indices);
    tex_t carrier, requested, foreign, target;
    c0_texture(&carrier, &window, C0_ALIAS_OFFSET, NVN_FORMAT_R11G11B10F, 1);
    c0_texture(&requested, &window, C0_ALIAS_OFFSET, NVN_FORMAT_RGB9E5F, 1);
    c0_texture(&foreign, &alias, C0_ALIAS_OFFSET, NVN_FORMAT_R11G11B10F, 1);
    c0_texture(&target, &host, 0, NVN_FORMAT_RGBA8, 0);
    const view_t words = {.set_format = 1, .format = NVN_FORMAT_R32UI, .set_levels = 1, .nlevels = 1};
    vk_texture_register(C0_IMAGE_WRITER, &requested, &words);
    vk_texture_register(C0_IMAGE_READER, &carrier, NULL);
    const samp_par sampler = {.minf = NVN_MIN_FILTER_NEAREST, .magf = NVN_MAG_FILTER_NEAREST,
        .ws = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wt = NVN_WRAP_MODE_CLAMP_TO_EDGE, .wr = NVN_WRAP_MODE_CLAMP_TO_EDGE, .lod_max = 1};
    vk_sampler_register(C0_SAMPLER, &sampler);

    VkNativeMapping original, other;
    CHECK(vk_native_mapping_capture(&carrier, &original) && vk_native_mapping_capture(&foreign, &other) &&
          original.window != other.window && original.interval.mapping != other.interval.mapping &&
          rc_range_equal(original.interval.range, other.interval.range),
          "separate guest mapping addresses normalize to the same canonical backing/range");
    printf("focused-c0: mapping original=%llu alias=%llu backing=%llu offset=%#llx size=%#llx\n",
           (unsigned long long)original.interval.mapping, (unsigned long long)other.interval.mapping,
           (unsigned long long)original.interval.range.backing, (unsigned long long)original.interval.range.offset,
           (unsigned long long)original.interval.range.size);

    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    const p_clear_tex seed = {.tex = &carrier, .r = {0, 0, 0, C0_WIDTH, C0_HEIGHT, 1}, .mask = 15, .c.f = {0, 1, 0, 1}};
    end = put(end, OP_CLEAR_TEX, &seed, sizeof seed);
    const uint64_t seeded = c0_submit(b, stream, end);
    CHECK(seeded, "native authored seed handed");
    const VkTexImage *live = vk_texture_get(&carrier);
    VkNativeImageFact birth;
    CHECK(live && live->image && live->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 &&
          focused_c0_image_fact(live->image, &birth) && birth.generation &&
          vk_native_mapping_equal(&birth.placement.original, &original), "independently allocated held native Vk122 carrier");
    const VkImage retained = live->image;
    printf("focused-c0: native-owner identity=%llu carrier=%p requested-serial=%llu selected-serial=%llu\n",
           (unsigned long long)birth.generation, (void *)retained, (unsigned long long)requested.serial,
           (unsigned long long)carrier.serial);

    uint32_t expected[C0_WIDTH * C0_HEIGHT];
    for (unsigned i = 0; i < C0_WIDTH * C0_HEIGHT; ++i) expected[i] = R11_GREEN;
    uint8_t *report = host.mem + 0x80000;
    uint64_t full, partial, canceled, interfered;
    if (c0_read(b, &reader.program, &target, retained, report, expected, "seed", seeded, NULL) ||
        c0_write(b, &writer.program, &c0_full, 1, 0, &full)) return 1;
    for (unsigned y = 0; y < C0_HEIGHT; ++y)
        for (unsigned x = 0; x < C0_WIDTH; ++x)
            expected[y * C0_WIDTH + x] = c0_color(&c0_full, x, y, expected[y * C0_WIDTH + x]);
    CHECK(c0_mutations == 1, "mutable source replaced only after original C0 byte capture");
    uint64_t intermediate = full;
    for (unsigned i = 0; i < 6; ++i)
        if (c0_alias_write(b, other.interval.address + 0x40000, host.mem + 0x90000, 0, &intermediate)) return 1;
    CHECK(intermediate > full + 5, "six real disjoint intervening writes after the original full producer");
    if (c0_read(b, &reader.program, &target, retained, report, expected, "full-after-push-change", full, NULL)) return 1;

    uint64_t foreign_canceled;
    if (c0_alias_write(b, other.interval.address, host.mem + 0x90000, 1, &foreign_canceled) ||
        c0_read(b, &reader.program, &target, retained, report, expected, "after-unhanded-foreign-alias", foreign_canceled, NULL) ||
        c0_write(b, &writer.program, &c0_partial, 0, 0, &partial)) return 1;
    const VkDescriptorBufferInfo a = c0_packets[0], p = c0_packets[1];
    CHECK(a.range == 0x800 && p.range == 0x800, "both genuine original B4 slices are 0x800 bytes");
    unsigned changed = 0, preserved = 0;
    for (unsigned y = 0; y < C0_HEIGHT; ++y)
        for (unsigned x = 0; x < C0_WIDTH; ++x) {
            uint32_t *pixel = &expected[y * C0_WIDTH + x];
            const uint32_t next = c0_color(&c0_partial, x, y, *pixel);
            if (next == *pixel) ++preserved;
            else ++changed;
            *pixel = next;
        }
    CHECK(changed == 91 && preserved == 460, "shifted partial writer differs only inside exact translated rectangle");
    printf("focused-c0: partial expected changed=%u preserved=%u\n", changed, preserved);
    if (c0_read(b, &reader.program, &target, retained, report, expected, "shifted-partial", partial, NULL) ||
        c0_write(b, &writer.program, &c0_successor, 0, 1, &canceled) ||
        c0_read(b, &reader.program, &target, retained, report, expected, "after-unhanded-successor", canceled, NULL)) return 1;

    if (c0_write(b, &writer.program, &c0_full, 0, 0, &full) ||
        c0_alias_write(b, other.interval.address, host.mem + 0x90000, 0, &interfered)) return 1;
    for (unsigned y = 0; y < C0_HEIGHT; ++y)
        for (unsigned x = 0; x < C0_WIDTH; ++x)
            expected[y * C0_WIDTH + x] = c0_color(&c0_full, x, y, 0);
    if (c0_read(b, &reader.program, &target, retained, report, expected, "canonical-alias-private-plane", interfered, NULL)) return 1;
    const FocusedC0Prefix same = {.writer = &writer.program, .push = &c0_full};
    const FocusedC0Prefix conflict = {.writer = &writer.program, .push = &c0_full, .foreign_address = other.interval.address};
    if (c0_read(b, &reader.program, &target, retained, report, expected, "same-recording-authoritative", interfered, &same) ||
        c0_read(b, &reader.program, &target, retained, report, expected, "same-recording-canonical-alias", interfered, &conflict))
        return 1;
    CHECK(c0_npackets == 6 && c0_reader_issues == 8, "six writer cuts and eight actual readers");
    printf("focused-c0: passed reader-pixels=%u report-guard-bytes=%u prior-preserved-after-cancel=1 "
           "buffer-raw-guard-bytes=%u\n", 8 * C0_WIDTH * C0_HEIGHT,
           8 * (2 * C0_GUARD + (C0_PITCH - C0_WIDTH * 4) * C0_HEIGHT), 8 * C0_GUARD * 2);
    return 0;
}
