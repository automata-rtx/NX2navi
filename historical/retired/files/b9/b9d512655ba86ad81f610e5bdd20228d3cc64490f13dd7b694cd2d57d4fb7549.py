"""Archive the exact verified runtime input set of a finished local candidate."""
from pathlib import Path
import hashlib, json, sys, zipfile
here = Path(__file__).resolve().parent
project = here.parents[2]
repo = project / '.worktrees/resource-path'
out = here / sys.argv[1]
manifest = json.loads((out/'candidate/manifest.json').read_text())
paths = dict(manifest['input_hashes'])
for name in ('resource_pool_receipts_check.py', 'resource_texture_source_changes_check.py',
             'resource_texture_proof_check.py', 'pool_publication_lifetime_check.py',
             'pool_pressure_publication_check.py', 'resource_core_scene_check.c',
             'resource_image_binding_check.c', 'resource_target_binding_check.py',
             'resource_writer_check.py', 'pass_end_lock_check.py',
             'resource_completion_revision_check.c', 'resource_source_completion_check.py',
             'resource_source_continuity_check.py', 'resource_command_effects_check.py',
             'resource_ordered_prefix_check.c', 'resource_binding_receipt_check.py',
             'resource_schedule_certificate_check.c', 'pool_association_check.py',
             'texture_group_identity_check.py', 'texture_group_finalization_check.py',
             'tensor_effect_outputs_check.py', 'texture_material_integration_check.py',
             'resource_source_registry_check.py', 'texture_provider_pressure_check.py',
             'replay_work_timing_check.py', 'replay_work_timing_check.c'):
    p = 'tests/' + name
    paths[p] = hashlib.sha256((repo/p).read_bytes()).hexdigest()
for p, digest in paths.items():
    assert hashlib.sha256((repo/p).read_bytes()).hexdigest() == digest, p
with zipfile.ZipFile(out/'source-snapshot.zip', 'x', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for p in sorted(paths): z.write(repo/p, p)
    z.writestr('verified-input-hashes.json', json.dumps(paths, indent=2))
print('Verified input snapshot:', len(paths), 'files;', (out/'source-snapshot.zip').stat().st_size, 'bytes')
