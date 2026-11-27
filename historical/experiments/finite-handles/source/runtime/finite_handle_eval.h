#ifndef FINITE_HANDLE_EVAL_H
#define FINITE_HANDLE_EVAL_H

#include <stddef.h>
#include <stdint.h>

enum {
    FH_MAX_VALUES = 64, FH_MAX_NODES = 1024, FH_MAX_DEPTH = 64,
    FH_TEXTURE = 0, FH_SAMPLER = 1, FH_UBO = 0, FH_SSBO = 1,
};

typedef enum {
    FH_CONST = 1, FH_LOAD_UBO, FH_LOAD_SSBO, FH_CHOICE, FH_SELECT,
    FH_NEG, FH_NOT, FH_LOGICAL_NOT, FH_ADD, FH_SUB, FH_MUL, FH_AND, FH_OR, FH_XOR,
    FH_SHL, FH_SHR, FH_ASHR, FH_LOGICAL_OR, FH_LOGICAL_AND, FH_EQ, FH_NE,
    FH_UGT, FH_UGE, FH_ULT, FH_ULE, FH_SGT, FH_SGE, FH_SLT, FH_SLE,
    FH_UMIN, FH_UMAX, FH_SMIN, FH_SMAX, FH_UCLAMP, FH_SCLAMP, FH_OFFSET_ADD, FH_OFFSET_MUL,
} FhOpcode;

typedef struct {
    uint16_t a, b, c;
    uint8_t opcode, original_set;
} FhNode;

typedef struct {
    uint16_t root, original_binding, pool_size;
    uint8_t kind, original_set;
} FhUse;

typedef struct {
    const FhNode *nodes;
    const uint16_t *choices;
    const FhUse *uses;
    uint16_t node_count, choice_count, use_count;
} FhProgram;

typedef struct {
    uint8_t cache_key[32], translated_hash[32];
    FhProgram program;
} FhRecipe;

typedef struct {
    uint16_t original_binding, pool_index;
    uint8_t kind, original_set;
} FhHandle;

typedef struct {
    uint32_t count;
    FhHandle handles[FH_MAX_VALUES];
} FhResult;

// Load one little-endian word from a stage-specific, caller-certified snapshot of the original descriptor.
typedef int (*FhReadWord)(void *context, unsigned kind, unsigned original_set, unsigned original_binding,
                          uint64_t byte_offset, uint32_t *word);

// The shadow caller must revalidate the snapshot after success. Failure leaves result->count zero.
int fh_evaluate(const FhProgram *, FhReadWord, void *context, FhResult *result);
const FhProgram *fh_find_recipe(const FhRecipe *, size_t count, const uint8_t cache_key[32],
                                const uint8_t translated_hash[32]);

// Matching empty programs identify known refusals. Unmatched shader identities return no program.
extern const FhRecipe fh_field_recipes[];
extern const size_t fh_field_recipe_count;

#endif
