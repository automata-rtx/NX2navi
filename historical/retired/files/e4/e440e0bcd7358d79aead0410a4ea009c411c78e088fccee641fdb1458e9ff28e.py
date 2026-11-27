"""Validate the actual converted compute modules produced by the frozen mesh fallback source."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess


def verify_mesh_transform(frozen, project_worktree, compiler, out):
    def digest(path):
        return hashlib.sha256(path.read_bytes()).hexdigest()

    fixture = project_worktree / "build/private-mfb-disjoint/task-pointer-transform-check.c"
    expected_fixture = "64f02e437cc8aa5dcf487783a5d7f44233249e8f483d5af199500a5f80063a8d"
    assert digest(fixture) == expected_fixture
    runtime = frozen / "runtime"
    inputs = [
        "mesh_fb.c", "mesh_fb.h", "resource_core_inventory.c", "resource_core_inventory.h",
        "resource_core_shader_writes.h", "meshfb_task_pointer_probe_task_spv.h", "meshfb_task_pointer_probe_mesh_spv.h",
    ]
    expected_transform = "d66b7b317328455d7d7ba64971b4a556b6c1699d7b63da956045f663a4e3435a"
    before = {name:digest(runtime/name) for name in inputs}
    assert before["mesh_fb.c"] == expected_transform
    assert before["meshfb_task_pointer_probe_task_spv.h"] == "32d197bda293061b2be6f98127b191aa558de28deca9dd41fa9dacb352ad40cf"
    assert before["meshfb_task_pointer_probe_mesh_spv.h"] == "4037e0a3a9f9abf0af3f5e9933d7d78efe60012c5c45cbe842938bca7c564e39"
    compiler = Path(compiler)
    spirv_val = (Path(os.environ["TEMP"]) / "navi-meshfb-capacity-20261119"
        / "tool-spirv-tools-3~1.4.363.0-1/ucrt64/bin/spirv-val.exe")
    assert spirv_val.is_file()
    env = dict(os.environ, PATH=os.pathsep.join(map(str, [spirv_val.parent, compiler.parent, os.environ.get("PATH", "")])))
    out.mkdir()
    copied = out / fixture.name
    shutil.copy2(fixture, copied)
    assert digest(copied) == expected_fixture
    exe = out / "task-pointer-transform-check.exe"
    shader = {out / "task.cs.spv":"5fc8726df1908eb222e411c71f6a27665c61c92fee41a71cf1a3675404e47eef",
              out / "mesh.cs.spv":"f179a77175f805aad4db5bcf668e57049c14643955770c55af336e2833da4d3a"}
    compile = [str(compiler), "-O2", "-std=gnu11", "-I"+str(runtime), str(copied), str(runtime/"mesh_fb.c"),
               str(runtime/"resource_core_inventory.c"), "-o", str(exe)]
    subprocess.run(compile, check=True, cwd=out, env=env)
    text = subprocess.check_output([exe, *shader], cwd=out, env=env, text=True)
    assert "TASK only writes its declared guest table and private workspace; mesh writes private workspace only" in text
    for path, expected in shader.items():
        assert digest(path) == expected, path
        subprocess.run([spirv_val, "--target-env", "vulkan1.2", path], check=True, cwd=out, env=env)
    assert before == {name:digest(runtime/name) for name in inputs}
    result = {"source":before,"fixture_sha256":expected_fixture,"compiler_sha256":digest(compiler),
              "spirv_val_sha256":digest(spirv_val),
              "spirv_val_version":subprocess.check_output([spirv_val, "--version"], cwd=out, env=env, text=True).splitlines(),
              "target":"vulkan1.2","actual_compute_modules":{p.name:sha for p,sha in shader.items()},
              "coverage":text.strip(),"commands":{"compile":compile}}
    proof = out / "transformed-input-proof.json"
    proof.write_text(json.dumps(result, indent=2)+"\n")
    return proof

