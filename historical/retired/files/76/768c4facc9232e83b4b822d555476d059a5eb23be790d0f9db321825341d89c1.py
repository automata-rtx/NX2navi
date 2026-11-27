from pathlib import Path

build = Path('build')
prior = build/'resource-core-hybrid-mesh-writer-capture'
out = build/'resource-core-hybrid-mesh-finite-writes'
baseline = prior/'baseline-fd6a1262/runtime'
source = (baseline/'resource_core_effects.c').read_text()

def replace(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)

source = replace(source, '  int supported, building;\n', '  int supported, building, uniform_writes;\n')
source = replace(source, '''                     cn(p, 0, 32),
                     t[3],''', '''                     cn(p, 0, p->uniform_writes ? 64 : 32),
                     t[3],''')
source = replace(source, '''    if (step)
      index = operation(p, 132, index, cn(p, step, 32), 0, 32);
    out->offset = operation(p, 128, out->offset, index, 0, 32);''', '''    // An access chain computes a byte address. Only the shader's explicit
    // integer arithmetic wraps at 32 bits.
    uint32_t address_bits = p->uniform_writes ? 64 : 32;
    if (p->uniform_writes && step && step < 4)
      return 0;
    if (step)
      index = operation(p, 132, index, cn(p, step, address_bits), 0, address_bits);
    out->offset = operation(p, 128, out->offset, index, 0, address_bits);''')
source = replace(source, '''    if (opcode(v) == 59 && v[3] == 7)
      r = local_at(p, d[3], p->id_block[id], p->definition[id]);
    else {''', '''    if (opcode(v) == 59 && v[3] == 7) {
      if (!p->uniform_writes)
        r = local_at(p, d[3], p->id_block[id], p->definition[id]);
    } else {''')
source = replace(source, '''        else if ((pt.storage == 2 || pt.storage == 12) &&
                 pt.binding != UINT32_MAX && bits <= 64 &&''', '''        else if ((pt.storage == 2 || pt.storage == 12) &&
                 (!p->uniform_writes || (pt.storage == 2 && !pt.buffer && length(d) == 4)) &&
                 pt.binding != UINT32_MAX && bits <= 64 &&''')
source = replace(source, '''          r = intern(p,
                     (Node){E_READ, pt.offset, pt.set, pt.binding, bits, ((uint64_t)pt.buffer << 32) | id});''', '''          // The unconditional write pass refuses absent immutable bytes.
          // The same scalar in that binding then has one value across loads.
          r = intern(p, (Node){E_READ, pt.offset, pt.set, pt.binding, bits,
                               p->uniform_writes ? 0 : ((uint64_t)pt.buffer << 32) | id});''')

anchor = 'RcEffectProgram *rc_effect_compile(const uint32_t *w, size_t words) {'
helpers = '''// Ignore control flow only when every guest write has a scalar address
// determined by constants and immutable uniforms. Count every write in every
// function, even if it is unreachable or conditional.
static int uniform_address(const RcEffectProgram *p, uint32_t id,
                           unsigned depth, int allow_uniform) {
  if (!id || depth == 32)
    return 0;
  Node n = p->node[id];
  if (n.op == E_CONSTANT)
    return n.value <= UINT32_MAX;
  if (n.op == E_READ)
    return allow_uniform && n.bits == 32 &&
           uniform_address(p, n.a, depth + 1, 0);
  switch (n.op) {
  case E_FIRST_SPV + 194:
    if (p->node[n.b].op != E_CONSTANT || p->node[n.b].value >= n.bits)
      return 0;
    break;
  case E_FIRST_SPV + 128:
  case E_FIRST_SPV + 130:
  case E_FIRST_SPV + 132:
  case E_FIRST_SPV + 199:
    break;
  default:
    return 0;
  }
  return uniform_address(p, n.a, depth + 1, allow_uniform) &&
         uniform_address(p, n.b, depth + 1, allow_uniform);
}

static int uniform_buffer_writes(RcEffectProgram *p) {
  if (rc_effect_write_class(p->w, p->words) != RC_EFFECT_WRITES_BUFFER)
    return 0;
  p->uniform_writes = 1;
  p->reads_unknown = 1;
  for (size_t i = 5; i < p->words; i += length(p->w + i)) {
    const uint32_t *d = p->w + i;
    uint32_t op = opcode(d), ptr = 0;
    if (op == 63 || op == 64)
      return 0;
    if (op == 62 || op == 228 || op == 319)
      ptr = d[1];
    else if ((op >= 229 && op <= 242) || op == 318 ||
             op == 5614 || op == 5615 || op == 6035)
      ptr = d[3];
    if (!ptr)
      continue;
    const uint32_t *pd = def(p, ptr), *type = pd ? def(p, pd[1]) : NULL;
    if (opcode(type) != 32)
      return 0;
    if (type[2] == 3 || type[2] == 4 || type[2] == 6 ||
        type[2] == 7 || type[2] == 5402)
      continue;
    Pointer output;
    if (!pointer(p, ptr, &output, 0) || !output.buffer ||
        output.pointee != type[3] || output.binding == UINT32_MAX ||
        !uniform_address(p, output.offset, 0, 1))
      return 0;
    uint32_t bytes = scalar_size(p, output.pointee);
    if (!bytes || !grow((void **)&p->effect, &p->ceffect, p->neffect,
                        sizeof *p->effect))
      return 0;
    p->effect[p->neffect++] = (Effect){RC_EFFECT_SSBO, output.set,
                                      output.binding, output.offset, 0, bytes, 0};
  }
  return p->supported && p->neffect != 0;
}

'''
source = replace(source, anchor, helpers+anchor)
source = replace(source, '''  if (functions != 1)
    goto unsupported;
''', '''  if (functions != 1) {
    if (functions < 2 || !uniform_buffer_writes(p))
      goto unsupported;
    if (!compact(p))
      goto bad;
    return p;
  }
''')
source = replace(source, '''    if (!e->in->read || off.hi - off.lo > 16384 ||''', '''    if (e->p->uniform_writes && (!e->in->read || off.lo != off.hi || off.hi > UINT32_MAX)) {
      e->exhausted = 1;
      goto done;
    }
    if (!e->in->read || off.hi - off.lo > 16384 ||''')
