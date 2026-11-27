"""Connect the original required image retry to compatible, immediately idle shared owners."""

from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile


def edit(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f'Expected one source anchor: {old[:120]}')
    return source.replace(old, new, 1)


def replace_body(source, name, next_function, replacement):
    start = source.index(name)
    end = source.index(next_function, start)
    return source[:start] + replacement + source[end:]


def budget_api(source):
    ordinary = 'void resource_core_budget_service(int required, const RcAdmissionVector *peak, RcBudgetProgress *out);'
    return edit(source, ordinary, ordinary + '''
// Idle providers never wait for a renderer lock or queue, and use try-locks for their free lists.
// A hard allocation holding an original renderer recording can run only these providers.
RcAdmissionStatus resource_core_budget_register_idle_reclaimer(RcBudgetProducer, uint32_t domains,
                                                               RcBudgetReclaimFn, void *context);
void resource_core_budget_service_idle(const RcAdmissionVector *peak, RcBudgetProgress *out);

// Narrow a provider's reclaim work using an owned allocation's domain-specific ledger charge.
// This only chooses what to destroy. Readiness still comes from the allocator or a fresh physical sample.
static inline int resource_core_budget_reclaim_use(RcAdmissionVector *remaining, const RcAdmissionVector *cost) {
    int matches = 0;
    for (uint32_t domain = 0; domain < RC_ADMISSION_MAX_DOMAINS; ++domain) {
        uint64_t left = remaining->amount[domain], held = cost->amount[domain];
        if (!left || !held) continue;
        remaining->amount[domain] = held < left ? left - held : 0;
        matches = 1;
    }
    return matches;
}''')


def budget_impl(source):
    source = edit(source, '        int required_only;\n    } reclaimer', '        int required_only, idle;\n    } reclaimer')
    source = edit(source, 'uint32_t domains, int required_only,\n', 'uint32_t domains, int required_only, int idle,\n')
    source = edit(source, 'B.reclaimer[i].required_only == required_only ? RC_ADMISSION_OK : RC_ADMISSION_INVALID;',
        'B.reclaimer[i].required_only == required_only && B.reclaimer[i].idle == idle ?\n'
        '            RC_ADMISSION_OK : RC_ADMISSION_INVALID;')
    source = edit(source, '        B.reclaimer[i].required_only = required_only;',
        '        B.reclaimer[i].required_only = required_only;\n        B.reclaimer[i].idle = idle;')
    source = edit(source, 'return register_reclaimer(provider, domains, 0, reclaim, context);',
        'return register_reclaimer(provider, domains, 0, 0, reclaim, context);')
    source = edit(source, 'return register_reclaimer(provider, domains, 1, reclaim, context);\n}',
        '''return register_reclaimer(provider, domains, 1, 0, reclaim, context);
}

RcAdmissionStatus resource_core_budget_register_idle_reclaimer(RcBudgetProducer provider, uint32_t domains,
                                                               RcBudgetReclaimFn reclaim, void *context) {
    return register_reclaimer(provider, domains, 0, 1, reclaim, context);
}''')
    source = edit(source, 'void resource_core_budget_service(int required, const RcAdmissionVector *peak, RcBudgetProgress *out) {',
        'static void budget_service(int required, int idle_only, const RcAdmissionVector *peak, RcBudgetProgress *out) {')
    source = edit(source, '            (B.reclaimer[p].required_only && !required)) continue;',
        '            (B.reclaimer[p].required_only && !required) || (idle_only && !B.reclaimer[p].idle)) continue;')
    return edit(source, '\nvoid resource_core_budget_progress(void) {', '''
void resource_core_budget_service(int required, const RcAdmissionVector *peak, RcBudgetProgress *out) {
    budget_service(required, 0, peak, out);
}

void resource_core_budget_service_idle(const RcAdmissionVector *peak, RcBudgetProgress *out) {
    budget_service(1, 1, peak, out);
}

void resource_core_budget_progress(void) {''')


def scratch(source):
    source = replace_body(source, 'static unsigned scratch_reclaim(', 'static void scratch_register(', '''
static unsigned scratch_reclaim(void *context, const RcAdmissionVector *deficit) {
    (void)context;
    Chunk retired[SPARE_CHUNKS];
    unsigned n = 0;
    RcAdmissionVector remaining = {{0}};
    if (deficit) {
        remaining = *deficit;
        if (!plat_mutex_trylock(&spare_lock)) return RC_BUDGET_RECLAIM_BUSY;
    } else plat_mutex_lock(&spare_lock);
    for (int i = nspare_chunk; i > 0;) {
        --i;
        RcAdmissionVector cost;
        if (deficit && (resource_core_vma_allocation_cost(spare_chunk[i].alloc, &cost) != RC_ADMISSION_OK ||
                        !resource_core_budget_reclaim_use(&remaining, &cost))) continue;
        retired[n++] = spare_chunk[i];
        spare_chunk[i] = spare_chunk[--nspare_chunk];
    }
    plat_mutex_unlock(&spare_lock);
    for (unsigned i = 0; i < n; i++)
        resource_core_vma_destroy_buffer(vk_ctx()->vma, retired[i].buf, retired[i].alloc);
    return n ? RC_BUDGET_RECLAIM_DESTROYED : RC_BUDGET_RECLAIM_NONE;
}

'''.lstrip())
    source = edit(source, 'resource_core_budget_register_reclaimer(RC_BUDGET_BUFFER, domains, scratch_reclaim, NULL)',
        'resource_core_budget_register_idle_reclaimer(RC_BUDGET_BUFFER, domains, scratch_reclaim, NULL)')
    return edit(source, '''    const RcAdmissionVector all_scratch = {.amount = {[RC_BUDGET_RAM] = UINT64_MAX}};
    scratch_reclaim(NULL, &all_scratch);''', '    scratch_reclaim(NULL, NULL);')


