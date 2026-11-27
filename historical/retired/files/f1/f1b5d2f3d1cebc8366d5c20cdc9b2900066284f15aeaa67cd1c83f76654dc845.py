"""Use shared Vulkan admission for optional named-table allocations."""
import argparse
from hashlib import sha256
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent


def replace(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)


def texture(text):
    text = replace(text, 'static _Thread_local int named_table_preparing;', '''static _Thread_local int named_table_preparing;
typedef struct {
    uint64_t deadline;
    int cold, yielded, same_refusal, held_capacity;
    RcAdmissionStatus pressure;
} NamedTextureWork;
static _Thread_local NamedTextureWork *named_texture_work;''')
    text = replace(text, '''        origin_made(e);
        perf_count(PERF_CNT_TEX_NEW);''', '''        if (named_texture_work) named_texture_work->cold = 1;
        origin_made(e);
        perf_count(PERF_CNT_TEX_NEW);''')
    return replace(text, '''        else if (create_budget < 0) e = entry_of(&s->t);''', '''        else if (named_texture_work) {
            if (slot_storage_readable(s)) {
                uint64_t deadline = named_texture_work->deadline;
                if (named_texture_work->same_refusal) named_texture_work->held_capacity = 1;
                else if (deadline && kern_now_ns() >= deadline && !(s->cwant && want_take()))
                    named_texture_work->yielded = 1;
                else e = entry_of(&s->t);
            }
        } else if (create_budget < 0) e = entry_of(&s->t);''')


def allocation(text):
    return replace(text, '''    if (result == VK_SUCCESS || !texture_allocation_capacity_failure(result, admission)) return result;''',
        '''    if (named_texture_work && !required && result != VK_SUCCESS &&
        (admission == RC_ADMISSION_REFUSED || admission == RC_ADMISSION_NO_RECORDS))
        named_texture_work->pressure = admission;
    if (result == VK_SUCCESS || !texture_allocation_capacity_failure(result, admission)) return result;''')


def table_header(text):
    text = replace(text, '    uint32_t format, target;', '    uint32_t format, target, admission;')
    text = replace(text, '    VK_TEXTURE_TABLE_NO_HOLD, VK_TEXTURE_TABLE_WAIT_TURN, VK_TEXTURE_TABLE_UPLOAD_RETRY,',
        '    VK_TEXTURE_TABLE_NO_HOLD, VK_TEXTURE_TABLE_WAIT_TURN, VK_TEXTURE_TABLE_UPLOAD_RETRY, VK_TEXTURE_TABLE_CAPACITY,')
    return replace(text, 'uint32_t cell, int *creation_budget,',
        'uint32_t cell, uint64_t creation_deadline, uint64_t refused_registration,')


def sample(text):
    text = replace(text, 'uint32_t cell, int *creation_budget,',
        'uint32_t cell, uint64_t creation_deadline, uint64_t refused_registration,')
    text = replace(text, '''    int has_view, saved_pool = pool_ctx, saved_budget = create_budget, saved_deferred = create_deferred;
    int saved_lookup = in_lookup, saved_held = resolve_held, saved_preparing = named_table_preparing;
    create_deferred = 0;
    int before = *creation_budget;
    create_budget = before;''', '''    int has_view, saved_pool = pool_ctx;
    int saved_lookup = in_lookup, saved_held = resolve_held, saved_preparing = named_table_preparing;
    NamedTextureWork *saved_work = named_texture_work;
    NamedTextureWork work = {.deadline = creation_deadline, .pressure = RC_ADMISSION_OK,
        .same_refusal = refused_registration == selected->handle.id};
    named_texture_work = &work;''')
    text = replace(text, '''    *creation_budget = create_budget;
    out->cold = create_budget != before;
    int optional = create_deferred, held = resolve_held;
    named_table_preparing = saved_preparing;
    resolve_held = saved_held;
    pool_ctx = saved_pool;
    create_budget = saved_budget;
    create_deferred = saved_deferred;''', '''    out->cold = (uint8_t)work.cold;
    out->admission = work.pressure;
    int held = resolve_held;
    named_texture_work = saved_work;
    named_table_preparing = saved_preparing;
    resolve_held = saved_held;
    pool_ctx = saved_pool;''')
    return replace(text, '''        out->outcome = optional ? VK_TEXTURE_TABLE_BUDGET : held ? VK_TEXTURE_TABLE_DISUSED :''',
        '''        out->outcome = work.pressure != RC_ADMISSION_OK || work.held_capacity ? VK_TEXTURE_TABLE_CAPACITY :
            work.yielded ? VK_TEXTURE_TABLE_BUDGET : held ? VK_TEXTURE_TABLE_DISUSED :''')


