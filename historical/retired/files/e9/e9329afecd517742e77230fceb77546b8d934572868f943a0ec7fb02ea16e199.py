from pathlib import Path
d=Path('build/private-buffer-source')
p=d/'runtime/vk_exec_draw.c'
s=p.read_text()
a='''    const GraphicsVertices *primary = draw && draw->activated && !draw->compatibility && MQ.fence == ex->fence
        ? &draw->vertices : NULL;'''
b='''    const GraphicsVertices *primary = draw && draw->activated && !draw->compatibility && MQ.fence == ex->fence &&
        !rc_registry_position_compare(draw->read_position, vk_exec_resource_position()) ? &draw->vertices : NULL;'''
assert s.count(a)==1
s=s.replace(a,b)
a='''        if (captured && (primary->exact & bit) && captured->input.address == range->address &&
            captured->input.size == range->size) {'''
b='''        if (captured && (primary->exact & bit)) {'''
assert s.count(a)==1
p.write_text(s.replace(a,b))

