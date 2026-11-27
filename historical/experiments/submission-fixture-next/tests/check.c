#include <assert.h>
#include <stdlib.h>

#include "cfg.h"
#include "nvn_api.h"
#include "platform/platform.h"

GfxStats gfx_counters;
int nvn_submits_in_frame;
static uint64_t clock_ns;
static int64_t world;
static uint64_t copy_bytes;
static unsigned rows, ends, discarded, accepted;

const char *cfg_get(const char *key) { assert(!strcmp(key, "NX2NAVI_SUBMISSION_FIXTURE")); return "80:2,1000080:1"; }
uint64_t kern_now_ns(void) { return ++clock_ns; }
int64_t frame_step_world_us(void) { return world; }
void plat_mutex_lock(PlatMutex *m) { (void)m; }
void plat_mutex_unlock(PlatMutex *m) { (void)m; }
void rt_log(const char *f, ...) {
    if (strstr(f, "row app")) ++rows;
    if (strstr(f, "end window")) ++ends;
}
uint64_t nvn_handle_bytes(uint64_t h) { return h ? copy_bytes : 0; }

#include "submission_fixture.inc"

void submission_fixture_output_end(SubmissionFixtureToken token, uint64_t fence) {
    if (token.guest_submit == 52) {
        assert(!fence); // The overlapping present invalidates the selected token.
        ++discarded;
    } else if (!token.window) {
        assert(token.guest_submit == 53 && fence == 2);
        ++accepted;
    } else {
        assert(token.window == 1 && token.guest_submit == 55 && fence == 3);
        ++accepted;
    }
}

NvnTexturePoolIdentity nvn_texture_pool_publication_identity(const dpool_t *p) {
    return p ? (NvnTexturePoolIdentity){71, 8} : (NvnTexturePoolIdentity){0};
}
const dpool_t *nvn_sampler_publication_original(const dpool_t *p) { return p; }

static void add(uint64_t *words, size_t *used, uint32_t opcode, size_t length, const void *payload) {
    const size_t stride = (length + 15) & ~(size_t)7;
    op_hdr h = {opcode, (unsigned)stride};
    memcpy(words + *used / 8, &h, sizeof h);
    if (length) memcpy(words + *used / 8 + 1, payload, length);
    *used += stride;
}

static uint64_t fingerprint(tex_t *pin, uint64_t handle) {
    uint64_t words[128] = {0};
    size_t size = 0;
    add(words, &size, OP_BEGIN, 0, NULL);
    const p_set_rt rt = {.n = 1, .color = {pin}};
    add(words, &size, OP_SET_RT, sizeof rt, &rt);
    const p_copy_b2t copy = {.src = 17, .tex = pin, .r = {0, 0, 0, 4, 4, 1}};
    add(words, &size, OP_COPY_T2B, sizeof copy, &copy);
    const p_bind_handles tex = {.stage = 1, .first = 2, .n = 1, .src = 1234, .h = {handle}};
    add(words, &size, OP_BIND_TEX, offsetof(p_bind_handles, h) + 8, &tex);
    const p_report_counter count = {2, 500};
    add(words, &size, OP_REPORT_COUNTER, sizeof count, &count);
    add(words, &size, OP_END, 0, NULL);
    SubmissionDigest a = {0};
    assert(sub_fix_record(&a, words, size) && a.ops == 6 && a.reports == 1 && a.producers == 1 && !a.unavailable);
    assert(!sub_fix_record(&a, words, size - 1));
    assert(!sub_fix_record(&a, words, size + 8));
    copy_bytes = size;
    uint64_t ptr = (uintptr_t)words;
    sub_fix_prepared(&ptr, 1);
    return a.hash;
}