def draw_table(text):
    text = replace(text, '    int creation_budget;\n    uint8_t spent;', '    uint64_t creation_deadline;')
    text = replace(text, '    if (selected_cell == -2) selected_cell = rt_knob("TEXTURE_TABLE_TRACE_CELL", "-1");',
        '''    if (selected_cell == -2) {
        const char *setting = cfg_get("NX2NAVI_TEXTURE_TABLE_TRACE_CELL");
        char *end = NULL;
        long cell = setting ? strtol(setting, &end, 10) : -1;
        selected_cell = end && end != setting && !*end && cell >= 0 && cell < VK_POOL_TEX ? (int)cell : -1;
    }''')
    text = replace(text, '    if (!sample->registration || (!selected && reason == VK_TEXTURE_TABLE_MATERIAL)) return;',
        '''    if (!sample->registration || (!selected && reason == VK_TEXTURE_TABLE_MATERIAL) ||
        (reason == VK_TEXTURE_TABLE_CAPACITY && !sample->admission)) return;''')
    text = replace(text, '''    static unsigned reports[VK_TEXTURE_TABLE_UPLOAD_RETRY + 1];
    static unsigned selected_reports[VK_TEXTURE_TABLE_UPLOAD_RETRY + 1];''',
        '''    static unsigned reports[VK_TEXTURE_TABLE_CAPACITY + 1];
    static unsigned selected_reports[VK_TEXTURE_TABLE_CAPACITY + 1];''')
    text = replace(text, '''        "material", "unregistered", "unsupported", "unmapped", "disused", "creation-budget",
        "native-missing", "view-creation", "incompatible-kind", "custody", "worker-turn", "upload-retry",''',
        '''        "material", "unregistered", "unsupported", "unmapped", "disused", "work-window",
        "native-missing", "view-creation", "incompatible-kind", "custody", "worker-turn", "upload-retry", "shared-capacity",''')
    text = replace(text, 'frame=%llu domain=%s mapping=%llu",', 'frame=%llu domain=%s mapping=%llu admission=%u",')
    text = replace(text, 'sample->gpu ? "gpu" : "host", (unsigned long long)sample->chosen_mapping);',
        'sample->gpu ? "gpu" : "host", (unsigned long long)sample->chosen_mapping, sample->admission);')
    text = replace(text, 'int *creation_budget) {', 'uint64_t creation_deadline, uint64_t refused_registration) {')
    text = replace(text, 'cell->id, creation_budget, &sample);', 'cell->id, creation_deadline, refused_registration, &sample);')
    text = replace(text, '    if (sample.outcome == VK_TEXTURE_TABLE_BUDGET || sample.outcome == VK_TEXTURE_TABLE_NATIVE_MISSING ||',
        '    if (sample.outcome == VK_TEXTURE_TABLE_BUDGET || sample.outcome == VK_TEXTURE_TABLE_CAPACITY ||\n'
        '            sample.outcome == VK_TEXTURE_TABLE_NATIVE_MISSING ||')
    text = replace(text, '''        int status = named_table_resolve(r->cut, ex, r->kinds, cell, &r->creation_budget);''',
        '''        // A dependency can expose a prepared image or a newer registration before the next frame.
        // Revalidating the unchanged refused registration cannot open another allocation attempt.
        uint64_t refused = !r->full && named_table.sampled_retry_frame == r->frame &&
            named_table.retry[cell->id] == VK_TEXTURE_TABLE_CAPACITY ? named_table.registrations[cell->id] : 0;
        int status = named_table_resolve(r->cut, ex, r->kinds, cell, r->creation_deadline, refused);''')
    text = replace(text, '''    r->spent = limit && PL.frame_ns >= limit;
    r->creation_budget = r->spent ? 0 : pool_create_budget();''', '''    if (limit) {
        uint64_t now = kern_now_ns();
        r->creation_deadline = now + (PL.frame_ns < limit ? limit - PL.frame_ns : 0);
    }''')
    return replace(text, '''    if (!later_frame && !r->creation_budget) return;''',
        '''    if (!later_frame && (!named_table.backlog ||
            (r->creation_deadline && kern_now_ns() >= r->creation_deadline))) return;''')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('parent_runtime', type=Path)
    parser.add_argument('--output', type=Path, default=HERE / 'lane')
    args = parser.parse_args()
    runtime = args.output / 'runtime'
    runtime.mkdir(parents=True, exist_ok=True)
    edits = {'vk_texture.c': texture, 'vk_texture_allocation.h': allocation, 'vk_texture_table.h': table_header,
             'texture_table_sample.inc': sample, 'texture_table_draw.inc': draw_table}
    files = {}
    for name, edit in edits.items():
        before = (args.parent_runtime / name).read_bytes()
        after = edit(before.decode('utf-8')).encode('utf-8')
        (runtime / name).write_bytes(after)
        files[f'runtime/{name}'] = {'parent': sha256(before).hexdigest(), 'candidate': sha256(after).hexdigest()}
    (args.output / 'composition-manifest.json').write_text(json.dumps({'files': files,
        'rebuild_units': ['vk_exec_draw.c', 'vk_texture.c']}, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