source = replace(source, '''      if (!e->in->read(e->in->context, n.b, n.c, at, n.bits / 8, &v)) {
        r = full(n.bits);''', '''      if (!e->in->read(e->in->context, n.b, n.c, at, n.bits / 8, &v)) {
        if (e->p->uniform_writes)
          e->exhausted = 1;
        r = full(n.bits);''')


source = replace(source, '''    if (opcode(t) != 32)
      return 0;
    *out = (Pointer){d[3],''', '''    if (opcode(t) != 32)
      return 0;
    if (p->uniform_writes && (opcode(def(p, t[3])) != 30 ||
        (p->block_flags[t[3]] != 2 && p->block_flags[t[3]] != 3)))
      return 0;
    *out = (Pointer){d[3],''')
source = replace(source, '''      out->pointee = t[2];
      if (!step)
        return 0;
    } else if (opcode(t) == 23) {
      step = scalar_size(p, t[2]);''', '''      if (p->uniform_writes && !out->buffer && opcode(t) == 28) {
        const uint32_t *limit = def(p, t[3]), *value = def(p, d[j]);
        if (opcode(limit) != 43 || length(limit) != 4 || opcode(value) != 43 ||
            length(value) != 4 || value[3] >= limit[3])
          return 0;
      }
      out->pointee = t[2];
      if (!step)
        return 0;
    } else if (opcode(t) == 23) {
      if (p->uniform_writes) {
        const uint32_t *value = def(p, d[j]);
        if (opcode(value) != 43 || length(value) != 4 || value[3] >= t[3])
          return 0;
      }
      step = scalar_size(p, t[2]);''')
source = replace(source, '''      Interval b = eval(e, n.b);
      unstable |= e->last_unstable;
      // Undefined integer operations''', '''      Interval b = eval(e, n.b);
      unstable |= e->last_unstable;
      // Synthetic 64-bit address arithmetic must not wrap, even though the
      // 32-bit shader arithmetic feeding the access chain may do so.
      if (e->p->uniform_writes && n.bits == 64 &&
          ((op == 128 && a.hi > UINT64_MAX - b.hi) ||
           (op == 132 && b.hi && a.hi > UINT64_MAX / b.hi))) {
        e->exhausted = 1;
        goto done;
      }
      // Undefined integer operations''')
source = replace(source, 'int rc_effect_supported(const RcEffectProgram *p) { return p && p->supported; }',
                 '''int rc_effect_supported(const RcEffectProgram *p) { return p && p->supported; }
int rc_effect_uniform_write_plan(const RcEffectProgram *p) {
  return p && p->supported && p->uniform_writes;
}''')

work = out/'offline'
work.mkdir(parents=True, exist_ok=True)
(work/'resource_core_effects.c').write_text(source)
