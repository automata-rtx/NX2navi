#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#define VK_POOL_TEX 12u
typedef uint64_t VkImage;
typedef struct { unsigned refs, retired; } VkTextureTableViewHold;
/* BASE_DIRECT */
/* PUBLISHED_DIRECT */

typedef struct {
    VkImage images[4 * VK_POOL_TEX];
    VkTextureTableViewHold *holds[4 * VK_POOL_TEX];
    TextureTableDirectViews published[VK_POOL_TEX];
    uint32_t kinds;
    uint32_t registration[VK_POOL_TEX];
} Table;
static VkTextureTableViewHold a, b;

static void install(Table *table, unsigned row, unsigned registration, int native, int retry,
                    const VkImage *images, VkTextureTableViewHold *const *holds) {
    int direct = native && !retry;
    TextureTableDirectViews selected = {0};
    for (uint32_t pending = table->kinds; pending; pending &= pending - 1) {
        const unsigned kind = (unsigned)__builtin_ctz(pending);
        const unsigned entry = kind * VK_POOL_TEX + row;
        VkTextureTableViewHold *old = table->holds[entry];
        if (direct) direct = texture_table_direct_view_append(&selected, images[kind], holds[kind]);
        if (old != holds[kind]) {
            if (holds[kind]) ++holds[kind]->refs;
            table->holds[entry] = holds[kind];
            if (old) {
                assert(old->refs);
                --old->refs;
            }
        }
        table->images[entry] = images[kind];
    }
    table->registration[row] = registration;
    table->published[row] = direct ? selected : (TextureTableDirectViews){0};
}

static TextureTableDirectViews observed(const Table *table, unsigned row) {
    if (!table->registration[row]) return (TextureTableDirectViews){0};
    TextureTableDirectViews found = table->published[row];
    if (!found.image) found = texture_table_direct_views(row, table->kinds, table->images, table->holds);
    return found;
}

static void check(const Table *table, unsigned row) {
    const BaselineDirectViews old = table->registration[row] ?
        baseline_direct_views(row, table->kinds, table->images, table->holds) : (BaselineDirectViews){0};
    const TextureTableDirectViews newer = observed(table, row);
    assert(old.image == newer.image && old.hold == newer.hold);
    assert(!newer.hold || newer.hold->refs);
}

int main(void) {
    Table t = {.kinds = 0xf};
    // Exhaust all typed arrays of default, unknown, one owner or mismatching owners.
    const unsigned values = 5;
    VkImage v[4];
    VkTextureTableViewHold *h[4];
    for (unsigned key = 0; key < values * values * values * values; ++key) {
        unsigned n = key;
        for (unsigned k = 0; k < 4; ++k) {
            switch (n % values) {
            case 0: v[k] = 0; h[k] = NULL; break;
            case 1: v[k] = 42; h[k] = NULL; break;
            case 2: v[k] = 42; h[k] = &a; break;
            case 3: v[k] = 42; h[k] = &b; break;
            default: v[k] = 43; h[k] = &b; break;
            }
            n /= values;
        }
        install(&t, 0, key + 1, 1, 0, v, h);
        check(&t, 0);
        install(&t, 1, key + 1, 1, 1, v, h);
        assert(!t.published[1].image);
        check(&t, 1);
    }

    // A pre-existing legacy row uses the original scan until it is installed.
    const VkImage unified[] = {42, 42, 42, 42};
    VkTextureTableViewHold *owners[] = {&a, &a, &a, &a};
    install(&t, 3, 1000, 0, 0, unified, owners);
    assert(!t.published[3].image);
    check(&t, 3);
    install(&t, 3, 1001, 1, 0, unified, owners);
    assert(t.published[3].hold == &a);
    a.retired = 1;  // a borrowed identity remains exact; the ordinary consumer still tests retirement
    check(&t, 3);
    const VkImage defaults[] = {0, 0, 0, 0};
    VkTextureTableViewHold *empty[4] = {0};
    for (unsigned j = 0; j < VK_POOL_TEX; ++j) install(&t, j, 0, 0, 0, defaults, empty);
    assert(!a.refs && !b.refs);
    for (unsigned j = 0; j < VK_POOL_TEX; ++j) check(&t, j);
    t.kinds = 5;
    install(&t, 3, 1002, 1, 0, unified, owners);
    assert(a.refs == 2);
    check(&t, 3);
    puts("Named custody differential passed mixed kinds, legacy fallback, retry and full replacement.");
    return 0;
}
