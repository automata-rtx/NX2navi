// The equality signature and the descriptor consume the same original selector observation.
// This carries the selector value, without granting CPU visibility for the raw compatibility read.
static BufferPointerRead original_buffer_pointer(const VkExec *ex, int stage, const GfxShaderRes *res) {
    EffectDeclaration *effect = effect_current;
    const int memo = effect && effect->position.scene == ex->fence && effect->program == ex->prog &&
        !ex->dc->mo_ovr_on && !ex->dc->sf_mvprev;
    if (memo)
        for (uint32_t i = 0; i < effect->buffer_pointer_count; ++i) {
            const BufferPointerMemo *entry = &effect->buffer_pointers[i];
            if (entry->key.st == stage && entry->key.res == res) return entry->read;
        }
    int retain = memo;
    if (retain && effect->buffer_pointer_count == effect->buffer_pointer_capacity) {
        uint32_t cap = effect->buffer_pointer_capacity ? effect->buffer_pointer_capacity * 2 : 8;
        if (cap > MAX_BINDINGS) cap = MAX_BINDINGS;
        void *next = cap > effect->buffer_pointer_capacity ? realloc(effect->buffer_pointers, cap * sizeof *effect->buffer_pointers) : NULL;
        if (next) {
            effect->buffer_pointers = next;
            effect->buffer_pointer_capacity = cap;
        } else retain = 0;
    }
    const BufferPointerRead read = res->ptr ?
        storage_pointer_read(ex, stage, res, retain) : uniform_pointer_read(ex, stage, res, retain);
    if (retain)
        effect->buffer_pointers[effect->buffer_pointer_count++] = (BufferPointerMemo){.key = {stage, res}, .read = read};
    return read;
}

