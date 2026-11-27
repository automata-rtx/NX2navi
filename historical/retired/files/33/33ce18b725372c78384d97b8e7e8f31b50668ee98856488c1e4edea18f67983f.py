from pathlib import Path
import difflib
import hashlib
import json

work = Path(__file__).resolve().parent
root = work.parents[1]
archive = Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/diagnostic-next7-current-alias-attribution/archived-input')
out = work / 'alias-fate'
paths = ('runtime/resource_core_registry.c','runtime/resource_core_registry.h','runtime/resource_command_effects.c')
base = {p: (archive/p).read_text(encoding='utf-8') for p in paths}
edit = base.copy()
live = {p: (root/p).read_text(encoding='utf-8') for p in paths}


def block(text, start, end):
    at = text.index(start)
    return text[at:text.index(end, at)]


def replace(path, old, new):
    assert edit[path].count(old) == 1, (path, old[:100])
    edit[path] = edit[path].replace(old,new,1)


reg, api, effects = paths
start = 'static void native_projection_cancel(RcRegistry *r,'
end = 'static int native_projection_cancel_unconfirmed('
replace(reg, block(base[reg],start,end), block(live[reg],'static void native_projection_drop(',end))
replace(reg, 'if (p->image.image) native_projection_cancel(', 'if (p->image.image) native_projection_drop(')
start = 'static ImageProducer *image_producer_affecting_projection('
end = 'void rc_registry_image_producer_invalidate('
replace(reg, end, block(live[reg],start,end) + end)
start = '// An image that carries projected coverage was recorded.'
end = '// A recording adapter discovered'
replace(api, end, block(live[api],start,end) + end)

start = '        if(c->shared) {\n            if(!c->position_resolved)'
end = '        if (c->ticket.id && !c->descriptor.mapping) {'
replace(effects,block(base[effects],start,end),block(live[effects],start,end))
start = 'static int claim_needs_completion('
end = 'void resource_effects_report('
replace(effects,block(base[effects],start,end),block(live[effects],start,end))

hashes={}
for p in paths:
    target = out/p
    target.parent.mkdir(exist_ok=True,parents=True)
    target.write_text(edit[p],encoding='utf-8',newline='\n')
    hashes[p]=[hashlib.sha256((archive/p).read_bytes()).hexdigest(),hashlib.sha256(target.read_bytes()).hexdigest()]
(out/'reviewed.patch').write_text(''.join(''.join(difflib.unified_diff(base[p].splitlines(keepends=True),
    edit[p].splitlines(keepends=True),'a/'+p,'b/'+p)) for p in paths), encoding='utf-8',newline='\n')
hashes['patch']=hashlib.sha256((out/'reviewed.patch').read_bytes()).hexdigest()
(out/'hashes.json').write_text(json.dumps(hashes,indent=2)+'\n',encoding='utf-8')
print(json.dumps(hashes,indent=2))
