#pragma once

typedef struct {
    uint64_t incarnation;
    uint32_t count;
} NvnTexturePoolIdentity;

const dpool_t *nvn_texture_pool_publication_record(const dpool_t *);
int nvn_texture_pool_publication_token(const dpool_t *);
static inline int nvn_texture_pool_command_ordered(uint32_t opcode, const void *payload) {
    return opcode == OP_SET_TEX_POOL && nvn_texture_pool_publication_token(((const p_set_pool *)payload)->pool);
}
void nvn_texture_pool_publication_ref(const dpool_t *, int delta);
NvnTexturePoolIdentity nvn_texture_pool_publication_identity(const dpool_t *);
void nvn_descriptor_pool_publication_stream(const op_hdr *, const uint8_t *end, int delta);

// The renderer owns the authored cell versions and all selected view leases.
int vk_texture_table_register(NvnTexturePoolIdentity, uint32_t cell, const tex_t *, const view_t *);
void vk_texture_table_retire_pool(NvnTexturePoolIdentity);
