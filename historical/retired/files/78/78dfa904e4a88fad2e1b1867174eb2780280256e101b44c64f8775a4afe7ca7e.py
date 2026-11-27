from pathlib import Path
p=Path('build/private-gpa-definite/stage_routes.py')
s=p.read_text()
key="""('''// These guest offsets still need checked descriptor bounds or a real GPA projection before use as produced bytes.''',"""
s=s.replace(key,"""('int rc_effect_has_definite_store_plan(const RcEffectProgram *);',
'''int rc_effect_has_definite_store_plan(const RcEffectProgram *);
// Every guest-visible store is an ordered primary/twin GPA pair with the same address and value SSA inputs.
int rc_effect_has_mirrored_gpa_store_plan(const RcEffectProgram *);'''),
"""+key)
s=s.replace('''  uint32_t original;
  int gpa_twin;''','''  uint32_t original, store_value;
  int gpa_twin;''')
key="""('''      size_t k = 0;"""
s=s.replace(key,"""('''  int supported, building, definite_stores;''','''  int supported, building, definite_stores, mirrored_gpa_stores;'''),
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
"""+key)
p.write_text(s)
