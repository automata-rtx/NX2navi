#pragma once

#include <stdint.h>

// In-process selector for the normal guest submission entry. The token follows the calling thread;
// other replays and continuations need their original ordered operation identity independently.
typedef struct {
    uint64_t app_epoch, guest_submit;
    uint32_t window, relative_app, in_frame, queue_flags;
    uint64_t queue_role;
} SubmissionFixtureToken;

SubmissionFixtureToken submission_fixture_current(void);
int submission_fixture_enabled(void);
void submission_fixture_span(uint64_t base, const void *bytes, uint64_t size);
void submission_fixture_snapshot(unsigned status, unsigned captured, unsigned unobserved);
// A zero fence tells the output observer to discard evidence accumulated for this token.
void submission_fixture_output_end(SubmissionFixtureToken, uint64_t fence);

enum {
    SUB_FIX_SNAPSHOT_CPU_COPY = 1,
    SUB_FIX_SNAPSHOT_NO_CPU_COPY,
    SUB_FIX_SNAPSHOT_NO_REGIONS,
    SUB_FIX_SNAPSHOT_UNAVAILABLE,
};
