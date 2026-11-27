#include "finite_handle_eval.h"
#include <string.h>

enum { FH_SET_WORDS = 4096, FH_WORK = 65536, FH_MAX_USES = FH_MAX_NODES };

typedef struct {
    uint32_t data; // A singleton value or the first word of a larger set.
    uint8_t count;
} FhValue;

typedef struct {
    const FhProgram *program;
    FhReadWord read;
    void *context;
    FhValue memo[FH_MAX_NODES];
    uint32_t sets[FH_SET_WORDS];
    unsigned words, remaining;
} Evaluator;

typedef struct {
    uint32_t values[FH_MAX_VALUES];
    unsigned count;
} ValueList;

_Static_assert(sizeof(FhNode) == 8, "Finite-handle node layout");

static uint32_t word_at(const Evaluator *e, FhValue v, unsigned i) {
    return v.count == 1 ? v.data : e->sets[v.data + i];
}

static int append(Evaluator *e, ValueList *list, uint32_t word) {
    if (!e->remaining) return 0;
    --e->remaining;
    for (unsigned i = 0; i < list->count; ++i)
        if (list->values[i] == word) return 1;
    if (list->count == FH_MAX_VALUES) return 0;
    list->values[list->count++] = word;
    return 1;
}

static int append_values(Evaluator *e, ValueList *list, FhValue value) {
    for (unsigned i = 0; i < value.count; ++i)
        if (!append(e, list, word_at(e, value, i))) return 0;
    return 1;
}

static FhValue remember(Evaluator *e, const ValueList *list) {
    if (list->count == 1) return (FhValue){list->values[0], 1};
    if (!list->count || list->count > FH_SET_WORDS - e->words) return (FhValue){0};
    const FhValue value = {e->words, (uint8_t)list->count};
    memcpy(e->sets + e->words, list->values, list->count * sizeof list->values[0]);
    e->words += list->count;
    return value;
}

static uint32_t signed_order(uint32_t word) {
    return word ^ UINT32_C(0x80000000);
}

static int apply(unsigned opcode, uint32_t a, uint32_t b, uint32_t c, uint32_t *word) {
    uint32_t value;
    switch (opcode) {
    case FH_NEG: value = 0u - a; break;
    case FH_NOT: value = ~a; break;
    case FH_LOGICAL_NOT: value = !a; break;
    case FH_ADD: value = a + b; break;
    case FH_SUB: value = a - b; break;
    case FH_MUL: value = a * b; break;
    case FH_AND: value = a & b; break;
    case FH_OR: value = a | b; break;
    case FH_XOR: value = a ^ b; break;
    case FH_SHL: case FH_SHR: case FH_ASHR:
        if (b >= 32) return 0;
        value = opcode == FH_SHL ? a << b : a >> b;
        if (opcode == FH_ASHR && b && (a >> 31)) value |= UINT32_MAX << (32 - b);
        break;
    case FH_LOGICAL_OR: value = a || b; break;
    case FH_LOGICAL_AND: value = a && b; break;
    case FH_EQ: value = a == b; break;
    case FH_NE: value = a != b; break;
    case FH_UGT: value = a > b; break;
    case FH_UGE: value = a >= b; break;
    case FH_ULT: value = a < b; break;
    case FH_ULE: value = a <= b; break;
    case FH_SGT: value = signed_order(a) > signed_order(b); break;
    case FH_SGE: value = signed_order(a) >= signed_order(b); break;
    case FH_SLT: value = signed_order(a) < signed_order(b); break;
    case FH_SLE: value = signed_order(a) <= signed_order(b); break;
    case FH_UMIN: value = a < b ? a : b; break;
    case FH_UMAX: value = a > b ? a : b; break;
    case FH_SMIN: value = signed_order(a) < signed_order(b) ? a : b; break;
    case FH_SMAX: value = signed_order(a) > signed_order(b) ? a : b; break;
    case FH_UCLAMP: case FH_SCLAMP: {
        const uint32_t sign = opcode == FH_SCLAMP ? UINT32_C(0x80000000) : 0;
        if ((b ^ sign) > (c ^ sign)) return 0;
        value = (a ^ sign) < (b ^ sign) ? b : (a ^ sign) > (c ^ sign) ? c : a;
        break;
    }
    case FH_OFFSET_ADD: case FH_OFFSET_MUL: {
        const uint64_t wide = opcode == FH_OFFSET_ADD ? (uint64_t)a + b : (uint64_t)a * b;
        if ((a >> 31) || wide > UINT32_MAX) return 0;
        value = (uint32_t)wide;
        break;
    }
    default: return 0;
    }
    *word = value;
    return 1;
}

static FhValue evaluate(Evaluator *, unsigned index, unsigned depth);

static FhValue operand(Evaluator *e, unsigned index, unsigned parent, unsigned depth) {
    return index < parent ? evaluate(e, index, depth + 1) : (FhValue){0};
}

static int apply_operands(Evaluator *e, unsigned index, unsigned depth, const FhNode *node, ValueList *values) {
    const unsigned op = node->opcode;
    const unsigned n = op <= FH_LOGICAL_NOT ? 1 : op == FH_UCLAMP || op == FH_SCLAMP ? 3 : 2;
    const FhValue a = operand(e, node->a, index, depth);
    const FhValue zero = {0, 1};
    const FhValue b = n >= 2 ? operand(e, node->b, index, depth) : zero;
    const FhValue c = n == 3 ? operand(e, node->c, index, depth) : zero;
    for (unsigned i = 0; i < a.count; ++i)
        for (unsigned j = 0; j < b.count; ++j)
            for (unsigned k = 0; k < c.count; ++k) {
                uint32_t word;
                if (!apply(op, word_at(e, a, i), word_at(e, b, j), word_at(e, c, k), &word) ||
                    !append(e, values, word)) return 0;
            }
    return values->count != 0;
}

