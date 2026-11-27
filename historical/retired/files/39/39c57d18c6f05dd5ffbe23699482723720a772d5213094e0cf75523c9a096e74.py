from pathlib import Path
from hashlib import sha256
import json

HERE=Path(__file__).resolve().parent
ROOT=HERE.parent
PRODUCTION=ROOT/'lane/runtime'
PARENT=ROOT.parent/'resource-core-hybrid-finite-gpa-on-mirror'
BASE=PARENT/'baseline-56a6df9d/runtime'
OVER=PARENT/'inputs/runtime'
OUT=HERE/'fixture/runtime'
OUT.mkdir(parents=True,exist_ok=True)
pin=json.loads((PARENT/'input-manifest.json').read_text())['effective_source_inputs']

def actual(name):
    path=OVER/name if (OVER/name).is_file() else BASE/name
    data=path.read_bytes()
    assert sha256(data).hexdigest()==pin[f'runtime/{name}'],name
    return data.decode('utf8').replace('\r\n','\n')

def edit(text,key,new):
    assert text.count(key)==1,key
    return text.replace(key,new)

result={}
api=lambda body:body.encode('utf8')
def update(name,body):
    path=OUT/name
    path.write_bytes(api(body))
    result[f'runtime/{name}']=sha256(path.read_bytes()).hexdigest()

for name in ('gpa_writer_spv.h','gpa_long_writer_spv.h','probe.inc'):
    update('focused_gpa_probe.inc' if name=='probe.inc' else name, (HERE/name).read_text(encoding='utf-8-sig'))
probe=edit(actual('vk_exec_probe.c'),'int probe_vkexec(void) {','#include "focused_gpa_probe.inc"\n\nint probe_vkexec(void) {')
probe=edit(probe,'    uint64_t first = 0, last = 0;','''    if (rt_knob("PROBE_IMMUTABLE_GPA", "0")) {
        int bad = focused_gpa_test(b, guest);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;''')
update('vk_exec_probe.c',probe)
ex=edit(actual('vk_exec.c'),'    return ex->recorded - part_start;   // what the last part holds',
    '    extern int focused_gpa_finish_recording(int);\n    return focused_gpa_finish_recording(ex->recorded - part_start);')
update('vk_exec.c',ex)
draw=(PRODUCTION/'vk_exec_draw.c').read_text()
mark='    native_dispatch_issued(ex, OP_DISPATCH);\n    storage_images_written(ex, 1);'
draw=edit(draw,mark,mark+'\n    extern void focused_gpa_after_dispatch(void);\n    focused_gpa_after_dispatch();')
update('vk_exec_draw.c',draw)
(HERE/'manifest.json').write_text(json.dumps(result,indent=2)+'\n')
print(len(result),'fixture-only inputs')

