from pathlib import Path
import difflib,hashlib
root=Path.cwd()
stage=root/'build/image-foreign-census'
before_file=root/'build/diagnostic-next7-scoped-texture-proof/archived-input/runtime/resource_core_registry.c'
archive=before_file.read_text()
live=(root/'runtime/resource_core_registry.c').read_text()
def part(text,start,end):
    at=text.index(start)
    return text[at:text.index(end,at+len(start))]
def insert_after(text,mark,addition):
    assert text.count(mark)==1,mark
    return text.replace(mark,mark+addition)
after=insert_after(archive,'} ImageProducer;\n',part(live,'typedef struct { uint64_t begin, end; } ForeignSpan;','typedef struct {\n    Interval interval;\n    uint64_t id, submission'))
after=insert_after(after,'    uint64_t image_address, image_mapping;\n','    ForeignCoverage *foreign_coverage;\n    uint64_t foreign_address;\n')
after=insert_after(after,'    uint32_t source_span_count;\n    uint64_t clock,','PLACEHOLDER')
after=after.replace('    uint64_t clock,PLACEHOLDER','    uint32_t foreign_span_count;\n    uint64_t clock,')
start='typedef int (*IntervalVisit)(RcRegistry *, uint32_t, void *);'
end='static void diagnostic_sample('
after=after.replace(part(after,start,end),part(live,start,end))
anchor='RcRegistry *rc_registry_create('
after=after.replace(anchor,part(live,'static ForeignCoverage *foreign_coverage_alloc(',anchor)+anchor,1)
a=part(after,'void rc_registry_destroy(', '#ifndef RC_REGISTRY_SINGLE_THREADED')
after=after.replace(a,part(live,'void rc_registry_destroy(', '#ifndef RC_REGISTRY_SINGLE_THREADED'))
after=after.replace('    free(r->gpu_captures); free(r->gpu_visibility);\n','')
a=part(after,'static void free_writer(', 'static int kind_valid(')
after=after.replace(a,insert_after(a,'    image_positions_clear(r, w);\n','    foreign_coverage_release(r, w->foreign_coverage);\n'))
a='    if (g->merge && (g->merge->kinds != w->kinds || g->merge->unordered != w->unordered)) return 0;'
assert after.count(a)==1
after=after.replace(a,a.replace('(g->merge->kinds','(w->foreign_coverage || g->merge->kinds'))
needle='        w->unordered = !w->submission;\n'
after=insert_after(after,needle,part(live,'        if (w->foreign_coverage) {','        // Remove before changing bounds.'))
after=insert_after(after,'    original.guard = 0; original.guard_next = original.guard_prev = 0;\n',
                   '    original.foreign_coverage = NULL;\n    original.foreign_address = 0;\n')
middle=part(live,'static uint64_t readback_foreign_spans(', 'static RcRegistryResult complete_extents_locked(')
middle=middle.replace(part(middle,'static void readback_visibility(', 'RcRegistryResult rc_registry_image_hold_readback('),'')
middle=middle.replace('            readback_visibility(r, target->interval, visible, visible_count, w->visibility_position);\n','')
after=after.replace(part(after,'static uint64_t readback_gaps(', 'static RcRegistryResult complete_extents_locked('),middle)
middle=part(live,'static uint32_t foreign_subtract(', 'RcRegistryResult rc_registry_reconcile_cpu(')
middle=middle.replace(part(middle,'static void reconcile_visibility(', 'static RcRegistryResult reconcile_locked('),'')
middle=middle.replace('    if (r->active_gpu_captures) for (uint32_t j = 0; j < g.count; j++)\n        reconcile_visibility(r, &r->writers[r->scratch[j]], range);\n','')
middle=middle.replace('                .visibility_position = w->visibility_position,\n','')
after=after.replace(part(after,'static RcRegistryResult reconcile_locked(', 'RcRegistryResult rc_registry_reconcile_cpu('),middle)
patch=stage/'9324ac86-compact-readback.patch'
patch.write_bytes(''.join(difflib.unified_diff(archive.splitlines(True),after.splitlines(True),
      fromfile='a/runtime/resource_core_registry.c', tofile='b/runtime/resource_core_registry.c')).encode())
new=stage/'compact-9324.c'
new.write_bytes(after.encode())
fixture=(root/'tests/resource_core_multibacking_check.c').read_text()
(stage/'compact-9324-check.c').write_text(fixture.replace('../runtime/resource_core_registry.c',new.name))
for p in (before_file,patch,new):print(p,hashlib.sha256(p.read_bytes()).hexdigest())
