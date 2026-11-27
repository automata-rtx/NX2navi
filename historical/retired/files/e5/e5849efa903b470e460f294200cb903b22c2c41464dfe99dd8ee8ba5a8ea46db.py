"""Exercise Stage 11's normalized command effects through the donor host fixture."""
from pathlib import Path
import hashlib
import json
import runpy
import sys
import tempfile


here = Path(__file__).resolve().parent
repository = here.parents[2]
donor = repository / 'tests' / 'resource_command_effects_check.py'
runtime = here.parent / 'rebase-fea898a1' / 'runtime'
for path in (repository / 'tests',):
    sys.path.insert(0, str(path))

controls = r'''
static void untouched_plane_and_real_part_fate(void) {
 const RcInterval plane = {0xf002000000100000ull, 41, {31, 0x200, 64}};
 const RcInterval alias = {0xf002000000108000ull, 42, {31, 0x200, 64}};
 const RcInterval raw = {0xf002000000110000ull, 43, {32, 0x100, 16}};
 const RcRegistryPosition output = {1, 3};
 for (int abandoned = 0; abandoned < 2; ++abandoned) {
  registry = rc_registry_create((RcRegistryConfig){16, 16, 4});
  assert(registry);
  RcRegistryHandle image, buffer;
  assert(rc_registry_source(registry, 1, plane.range, &image) == RC_REGISTRY_OK);
  assert(rc_registry_source(registry, 2, raw.range, &buffer) == RC_REGISTRY_OK);
  ResourceCommandEffects *scope = command(output.scene, output.ordinal);
  assert(resource_effects_add_intervals(scope, &plane, 1, &plane, 1, RC_REGISTRY_IMAGE) == RC_REGISTRY_OK);
  assert(resource_effects_add_intervals(scope, &raw, 1, &raw, 1, RC_REGISTRY_BUFFER) == RC_REGISTRY_OK);
  seal(output.scene, output.ordinal);
  ResourceCommandEffects *previous = resource_effects_enter(scope);
  assert(!resource_effects_need_part_disposition(scope));
  resource_effects_emitted();
  assert(!resource_effects_cancel_untouched_plane(alias, output));
  assert(!resource_effects_cancel_untouched_plane(plane, (RcRegistryPosition){1, 5}));
  assert(resource_effects_cancel_untouched_plane(plane, output));
  assert(!resource_effects_cancel_untouched_plane(plane, output));
  assert(resource_effects_need_part_disposition(scope));
  ResidentTestPart part = {.known_unhanded = abandoned};
  resource_effects_retain_part_disposition(&part, retained_part_known_unhanded, &part, retained_part_dispose);
  assert(!resource_effects_need_part_disposition(scope));
  resource_effects_leave(previous);
  resource_effects_release(scope);
  assert(nq == 1);
  handoff(output.scene, output.ordinal);
  q[0].done(q[0].arg);
  nq = 0;
  assert(part.disposed && visible(image) && visible(buffer) == abandoned);
  assert(!rc_registry_stats(registry).fail_closed);
  rc_registry_destroy(registry);
 }
}
'''

source = donor.read_text()
source = source.replace("ROOT=Path(__file__).resolve().parents[1]", f"ROOT=Path({str(repository)!r})")
source = source.replace("(ROOT/'runtime/resource_command_effects.c')", f"Path({str(runtime/'resource_command_effects.c')!r})")
source = source.replace("str(ROOT/'runtime/resource_core_registry.c')", repr(str(runtime/'resource_core_registry.c')))
source = source.replace("(ROOT/'runtime/resource_core_registry.c')", f"Path({str(runtime/'resource_core_registry.c')!r})")
source = source.replace('int main(void){', controls + '\nint main(void){', 1)
assert source.count('static void untouched_plane_and_real_part_fate') == 1
source = source.replace(' normalized();', ' untouched_plane_and_real_part_fate();\n normalized();', 1)
assert source.count(' untouched_plane_and_real_part_fate();') == 1

with tempfile.TemporaryDirectory(prefix='stage11-host-', dir=here) as temporary:
    fixture = Path(temporary) / 'check.py'
    fixture.write_text(source, encoding='utf-8')
    runpy.run_path(str(fixture), run_name='__main__')

receipt = {'normalized_part_and_readonly_plane': 'pass',
           'sources': {name: hashlib.sha256((runtime / name).read_bytes()).hexdigest() for name in
                       ('resource_command_effects.c', 'resource_core_registry.c')}}
(here / 'production-effects.json').write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
