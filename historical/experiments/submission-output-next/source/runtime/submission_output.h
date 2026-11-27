#pragma once

#include "submission_fixture.h"

void submission_output_scene(SubmissionFixtureToken, uint64_t fence);
void submission_output_gap(uint64_t fence, unsigned replay_kind);
