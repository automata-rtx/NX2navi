// Immutable block-linear array sources. Observe at stripe granularity and retain each distinct stripe once.
enum { MATERIAL_LEVELS = 32 };
#define MATERIAL_SNAPSHOT_LIMIT (UINT64_C(32) << 20)
static uint64_t material_snapshot_bytes;
static uint64_t layer_snapshot_bytes, layer_snapshot_high_water;

typedef struct {
    TextureSourceSpan span;
    RcBudgetTicket budget;
    RcRegistrySource registration;
    RcRegistryObservation authority;
    uint32_t refs;
    uint16_t opaque_decodes;
    uint8_t opacity;
    uint8_t digest[32];
    uint8_t data[];
} TextureLayerStripe;

struct TextureLayerSource {
    RcBudgetTicket budget;
    uint64_t captured_bytes;
    uint32_t count, layers_per_stripe;
    TextureLayerStripe *stripes[];
};

typedef struct {
    uint32_t count, layers_per_stripe;
    uint64_t layer_size, size;
} TextureLayerPlan;

static int texture_layer_plan(const tex_t *t, TextureLayerPlan *plan) {
    const nvn_texdesc *d = &t->d;
    uint32_t layers = t->L.layers;
    if (d->target != NVN_TEXTURE_TARGET_2D_ARRAY || nvn_tex_is_linear(d) || d->samples > 1 ||
        layers < 2 || layers != d->depth || !d->width || !d->height || !d->levels ||
        d->levels > MATERIAL_LEVELS || !t->L.layer_size || t->L.layer_size > UINT64_MAX / layers ||
        t->L.size != t->L.layer_size * layers || (t->L.layer_size & 15))
        return 0;
    if (t->L.size <= MATERIAL_SNAPSHOT_LIMIT && layers <= TEXTURE_SOURCE_MAX_SPANS / d->levels) return 0;
    uint32_t per_stripe = 1 + (layers - 1) / TEXTURE_SOURCE_MAX_SPANS;
    if (t->L.layer_size > MATERIAL_SNAPSHOT_LIMIT / per_stripe) return 0;
    *plan = (TextureLayerPlan){1 + (layers - 1) / per_stripe, per_stripe, t->L.layer_size, t->L.size};
    return 1;
}

static TextureSourceSpan texture_layer_span(const TextureLayerPlan *plan, uint32_t index) {
    uint64_t stripe_bytes = plan->layer_size * plan->layers_per_stripe;
    uint64_t offset = stripe_bytes * index;
    uint64_t tail = plan->size - offset;
    return (TextureSourceSpan){offset, tail < stripe_bytes ? tail : stripe_bytes};
}

static uint64_t content_drop_providers(uint64_t wanted);

static void *texture_layer_alloc(size_t bytes, RcBudgetTicket *ticket) {
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = bytes;
    if (resource_core_budget_reserve(RC_BUDGET_SNAPSHOT, 1, &cost, ticket) != RC_ADMISSION_OK &&
        (!content_drop_providers(bytes) ||
         resource_core_budget_reserve(RC_BUDGET_SNAPSHOT, 1, &cost, ticket) != RC_ADMISSION_OK)) return NULL;
    void *data = malloc(bytes);
    if (!data) {
        resource_core_budget_cancel(ticket);
        return NULL;
    }
    if (!rc_admission_accounted(resource_core_budget_materialize(ticket, &cost)))
        rt_fatal("vk: array stripe admission settlement failed");
    material_snapshot_bytes += bytes;
    layer_snapshot_bytes += bytes;
    if (layer_snapshot_high_water < layer_snapshot_bytes) layer_snapshot_high_water = layer_snapshot_bytes;
    return data;
}

static uint64_t texture_layer_free(void *data, RcBudgetTicket *ticket, uint64_t bytes) {
    RcBudgetTicket saved = *ticket;
    assert(material_snapshot_bytes >= bytes && layer_snapshot_bytes >= bytes);
    material_snapshot_bytes -= bytes;
    layer_snapshot_bytes -= bytes;
    resource_core_budget_retire(&saved);
    free(data);
    resource_core_budget_destroyed(&saved);
    return bytes;
}

static uint64_t texture_layer_stripe_release(TextureLayerStripe *stripe) {
    if (!stripe) return 0;
    assert(stripe->refs);
    if (--stripe->refs) return 0;
    if (stripe->registration.id) rc_registry_source_release(rc_registry_runtime(), &stripe->registration);
    return texture_layer_free(stripe, &stripe->budget, sizeof *stripe + stripe->span.size);
}

static uint64_t texture_layer_source_free(TextureLayerSource *source) {
    if (!source) return 0;
    uint64_t freed = 0;
    for (uint32_t i = 0; i < source->count; i++) freed += texture_layer_stripe_release(source->stripes[i]);
    return freed + texture_layer_free(source, &source->budget,
        sizeof *source + source->count * sizeof *source->stripes);
}

static TextureLayerStripe *texture_layer_stripe_acquire(TextureLayerStripe *stripe) {
    if (stripe->refs == UINT32_MAX) rt_fatal("vk: array stripe reference limit");
    stripe->refs++;
    return stripe;
}
