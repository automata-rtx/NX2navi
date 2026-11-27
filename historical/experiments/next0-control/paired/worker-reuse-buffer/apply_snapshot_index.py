"""Build the optional immutable UBO capture index against the pinned WIP27 source."""

import hashlib
from pathlib import Path


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[2]
PINNED = MATCH / 'ordered-successor/source/runtime/vk_usnap.c'


DIRECTORY = '''// Owner builds this after freezing the region array and before starting replay workers.
// Directory entries hold region indices, never pointers or current-epoch permissions.
enum { SNAP_PAGE_SHIFT = 12, SNAP_PAGE_INDEX_BITS = 9, SNAP_PAGE_INDEX_SIZE = 1 << SNAP_PAGE_INDEX_BITS };
static struct {
    uint64_t capture;
    uint32_t first, last;
} snapshot_page_index[SNAP_PAGE_INDEX_SIZE];

static unsigned snapshot_page_slot(uint64_t address) {
    return (unsigned)((address >> SNAP_PAGE_SHIFT) * UINT64_C(0x9e3779b97f4a7c15) >> (64 - SNAP_PAGE_INDEX_BITS));
}

static void snapshot_page_add(uint64_t address, uint32_t region) {
    const unsigned slot = snapshot_page_slot(address);
    typeof(snapshot_page_index[0]) *entry = &snapshot_page_index[slot];
    if (entry->capture != U.capture) {
        *entry = (typeof(*entry)){U.capture, region, region};
    } else {
        // A colliding page can only displace candidates. Lookup must still prove containment.
        entry->last = region;
    }
}

static void snapshot_index_build(void) {
    // Tiny captures normally hit the last-region hint, and building a directory would cost more.
    U.indexed = 0;
    if (!U.on || U.nreg < 64) return;
    static int enabled = -1;
    if (enabled < 0) enabled = rt_knob("UBO_CAPTURE_INDEX", "0") != 0;
    if (!enabled) return;
    for (int i = 0; i < U.nreg; ++i) {
        const Reg *r = &U.reg[i];
        snapshot_page_add(r->lo, (uint32_t)i);
        if (r->lo >> SNAP_PAGE_SHIFT != (r->hi - 1) >> SNAP_PAGE_SHIFT)
            snapshot_page_add(r->hi - 1, (uint32_t)i);
    }
    U.indexed = 1;
}

static uint32_t indexed_region(uint64_t address) {
    if (U.indexed) {
        const typeof(snapshot_page_index[0]) *entry = &snapshot_page_index[snapshot_page_slot(address)];
        if (entry->capture == U.capture) {
            if (hint_contains(entry->first, address)) return entry->first;
            if (entry->last != entry->first && hint_contains(entry->last, address)) return entry->last;
        }
    }
    return (uint32_t)first_above(address);
}

'''


def once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f'Expected one source anchor {old!r}')
    return source.replace(old, new, 1)


def variant(source):
    source = once(source, '    int on;                     // this submission has a snapshot\n',
                  '    int on;                     // this submission has a snapshot\n'
                  '    int indexed;                // current immutable region directory was published\n')
    source = once(source, 'void vk_usnap_begin(const uint64_t *handles, int n, uint64_t fence) {',
                  'static void snapshot_index_build(void);\n\nvoid vk_usnap_begin(const uint64_t *handles, int n, uint64_t fence) {')
    source = once(source, '        RP_VALUE(RPK_OUTCOME, RPO_ADOPTED);\n        return;',
                  '        RP_VALUE(RPK_OUTCOME, RPO_ADOPTED);\n        snapshot_index_build();\n        return;')
    source = once(source, '    U.on = 1;\n    U.subs++, U.regions += (uint64_t)U.nreg, U.bytes += total,',
                  '    U.on = 1;\n    snapshot_index_build();\n    U.subs++, U.regions += (uint64_t)U.nreg, U.bytes += total,')
    source = once(source, 'static _Thread_local uint32_t snapshot_region_hint;',
                  DIRECTORY + 'static _Thread_local uint32_t snapshot_region_hint;')
    return once(source, 'hint_contains(snapshot_region_hint, addr) ? snapshot_region_hint : (uint32_t)first_above(addr);',
                'hint_contains(snapshot_region_hint, addr) ? snapshot_region_hint : indexed_region(addr);')


def generate():
    original = PINNED.read_bytes()
    source = variant(original.decode('utf-8').replace('\r\n', '\n'))
    target = HERE / 'page-index-experiment/source/runtime/vk_usnap.c'
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(source, encoding='utf-8', newline='\n')
    return hashlib.sha256(original).hexdigest(), target


if __name__ == '__main__':
    print(*generate())
