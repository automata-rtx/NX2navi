import difflib
from pathlib import Path
stage=Path('build/private-gpa-definite')
patch=[]
def edit(name, changes):
    source=Path(name).read_bytes()
    before=source.decode().replace('\r\n','\n')
    after=before
    for old,new in changes:
        assert after.count(old)==1,(name,old,after.count(old))
        after=after.replace(old,new,1)
    data=(after.replace('\n','\r\n') if b'\r\n' in source else after).encode()
    (stage/'edit'/name).write_bytes(data)
    patch.extend(difflib.unified_diff(source.decode().splitlines(True),data.decode().splitlines(True),'a/'+name,'b/'+name))
edit('runtime/resource_core_effects.h',[
('typedef enum { RC_EFFECT_GPA, RC_EFFECT_SSBO, RC_EFFECT_SSBO_WHOLE } RcEffectKind;',
'''typedef enum { RC_EFFECT_GPA, RC_EFFECT_SSBO, RC_EFFECT_SSBO_WHOLE, RC_EFFECT_GPA_TWIN } RcEffectKind;'''),
('int rc_effect_has_definite_store_plan(const RcEffectProgram *program);',
'''int rc_effect_has_definite_store_plan(const RcEffectProgram *program);
// Every guest-visible store is an ordered primary/twin GPA pair with the same address and value SSA inputs.
int rc_effect_has_mirrored_gpa_store_plan(const RcEffectProgram *program);'''),
('''// These guest offsets still need checked descriptor bounds or a real GPA projection before use as produced bytes.''',
'''// RC_EFFECT_GPA names the primary route and RC_EFFECT_GPA_TWIN the conditional twin route in
// these results. The caller must prove the applicable route on the actual table. Both remain
// RC_EFFECT_GPA in the may-write query. All guest offsets still need checked descriptor bounds
// or a real GPA projection before use as produced bytes.'''),
])
edit('runtime/resource_core_effects.c',[('p->id_block[d[2]], 0};','p->id_block[d[2]], 0, 0, 0};'),
('''  uint32_t original;
} Effect;''','''  uint32_t original, store_value;
  int gpa_twin;
} Effect;'''),
('''static int gpa_pointer(RcEffectProgram *p, uint32_t id, uint32_t *low,
                       uint32_t *high, uint32_t *table) {''','''static int gpa_pointer(RcEffectProgram *p, uint32_t id, uint32_t *low,
                       uint32_t *high, uint32_t *table, int *uses_twin) {'''),
('''  if (!binary_const(p, mapped, 171, 0, &mr) || mr != record)
    return 0;
  return 1;''','''  if (!binary_const(p, mapped, 171, 0, &mr) || mr != record)
    return 0;
  *uses_twin = (int)twin;
  return 1;'''),
('if (!gpa_pointer(p, ptr, &low, &high, &table))','if (!gpa_pointer(p, ptr, &low, &high, &table, &e.gpa_twin))'),
('''  int supported, building, definite_stores;''','''  int supported, building, definite_stores, mirrored_gpa_stores;'''),
('''    Effect e = {.bytes = bytes, .original = p->neffect};''',
'''    Effect e = {.bytes = bytes, .original = p->neffect, .store_value = op == 62 ? d[2] : 0};'''),
('''  if (!compact(p))
    goto bad;
  if (RC_EFFECT_RECIPES)''','''  if (p->definite_stores && p->neffect && !(p->neffect & 1)) {
    p->mirrored_gpa_stores = 1;
    for (uint32_t j = 0; j < p->neffect; j += 2) {
      const Effect *a = &p->effect[j], *b = a + 1;
      if (a->kind != RC_EFFECT_GPA || b->kind != RC_EFFECT_GPA || a->gpa_twin || !b->gpa_twin ||
          a->low != b->low || a->high != b->high || a->set != b->set || a->binding != b->binding ||
          a->bytes != b->bytes || a->store_value != b->store_value) {
        p->mirrored_gpa_stores = 0;
        break;
      }
    }
  }
  if (!compact(p))
    goto bad;
  if (RC_EFFECT_RECIPES)'''),
('''RcEffectResult rc_effect_evaluate_definite_stores(const RcEffectProgram *p, const RcEffectInputs *in,''',
'''int rc_effect_has_mirrored_gpa_store_plan(const RcEffectProgram *p) {
  return rc_effect_has_definite_store_plan(p) && p->mirrored_gpa_stores;
}
RcEffectResult rc_effect_evaluate_definite_stores(const RcEffectProgram *p, const RcEffectInputs *in,'''),
('''      size_t k = 0;
      for (; k < nout; k++)
        if (ranges[k].kind == f.kind && ranges[k].set == f.set &&''','''      RcEffectKind kind = definite && f.gpa_twin ? RC_EFFECT_GPA_TWIN : (RcEffectKind)f.kind;
      size_t k = 0;
      for (; k < nout; k++)
        if (ranges[k].kind == kind && ranges[k].set == f.set &&'''),
('''        ranges[nout++] = (RcEffectRange){(RcEffectKind)f.kind, f.set, f.binding,
                                         first, end - first};''','''        ranges[nout++] = (RcEffectRange){kind, f.set, f.binding, first, end - first};'''),
])
(stage/'effect-gpa-routes.patch').write_bytes(''.join(patch).encode())


