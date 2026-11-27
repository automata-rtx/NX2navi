from pathlib import Path
import json, shutil, hashlib
root=Path.cwd().resolve()
prior=root/"build/next-joint-alias-ledger"
out=root/"build/next-joint-foundation-native"
out.mkdir(exist_ok=True)
for name in ("archive_verified_checkpoint.py","capture_live.py","check_generated_inputs.py","fg_companion.py",
             "resource-path-game-stage.json","run_correctness.py","run_probe.py","verify_and_build.py"):
    shutil.copy2(prior/name,out/name)
vars={
    "meshfb_task_pointer_probe_task":("task","32d197bd"),
    "meshfb_task_pointer_probe_mesh":("mesh","4037e0a3"),
}
def replace(filename,old,new):
    path=out/filename
    payload=path.read_text()
    assert payload.count(old)==1, filename
    path.write_text(payload.replace(old,new))
for name,(stage,prefix) in vars.items():
    header=root/f"runtime/{name}_spv.h"
    source=root/f"runtime/shaders/{name}.{stage}"
    if not header.is_file() or not source.is_file():
        raise SystemExit(f"Missing authored shader or active header: {source}, {header}")
    actual=hashlib.sha256(header.read_bytes()).hexdigest()
    assert actual.startswith(prefix),(name,actual,prefix)
replace("check_generated_inputs.py",', "device_pointer_draw"}',', "device_pointer_draw",\n    ' + ", ".join(json.dumps(k) for k in vars) + "}")
replace("verify_and_build.py","    'device_pointer_draw': 'frag',","    'device_pointer_draw': 'frag',\n" +
        "\n".join(f"    {stem!r}: {stage!r}," for stem,(stage,_) in vars.items()))
replace("run_probe.py",'parser.add_argument("--meshfb-storage-phases", action="store_true")',
        'parser.add_argument("--meshfb-storage-phases", action="store_true")\nparser.add_argument("--meshfb-task-pointer", action="store_true")')
replace("run_probe.py",'    ("meshfb-storage-phases", options.meshfb_storage_phases, "PROBE_MFB_STORAGE_PHASES", "probe-meshfb: passed"),',
        '    ("meshfb-storage-phases", options.meshfb_storage_phases, "PROBE_MFB_STORAGE_PHASES", "probe-meshfb: passed"),\n'
        '    ("meshfb-task-pointer", options.meshfb_task_pointer, "PROBE_MFB_TASK_POINTER", "probe-meshfb: passed"),')
replace("run_probe.py",'mesh_probe = options.meshfb or options.meshfb_negative or options.meshfb_storage_phases',
        'mesh_probe = options.meshfb or options.meshfb_negative or options.meshfb_storage_phases or options.meshfb_task_pointer')
replace("run_probe.py",'        if options.pool_finite or options.pool_only:\n',
        '        if options.meshfb_task_pointer:\n'
        '            meta["native_checks_passed"] &= (\n'
        '                re.search(r"two actual task-written device pointers selected [1-9][0-9]* exact mesh pixels "\n'
        '                          r"through two completed private phases", text) is not None\n'
        '                and meta["meshfb_checked_teardown"])\n'
        '        if options.pool_finite or options.pool_only:\n')
print(out)