int main(void) {
    SubmissionFixtureWindow windows[2];
    assert(sub_fix_configure("15000000:3,18000000:1", windows) == 2 &&
           windows[0].world_us == 15000000 && windows[0].epochs == 3 && windows[1].world_us == 18000000);
    assert(!sub_fix_configure("99999999999999999999:3", windows));
    assert(!sub_fix_configure("18:", windows));
    assert(!sub_fix_configure("18:4", windows));
    assert(!sub_fix_configure("100:3,101:3", windows));
    tex_t pin = {.mem = (void *)5000, .serial = 32, .L = {.size = 256}, .d = {.width = 4, .height = 4}};
    tex_t other_pin = pin;
    const uint64_t before = fingerprint(&pin, 810);
    assert(before == fingerprint(&other_pin, 810));
    assert(before != fingerprint(&other_pin, 811));
    ++other_pin.d.width;
    assert(before != fingerprint(&other_pin, 810));

    queue_t queue = {0}, old = {0};
    sub_fix_queue(&old, 1, 1);
    sub_fix_queue(&old, 0, 0);
    sub_fix_queue(&queue, 6, 1);
    world = 80;
    gfx_counters.frames = 24;
    nvn_submits_in_frame = 1;
    sub_fix_begin(&queue, 51, 0);
    assert(!submission_fixture_current().guest_submit);
    sub_fix_end(&queue, 1);
    ++gfx_counters.frames;
    nvn_submits_in_frame = 0;
    sub_fix_begin(&queue, 52, 0);
    SubmissionFixtureToken current = submission_fixture_current();
    assert(current.app_epoch == 26 && current.guest_submit == 52 && current.relative_app == 0 && !current.in_frame);
    assert(current.queue_role == 2 && current.queue_flags == 6 && !sub_fix.issue_limits);
    fingerprint(&pin, 810);
    assert(sub_fix.commands.ops == 6);
    const uint8_t initial[] = {1, 2, 3, 4};
    const uint8_t modified[] = {1, 2, 3, 5};
    submission_fixture_snapshot(SUB_FIX_SNAPSHOT_CPU_COPY, 1, 0);
    crypto_blake2b_ctx saved = sub_fix.source_digest;
    submission_fixture_span(2048, initial, sizeof initial);
    crypto_blake2b_ctx h = sub_fix.source_digest;
    uint8_t prior_digest[16], new_digest[16];
    crypto_blake2b_final(&h, prior_digest);
    sub_fix.source_digest = saved;
    submission_fixture_span(2048, modified, sizeof modified);
    h = sub_fix.source_digest;
    crypto_blake2b_final(&h, new_digest);
    assert(memcmp(prior_digest, new_digest, 16));
    submission_fixture_span(2048, initial, UINT64_MAX);
    assert(sub_fix.source_overflow);
    sub_fix_present(1);
    sub_fix_present(0);
    assert(sub_fix.overlap != sub_fix_overlap_serial);
    sub_fix_end(&queue, 1);
    assert(rows == 1 && discarded == 1 && !submission_fixture_current().guest_submit);
    ++gfx_counters.frames;
    sub_fix_begin(&queue, 53, 0);
    // The complete sequence crosses WIP31's 32,768-op cutoff while remaining inside the byte budget.
    const unsigned nops = 40000;
    uint64_t *many = calloc(2 * nops + 2, sizeof *many);
    assert(many);
    size_t used = 0;
    add(many, &used, OP_BEGIN, 0, NULL);
    const p_barrier barrier = {.bits = 1};
    for (unsigned i = 0; i < nops; ++i) add(many, &used, OP_BARRIER, sizeof barrier, &barrier);
    add(many, &used, OP_END, 0, NULL);
    const uint64_t handle = (uintptr_t)many;
    copy_bytes = used;
    sub_fix_prepared(&handle, 1);
    assert(sub_fix.commands.ops == nops + 2 && sub_fix.commands.bytes == used &&
           !sub_fix.commands.unavailable && !sub_fix.command_limits);
    free(many);
    const size_t large = 3 * 1024 * 1024;
    uint8_t *cpu = calloc(large, 1);
    assert(cpu);
    submission_fixture_snapshot(SUB_FIX_SNAPSHOT_CPU_COPY, 1, 0);
    submission_fixture_span(4096, cpu, large);
    assert(sub_fix.source_bytes == large && sub_fix.source_eligible_bytes == large && !sub_fix.source_overflow);
    submission_fixture_span(16 * 1024 * 1024, cpu, SUB_FIX_MAX_SOURCE_BYTES);
    assert(sub_fix.source_eligible_bytes == large + SUB_FIX_MAX_SOURCE_BYTES && sub_fix.source_overflow);
    free(cpu);
    sub_fix_end(&queue, 2);
    assert(rows == 2 && accepted == 1 && !submission_fixture_current().guest_submit);
    ++gfx_counters.frames;
    sub_fix_begin(&queue, 54, 0);
    assert(!submission_fixture_current().guest_submit && ends == 1);
    sub_fix_end(&queue, 1);
    world = 1000080;
    sub_fix_begin(&queue, 55, 0);
    assert(submission_fixture_current().window == 1);
    copy_bytes = SUB_FIX_MAX_COMMAND_BYTES + 8;
    const uint64_t metadata_only = 1;
    sub_fix_prepared(&metadata_only, 1);
    assert(sub_fix.command_limits == SUB_FIX_COMMAND_BYTES && sub_fix.command_bytes == copy_bytes &&
           !sub_fix.commands.bytes && !sub_fix.issue_limits);
    // A truncated command fingerprint still sends its actual fence to the output observer.
    sub_fix_end(&queue, 3);
    ++gfx_counters.frames;
    sub_fix_begin(&queue, 56, 0);
    assert(!submission_fixture_current().guest_submit && ends == 2 && accepted == 2 && rows == 3);
    sub_fix_end(&queue, 1);
}
