from pathlib import Path
from hashlib import sha256
import json

root=Path('build')
prior=root/'resource-core-hybrid-player-table-delta'
source=prior/'integrated-inputs/8128648b3250330f'
out=root/'resource-core-hybrid-player-table-delta-flush'
inputs={p.relative_to(source/'lane').as_posix():p.read_bytes()
        for p in (source/'lane').rglob('*') if p.is_file()}

def edit(name, pairs):
    path='runtime/'+name
    text=(inputs[path].decode() if path in inputs else (prior/'inputs'/path).read_text())
    for old,new in pairs:
        assert text.count(old)==1,(name,old)
        text=text.replace(old,new)
    inputs[path]=text.encode()

edit('vk_fallback_report.h', [
    ('void vk_fallback_report_note(VkFallbackSite, uint64_t scene, uint64_t ordinal);',
     '''void vk_fallback_report_note(VkFallbackSite, uint64_t scene, uint64_t ordinal);
// Normal exits use this explicitly because plat_exit bypasses atexit.
void vk_fallback_report_flush(void);''')])
edit('vk_fallback_report.inc', [
    ('static PlatMutex fallback_report_lock = PLAT_MUTEX_INIT;',
     '''static PlatMutex fallback_report_lock = PLAT_MUTEX_INIT;
static PlatMutex fallback_snapshot_lock = PLAT_MUTEX_INIT;'''),
    ('static int fallback_report_started, fallback_writing;',
     'static int fallback_report_started, fallback_final_written;'),
    ('''    uint64_t totals[VK_FALLBACK_KIND_COUNT], overflow[VK_FALLBACK_KIND_COUNT], writer_gates[VK_WRITER_GATE_COUNT];
    plat_mutex_lock(&fallback_report_lock);''',
     '''    uint64_t totals[VK_FALLBACK_KIND_COUNT], overflow[VK_FALLBACK_KIND_COUNT], writer_gates[VK_WRITER_GATE_COUNT];
    // The exit snapshot must follow any periodic file replacement in progress.
    // Writers of events never take this lock.
    if (final) plat_mutex_lock(&fallback_snapshot_lock);
    else if (!plat_mutex_trylock(&fallback_snapshot_lock)) return;
    plat_mutex_lock(&fallback_report_lock);'''),
    ('''    if (fallback_writing || revision == fallback_written_revision || (!final && frame < fallback_next_frame)) {
        plat_mutex_unlock(&fallback_report_lock);
        return;
    }''',
     '''    if (final ? fallback_final_written && revision == fallback_written_revision :
        fallback_final_written || revision == fallback_written_revision || frame < fallback_next_frame) {
        plat_mutex_unlock(&fallback_report_lock);
        plat_mutex_unlock(&fallback_snapshot_lock);
        return;
    }'''),
    ('    fallback_writing = 1;\n',''),
    ('''        size_t used = (size_t)snprintf(text, sizeof text, "Renderer fallback report v2\\n"
            "Native-image unproven coverage reports successful reads of the original image. "
            "Their full extent has no definedness proof.\\n");''',
     '''        size_t used = (size_t)snprintf(text, sizeof text, "Renderer fallback report v2\\n"
            "snapshot=%s\\n"
            "Native-image unproven coverage reports successful reads of the original image. "
            "Their full extent has no definedness proof.\\n", final ? "final" : "periodic");'''),
    ('''    plat_mutex_lock(&fallback_report_lock);
    if (written) fallback_written_revision = revision;
    fallback_writing = 0;
    plat_mutex_unlock(&fallback_report_lock);
}

static void fallback_report_shutdown(void) {
    fallback_report_save(0, 1);
}

static void fallback_report_frame(uint64_t frame) {
    if (!fallback_report_enabled()) return;
    if (!fallback_report_started) {
        fallback_report_started = 1;
        atexit(fallback_report_shutdown);
    }
    fallback_report_save(frame, 0);
}''',
     '''    if (written) {
        fallback_written_revision = revision;
        fallback_final_written = final;
    }
    plat_mutex_unlock(&fallback_snapshot_lock);
}

void vk_fallback_report_flush(void) {
    if (__atomic_load_n(&fallback_report_started, __ATOMIC_RELAXED) ||
        __atomic_load_n(&fallback_revision, __ATOMIC_RELAXED))
        fallback_report_save(0, 1);
}

static void fallback_report_frame(uint64_t frame) {
    if (!fallback_report_enabled()) return;
    if (!__atomic_exchange_n(&fallback_report_started, 1, __ATOMIC_RELAXED))
        atexit(vk_fallback_report_flush);
    fallback_report_save(frame, 0);
}''')])
edit('vk_pipeline.c', [
    ('#include "vk_native_output.h"', '''#include "vk_native_output.h"
#include "vk_fallback_report.h"'''),
    ('''void vk_pipeline_save_exit(void) {
    save_with(SAVE_WAIT_MS, 1);
}''',
     '''void vk_pipeline_save_exit(void) {
    save_with(SAVE_WAIT_MS, 1);
    vk_fallback_report_flush();
}''')])

hashes={name:sha256(data).hexdigest() for name,data in inputs.items()}
key=sha256(json.dumps(hashes,sort_keys=True).encode()).hexdigest()[:16]
lane=out/'integrated-inputs'/key
(lane/'lane/runtime').mkdir(parents=True,exist_ok=True)
for name,data in inputs.items(): (lane/'lane'/name).write_bytes(data)
lane_meta=json.loads((source/'lane.json').read_text())
lane_meta['files']=list(inputs)
(lane/'lane.json').write_text(json.dumps(lane_meta)+'\n')
composition=json.loads((source/'composition.json').read_text())
composition['effective_lane_sha256']=hashes
(lane/'composition.json').write_text(json.dumps(composition)+'\n')
builder=(prior/'build_candidate.py').read_text()
old="OPTIONAL_UNITS = {'vk_texture.c', 'vk_exec_xfer.c', 'perf.c'}"
assert builder.count(old)==1
(out/'build_candidate.py').write_text(builder.replace(old,old[:-1]+", 'vk_pipeline.c'}"))
print(lane)
