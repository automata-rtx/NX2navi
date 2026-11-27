from pathlib import Path
from difflib import unified_diff
from hashlib import sha256
from collections import defaultdict
stage=Path('build/private-gpa-definite')
changes=defaultdict(list)
def edit(name, old, new): changes[name].append((old,new))
h='runtime/resource_core_effects.h'; c='runtime/resource_core_effects.c'
edit(h, '''// A bounded caller-owned memo shares the caller's interpreter workspace.''', '''// Report bytes definitely stored by the actual direct compute dispatch. The first supported class is a
// single invocation of a one-block entry that executes every ordinary store without an exit or conditional
// route. All address values must be exact in the same immutable binding inputs as the actual native shader.
// These guest offsets still need checked descriptor bounds or a real GPA projection before use as produced bytes.
RcEffectResult rc_effect_evaluate_definite_stores(const RcEffectProgram *program, const RcEffectInputs *inputs,
    RcEffectRange *ranges, size_t capacity, size_t *count);
int rc_effect_has_definite_store_plan(const RcEffectProgram *program);
// A bounded caller-owned memo shares the caller's interpreter workspace.''')
edit(c, '''  uint32_t kind, set, binding, low, high, bytes, block;
} Effect;''', '''  uint32_t kind, set, binding, low, high, bytes, block;
  uint32_t original;
} Effect;''')
edit(c, '''  int supported, building;
  uint32_t original_effects;''', '''  int supported, building, definite_stores;
  uint32_t original_effects;''')
edit(c, '''  uint32_t block = 0, functions = 0;''', '''  uint32_t block = 0, functions = 0, entries = 0, compute_entries = 0, returns = 0;
  int ends_in_return = 0;
  uint32_t previous = 0;''')
edit(c, '''    if (op == 54)
      functions++;''', '''    if (op == 54)
      functions++;
    if (op == 15) {
      entries++;
      compute_entries += len >= 4 && d[1] == 5;
    }
    if (op == 253) returns++;
    if (op == 56) ends_in_return = previous == 253;
    previous = op;''')
edit(c, '''  if (functions != 1)
    goto unsupported;
  for (uint32_t b = 1; b < p->nblocks; b++)''', '''  if (functions != 1)
    goto unsupported;
  p->definite_stores = p->nblocks == 2 && entries == 1 && compute_entries == 1 && returns == 1 && ends_in_return;
  for (uint32_t b = 1; b < p->nblocks; b++)''')
edit(c, '''                         p->id_block[d[2]]};''', '''                         p->id_block[d[2]], 0};''')
edit(c, '''    Effect e = {.bytes = bytes};''', '''    p->definite_stores &= op == 62;
    Effect e = {.bytes = bytes, .original = p->neffect};''')
edit(c, '''                                       uint32_t binding) {
  if (count)
    *count = 0;
  if (!count || !p || !p->supported''', '''                                       uint32_t binding, int definite) {
  if (count)
    *count = 0;
  if (!count || !p || !p->supported''')
edit(c, '''  size_t nout = 0;
  uint32_t total = reads ? p->nread : p->neffect;''', '''  size_t nout = 0;
  uint32_t seen = 0;
  uint32_t total = reads ? p->nread : p->neffect;''')
edit(c, '''      e.nfacts=0;e.context=++e.next_context;
      if (!block_facts(&e, f.block)) {''', '''      e.nfacts=0;e.context=++e.next_context;
      if (definite) {
        // An optimized recipe may split a store among speculative paths. Only an unguarded
        // singleton expression for each original store proves that all of these bytes were written.
        if (p->blocks[f.block].nguards || f.original >= 32 || (seen & (UINT32_C(1) << f.original)))
          return RC_EFFECT_UNKNOWN;
        seen |= UINT32_C(1) << f.original;
      }
      if (!block_facts(&e, f.block)) {''')
edit(c, '''      Interval lo = eval(&e, f.low), hi = f.kind == RC_EFFECT_GPA
                                              ? eval(&e, f.high)
                                              : (Interval){0, 0};''', '''      Interval lo = eval(&e, f.low);
      int stable = !e.last_unstable;
      Interval hi = f.kind == RC_EFFECT_GPA ? eval(&e, f.high) : (Interval){0, 0};
      if (definite && (!stable || e.last_unstable || lo.lo != lo.hi || hi.lo != hi.hi))
        return RC_EFFECT_UNKNOWN;''')
edit(c, '''  *count = nout;
  return RC_EFFECT_COMPLETE;
}
RcEffectResult rc_effect_evaluate(''', '''  if (definite && (uint32_t)__builtin_popcount(seen) != (p->recipes ? p->original_effects : p->neffect))
    return RC_EFFECT_UNKNOWN;
  *count = nout;
  return RC_EFFECT_COMPLETE;
}

int rc_effect_has_definite_store_plan(const RcEffectProgram *p) {
  return p && p->supported && p->definite_stores && p->neffect && p->neffect <= 32 &&
      (!p->recipes || p->original_effects <= 32);
}

RcEffectResult rc_effect_evaluate_definite_stores(const RcEffectProgram *p, const RcEffectInputs *in,
    RcEffectRange *ranges, size_t capacity, size_t *count) {
  if (count) *count = 0;
  if (!count || !rc_effect_has_definite_store_plan(p) || !in || !in->direct_dispatch) return RC_EFFECT_UNKNOWN;
  for (unsigned d = 0; d < 3; ++d) {
    if (in->groups[d] != 1 || in->local[d] != 1) return RC_EFFECT_UNKNOWN;
  }
  return evaluate_effects(p, in, ranges, capacity, count, 0, 0, 0, 1);
}

RcEffectResult rc_effect_evaluate(''')
edit(c, '''evaluate_effects(p, in, ranges, cap, count, 0, 0, 0);''', '''evaluate_effects(p, in, ranges, cap, count, 0, 0, 0, 0);''')
edit(c, '''evaluate_effects(p, in, ranges, cap, count, 1, set, binding);''', '''evaluate_effects(p, in, ranges, cap, count, 1, set, binding, 0);''')

patch=[]
for name,edits in changes.items():
    path=Path(name); source=path.read_bytes(); original=source.decode().replace('\r\n','\n')
    result=original
    for old,new in edits:
        assert result.count(old)==1,(name,old[:140],result.count(old));result=result.replace(old,new,1)
    target=stage/'edit'/name;target.parent.mkdir(parents=True,exist_ok=True)
    after=(result.replace('\n','\r\n') if b'\r\n' in source else result).encode();target.write_bytes(after)
    patch.extend(unified_diff(source.decode().splitlines(keepends=True),after.decode().splitlines(keepends=True),'a/'+name,'b/'+name))
p=stage/'effect-proof.patch';p.write_bytes(''.join(patch).encode());print(sha256(p.read_bytes()).hexdigest())
