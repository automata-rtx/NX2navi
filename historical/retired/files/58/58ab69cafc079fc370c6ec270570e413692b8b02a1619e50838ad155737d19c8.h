#pragma once

#include "nvn_obj.h"

enum { NVN_SAMPLER_POOL_CELLS = 4096 };
typedef struct {
    samp_par state;
    unsigned char present;
} NvnSamplerCell;

typedef struct NvnSamplerAuthored {
    uint64_t incarnation, revision;
    const dpool_t *original;
    uint32_t count, populated, refs;
    NvnSamplerCell cells[];
} NvnSamplerAuthored;

int nvn_sampler_publication_open(dpool_t *key, dpool_t pool);
void nvn_sampler_publication_close(const dpool_t *key);
void nvn_sampler_publication_register(const dpool_t *key, int cell, const samp_par *state);
const dpool_t *nvn_sampler_publication_record(const dpool_t *key);
const dpool_t *nvn_sampler_publication_original(const dpool_t *token);
int nvn_sampler_publication_token(const dpool_t *token);
void nvn_sampler_publication_ref(const dpool_t *token, int delta);
void nvn_sampler_publication_stream(const op_hdr *first, const uint8_t *end, int delta);
NvnSamplerAuthored *nvn_sampler_publication_capture(const dpool_t *token);
void nvn_sampler_authored_release(NvnSamplerAuthored *snapshot);

