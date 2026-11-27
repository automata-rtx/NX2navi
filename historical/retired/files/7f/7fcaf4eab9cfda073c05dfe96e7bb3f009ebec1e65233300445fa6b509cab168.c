#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include "nvn_api.h"
#include "platform/platform.h"

void plat_mutex_lock(PlatMutex *mutex) { AcquireSRWLockExclusive((SRWLOCK *)mutex); }
void plat_mutex_unlock(PlatMutex *mutex) { ReleaseSRWLockExclusive((SRWLOCK *)mutex); }

void rt_fatal(const char *format, ...) {
    fprintf(stderr, "unexpected runtime failure: %s\n", format);
    exit(1);
}

#include "nvn_sampler_publication.inc"

#define REQUIRE(a) do { if (!(a)) { fprintf(stderr, "failure at line %d: %s\n", __LINE__, #a); exit(1); } } while (0)

typedef struct {
    op_hdr set;
    p_set_pool payload;
    op_hdr stop;
} Recording;

typedef struct {
    const dpool_t *key;
    samp_par nearest, linear;
} SamplerMutation;

static DWORD WINAPI change_sampler(LPVOID data) {
    SamplerMutation *mutation = data;
    for (unsigned i = 0; i < 2000; i++)
        nvn_sampler_publication_register(mutation->key, 3, i & 1u ? &mutation->linear : &mutation->nearest);
    return 0;
}

int main(void) {
    dpool_t original = {0}, unrelated = {0}, too_wide = {0};
    samp_par nearest = {.magf = NVN_MAG_FILTER_NEAREST, .minf = NVN_MIN_FILTER_NEAREST, .aniso = 1};
    samp_par linear = nearest;
    linear.magf = NVN_MAG_FILTER_LINEAR;
    linear.minf = NVN_MIN_FILTER_LINEAR;
    REQUIRE(nvn_sampler_publication_open(&original, (dpool_t){.n = NVN_SAMPLER_POOL_CELLS}));
    REQUIRE(nvn_sampler_publication_open(&unrelated, (dpool_t){.n = NVN_SAMPLER_POOL_CELLS}));
    const dpool_t *token = nvn_sampler_publication_record(&original);
    REQUIRE(nvn_sampler_publication_token(token) && nvn_sampler_publication_original(token) == &original);
    Recording recording = {{OP_SET_SAMP_POOL, sizeof(op_hdr) + sizeof(p_set_pool)}, {token}, {OP_END, sizeof(op_hdr)}};
    nvn_sampler_publication_stream(&recording.set, NULL, 1);
    nvn_sampler_publication_ref(token, -1);
    nvn_sampler_publication_register(&original, 3, &nearest);
    nvn_sampler_publication_register(&unrelated, 3, &linear);
    nvn_sampler_publication_register(&original, NVN_SAMPLER_POOL_CELLS - 1, &linear);
    NvnSamplerAuthored *before = nvn_sampler_publication_capture(recording.payload.pool);
    REQUIRE(before->populated == 2 && before->cells[3].state.magf == nearest.magf);
    REQUIRE(before->cells[NVN_SAMPLER_POOL_CELLS - 1].state.magf == linear.magf && !before->cells[4].present);

    nvn_sampler_publication_register(&original, 3, &nearest);
    nvn_sampler_publication_register(&original, -1, &linear);
    nvn_sampler_publication_register(&original, NVN_SAMPLER_POOL_CELLS, &linear);
    NvnSamplerAuthored *reuse = nvn_sampler_publication_capture(token);
    REQUIRE(reuse == before);
    nvn_sampler_authored_release(reuse);

    nvn_sampler_publication_register(&original, 3, &linear);
    NvnSamplerAuthored *changed = nvn_sampler_publication_capture(token);
    REQUIRE(changed != before && changed->incarnation == before->incarnation && changed->revision > before->revision);
    REQUIRE(changed->cells[3].state.magf == linear.magf && before->cells[3].state.magf == nearest.magf);
    SamplerMutation mutation = {&original, nearest, linear};
    HANDLE writer = CreateThread(NULL, 0, change_sampler, &mutation, 0, NULL);
    REQUIRE(writer != NULL);
    uint64_t last = changed->revision;
    for (unsigned i = 0; i < 2000; i++) {
        NvnSamplerAuthored *captured = nvn_sampler_publication_capture(token);
        REQUIRE(captured->revision >= last && captured->incarnation == before->incarnation);
        REQUIRE(captured->cells[3].present &&
            ((captured->cells[3].state.magf == nearest.magf && captured->cells[3].state.minf == nearest.minf) ||
             (captured->cells[3].state.magf == linear.magf && captured->cells[3].state.minf == linear.minf)));
        REQUIRE(before->cells[3].state.magf == nearest.magf && changed->cells[3].state.magf == linear.magf);
        last = captured->revision;
        nvn_sampler_authored_release(captured);
    }
    REQUIRE(WaitForSingleObject(writer, 5000) == WAIT_OBJECT_0);
    CloseHandle(writer);
    nvn_sampler_authored_release(changed);
    changed = nvn_sampler_publication_capture(token);

    nvn_sampler_publication_close(&original);
    REQUIRE(nvn_sampler_publication_open(&original, (dpool_t){.n = NVN_SAMPLER_POOL_CELLS}));
    nvn_sampler_publication_register(&original, 4, &nearest);
    const dpool_t *replacement = nvn_sampler_publication_record(&original);
    NvnSamplerAuthored *new_owner = nvn_sampler_publication_capture(replacement);
    reuse = nvn_sampler_publication_capture(token);
    REQUIRE(replacement != token && new_owner->incarnation != before->incarnation);
    REQUIRE(new_owner->original == before->original && new_owner->cells[4].present && !new_owner->cells[3].present);
    REQUIRE(reuse == changed && reuse->cells[3].state.magf == linear.magf);
    nvn_sampler_authored_release(reuse);
    nvn_sampler_publication_stream(&recording.set, NULL, -1);
    REQUIRE(before->cells[3].state.magf == nearest.magf);
    nvn_sampler_authored_release(before);
    nvn_sampler_authored_release(changed);
    nvn_sampler_publication_ref(replacement, -1);
    nvn_sampler_publication_close(&original);
    REQUIRE(new_owner->cells[4].present);
    nvn_sampler_authored_release(new_owner);
    nvn_sampler_publication_close(&unrelated);
    REQUIRE(nvn_sampler_publication_open(&too_wide, (dpool_t){.n = NVN_SAMPLER_POOL_CELLS + 1}));
    REQUIRE(nvn_sampler_publication_record(&too_wide) == &too_wide);
    REQUIRE(!nvn_sampler_publication_capture(&too_wide));
    nvn_sampler_publication_close(&too_wide);
    REQUIRE(!sampler_original_pools);
    puts("sampler authored owner: whole population, unchanged reuse, concurrent old/new versions, same-address replacement and retention passed");
}
