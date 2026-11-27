
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
enum { POOL_INDEX_STORAGE=3 };
typedef struct { uint64_t buffer, offset; void *alloc; } Native;
typedef struct PoolIndexInput {
    unsigned kind;
    void *native;
    Native span;
    struct { uint64_t range; } descriptor;
    struct PoolIndexInput *source;
} PoolIndexInput;
typedef struct { PoolIndexInput values[16];uint32_t count; } PoolIndexInputs;
static PoolIndexInput *pool_index_storage_alias(PoolIndexInputs *inputs, const PoolIndexInput *input) {
    for (uint32_t i = 0; i < inputs->count; i++) {
        PoolIndexInput *bound = &inputs->values[i];
        if (bound->kind == POOL_INDEX_STORAGE && bound->native &&
            bound->span.buffer == input->span.buffer && bound->span.alloc == input->span.alloc &&
            bound->span.offset == input->span.offset && bound->descriptor.range == input->descriptor.range)
            return bound->source ? bound->source : bound;
    }
    return NULL;
}
int main(void) {
    PoolIndexInputs inputs={0};
    PoolIndexInput a={POOL_INDEX_STORAGE,(void*)1,{2,32,(void*)3},{0x580020},0};
    PoolIndexInput b=a;
    assert(!pool_index_storage_alias(&inputs,&b));
    inputs.values[inputs.count++]=a;
    b.native=(void*)9; // Each logical binding keeps its own mapping receipt.
    assert(pool_index_storage_alias(&inputs,&b)==&inputs.values[0]);
    b.span.buffer++;assert(!pool_index_storage_alias(&inputs,&b));b.span.buffer--;
    b.span.offset++;assert(!pool_index_storage_alias(&inputs,&b));b.span.offset--;
    b.descriptor.range--;assert(!pool_index_storage_alias(&inputs,&b));b.descriptor.range++;
    b.span.alloc=(void*)4;assert(!pool_index_storage_alias(&inputs,&b));b.span.alloc=(void*)3;
    b.source=&inputs.values[0];inputs.values[inputs.count++]=b;
    inputs.values[0].descriptor.range--;
    assert(pool_index_storage_alias(&inputs,&b)==&inputs.values[0]);
    puts("finite input physical alias: common immutable descriptor only for equal buffer, allocation, offset and range");
}