def arena(source):
    source = replace_body(source, 'static unsigned arena_reclaim(', 'static void arena_register(', '''
static unsigned arena_reclaim(void *context, const RcAdmissionVector *deficit) {
    (void)context;
    RcAdmissionVector remaining = *deficit;
    Arena *retired[4];
    unsigned count = 0;
    if (!plat_mutex_trylock(&free_lock)) return RC_BUDGET_RECLAIM_BUSY;
    Arena **link = &free_arenas;
    while (*link && count < sizeof retired / sizeof *retired) {
        Arena *arena = *link;
        RcAdmissionVector cost;
        int useful = resource_core_vma_allocation_cost(arena->alloc, &cost) == RC_ADMISSION_OK &&
            resource_core_budget_reclaim_use(&remaining, &cost);
        if (resource_core_budget_ticket_cost(&arena->cpu_budget, &cost) == RC_ADMISSION_OK)
            useful |= resource_core_budget_reclaim_use(&remaining, &cost);
        if (useful) {
            *link = arena->next;
            retired[count++] = arena;
        } else link = &arena->next;
    }
    plat_mutex_unlock(&free_lock);
    for (unsigned i = 0; i < count; ++i) arena_destroy(retired[i]);
    return count ? RC_BUDGET_RECLAIM_DESTROYED : RC_BUDGET_RECLAIM_NONE;
}

'''.lstrip())
    return edit(source, 'resource_core_budget_register_reclaimer(RC_BUDGET_SNAPSHOT, domains, arena_reclaim, NULL)',
        'resource_core_budget_register_idle_reclaimer(RC_BUDGET_SNAPSHOT, domains, arena_reclaim, NULL)')


def image(source):
    source = edit(source, '''    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = required || refusal,
                            .dependency = refusal ? &refusal->dependency : NULL};''', '''    RcAdmissionVector peak = {{0}};
    RcVmaRequest request = {.producer = RC_BUDGET_TEXTURE, .required = required || refusal,
                            .dependency = refusal ? &refusal->dependency : NULL,
                            .refused_peak = required && !refusal ? &peak : NULL};''')
    source = edit(source, '''    uint64_t released = vk_mem_give_back();
    resource_core_budget_refresh();''', '''    const uint64_t released = vk_mem_give_back();
    resource_core_budget_refresh();
    RcBudgetProgress progress;
    // The original caller can hold a texture lock. Only providers with completed idle storage and no renderer
    // wait can run here. The allocation below still owns selection and rechecks the actual domain capacity.
    resource_core_budget_service_idle(&peak, &progress);
    if (progress.reclaim && rt_knob("REQUIRED_RECLAIM_TRACE", "0"))
        rt_log("resource-core required-image reclaim mask=%#x remaining=%#x result=%d admission=%d format=%u width=%u height=%u",
               progress.reclaim, progress.blocked_mask, result, admission, (unsigned)image->format,
               image->extent.width, image->extent.height);''')
    return source


def main(parent, out):
    proof = json.loads((parent / 'verified-build.json').read_bytes())
    archive = parent / 'source-overlay.zip'
    assert sha256(archive.read_bytes()).hexdigest() == proof['archive_sha256']
    effective = json.loads((parent / 'input-manifest.json').read_bytes())['effective_source_inputs']
    units = {'vk_texture_allocation.h': image, 'resource_core_budget.c': budget_impl,
             'resource_core_budget.h': budget_api, 'vk_exec_draw.c': scratch, 'vk_usnap.c': arena}
    records = {}
    (out / 'runtime').mkdir(parents=True, exist_ok=True)
    with ZipFile(archive) as source:
        for unit, transform in units.items():
            path = f'runtime/{unit}'
            data = source.read(path)
            assert sha256(data).hexdigest() == effective[path]
            converted = transform(data.decode()).encode()
            (out / path).write_bytes(converted)
            records[path] = {'parent': effective[path], 'candidate': sha256(converted).hexdigest()}
    manifest = out / 'composition-manifest.json'
    manifest.write_text(json.dumps({'parent_exe_sha256': proof['sha256'], 'files': records,
         'rebuild_units': ['resource_core_budget.c', 'vk_exec_draw.c', 'vk_texture.c', 'vk_usnap.c']}, indent=2) + '\n')
    print(manifest, sha256(manifest.read_bytes()).hexdigest())


if __name__ == '__main__':
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('parent', type=Path)
    parser.add_argument('out', type=Path)
    args = parser.parse_args()
    main(args.parent, args.out)