static FhValue evaluate(Evaluator *e, unsigned index, unsigned depth) {
    if (depth > FH_MAX_DEPTH || index >= e->program->node_count || !e->remaining) return (FhValue){0};
    if (e->memo[index].count) return e->memo[index];
    --e->remaining;
    const FhNode *node = &e->program->nodes[index];
    if (node->opcode == FH_CONST)
        return e->memo[index] = (FhValue){((uint32_t)node->b << 16) | node->a, 1};

    ValueList values;
    values.count = 0;
    switch (node->opcode) {
    case FH_LOAD_UBO: case FH_LOAD_SSBO: {
        if (!e->read || node->original_set != 0) return (FhValue){0};
        const FhValue offsets = operand(e, node->a, index, depth);
        const unsigned kind = node->opcode == FH_LOAD_UBO ? FH_UBO : FH_SSBO;
        for (unsigned i = 0; i < offsets.count; ++i) {
            uint32_t word;
            if (!e->read(e->context, kind, node->original_set, node->b, word_at(e, offsets, i), &word) ||
                !append(e, &values, word)) return (FhValue){0};
        }
        break;
    }
    case FH_CHOICE:
        if (!node->b || (unsigned)node->a + node->b > e->program->choice_count) return (FhValue){0};
        for (unsigned i = 0; i < node->b; ++i) {
            const FhValue value = operand(e, e->program->choices[node->a + i], index, depth);
            if (!value.count || !append_values(e, &values, value)) return (FhValue){0};
        }
        break;
    case FH_SELECT: {
        const FhValue conditions = operand(e, node->a, index, depth);
        unsigned branches = 0;
        for (unsigned i = 0; i < conditions.count; ++i) branches |= 1u << !!word_at(e, conditions, i);
        for (unsigned i = 0; i < 2; ++i) {
            if (!(branches & (1u << i))) continue;
            const FhValue selected = operand(e, i ? node->b : node->c, index, depth);
            if (!selected.count || !append_values(e, &values, selected)) return (FhValue){0};
        }
        break;
    }
    default:
        if (node->opcode < FH_NEG || node->opcode > FH_OFFSET_MUL ||
            !apply_operands(e, index, depth, node, &values)) return (FhValue){0};
        break;
    }
    return e->memo[index] = remember(e, &values);
}

static int handle_compare(FhHandle a, FhHandle b) {
    if (a.kind != b.kind) return (int)a.kind - b.kind;
    if (a.original_set != b.original_set) return (int)a.original_set - b.original_set;
    if (a.original_binding != b.original_binding) return (int)a.original_binding - b.original_binding;
    return (int)a.pool_index - b.pool_index;
}

static int add_handle(FhResult *result, FhHandle handle) {
    unsigned i = 0;
    while (i < result->count && handle_compare(result->handles[i], handle) < 0) ++i;
    if (i < result->count && !handle_compare(result->handles[i], handle)) return 1;
    if (result->count == FH_MAX_VALUES) return 0;
    memmove(result->handles + i + 1, result->handles + i, (result->count - i) * sizeof handle);
    result->handles[i] = handle;
    ++result->count;
    return 1;
}

int fh_evaluate(const FhProgram *program, FhReadWord read, void *context, FhResult *result) {
    if (!result) return 0;
    result->count = 0;
    if (!program || !program->nodes || !program->uses || !program->node_count || !program->use_count ||
        program->node_count > FH_MAX_NODES || program->use_count > FH_MAX_USES ||
        (program->choice_count && !program->choices)) return 0;
    Evaluator evaluator;
    evaluator.program = program;
    evaluator.read = read;
    evaluator.context = context;
    evaluator.words = 0;
    evaluator.remaining = FH_WORK;
    memset(evaluator.memo, 0, program->node_count * sizeof evaluator.memo[0]);
    FhResult pending = {0};
    for (unsigned i = 0; i < program->use_count; ++i) {
        const FhUse *use = &program->uses[i];
        if (use->kind > FH_SAMPLER || use->original_set != 0 ||
            use->pool_size != (use->kind == FH_TEXTURE ? 32768 : 4096)) return 0;
        const FhValue value = evaluate(&evaluator, use->root, 1);
        if (!value.count) return 0;
        for (unsigned j = 0; j < value.count; ++j) {
            const uint32_t index = word_at(&evaluator, value, j);
            if (index >= use->pool_size || !add_handle(&pending,
                (FhHandle){use->original_binding, (uint16_t)index, use->kind, use->original_set})) return 0;
        }
    }
    *result = pending;
    return 1;
}

const FhProgram *fh_find_recipe(const FhRecipe *recipes, size_t count, const uint8_t cache_key[32],
                                const uint8_t translated_hash[32]) {
    if (!recipes || !cache_key || !translated_hash) return NULL;
    size_t first = 0;
    while (first < count) {
        const size_t i = first + (count - first) / 2;
        const int order = memcmp(cache_key, recipes[i].cache_key, 32);
        if (order < 0) count = i;
        else if (order > 0) first = i + 1;
        else return memcmp(translated_hash, recipes[i].translated_hash, 32) ? NULL : &recipes[i].program;
    }
    return NULL;
}
