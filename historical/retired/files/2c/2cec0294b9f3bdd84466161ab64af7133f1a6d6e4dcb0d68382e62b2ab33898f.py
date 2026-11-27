from concurrent.futures import ThreadPoolExecutor
from hashlib import file_digest, sha256
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile
import json
import os
import re
import subprocess
import sys

OUT = Path(__file__).resolve().parent
REPO = OUT.parents[1]
PROJECT = REPO.parents[1]
DIAG = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")
REFERENCE = DIAG / "ownership33-stock-visual-reference"
CENSUS = DIAG / "playable-original-access-census"
PARENT = Path(os.environ["TEMP"]) / "nx2-gameplay-audit/sampled-corpus"
SOURCE = PARENT / "archived-input"
HEADERS = PROJECT / "build/save-thumbnail-test"
GAME = Path("F:/Games/2X2Navi")
TC = Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64")
BASE_SHA = "9e33bd847e456d785fbbbd46f8a2009e0dd654a68424d75837110d9be1001369"
BASE_ZIP = "5b76392ace5aaa55cb19894d48ab063e938e60d75ede0a497dc24f15f62618d1"
CENSUS_PARENT = "537e19f5ddcb6597890597d5d523e46180da2676a083846950fb42d3163dcda6"
CURRENT = ("resource_core_budget.c", "resource_core_budget.h", "resource_core_vma.c", "resource_core_vma.h")
RESTORE = ("resource_image_write.c", "vk_exec.h", "vk_exec_draw.c", "vk_exec_xfer.c",
           "vk_pipeline.c", "vk_texture.c")
ABI_CALLERS = ("vk_astc.c", "vk_headroom.c", "vk_memory.c", "vk_texture.c")
OLD_ALREADY_BUILT = ("resource_core_budget.h", "resource_core_vma.h")
RESTORE_HEADER = "vk_exec.h"
OBSERVER_HEADER = "resource_lookahead_capture.h"

sys.dont_write_bytecode = True
sys.path.insert(0, str(SOURCE / "tools"))
import make_game as kit


def digest(path):
    with path.open("rb") as stream:
        return file_digest(stream, "sha256").hexdigest()


def data_digest(data):
    return sha256(data).hexdigest()


def read_json(path):
    return json.loads(path.read_bytes())


def dump(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8", newline="\n")


def checked_inputs(inputs):
    for name, expected in inputs.items():
        path = Path(name)
        assert path.is_file() and digest(path) == expected, str(path)


def main():
    prior = PARENT / "candidate"
    retained = read_json(REFERENCE / "checkpoint-verification.json")
    assert retained["exe_sha256"] == BASE_SHA == digest(REFERENCE / "candidate/ocarina.exe")
    archive = REFERENCE / "source-snapshot.zip"
    assert retained["archive_sha256"] == BASE_ZIP == digest(archive)
    census = read_json(CENSUS / "verified-build.json")
    assert census["parent_exe_sha256"] == CENSUS_PARENT == digest(prior / "ocarina.exe")
    assert read_json(CENSUS / "base-relinked.json")["parent"] == CENSUS_PARENT
    parent = read_json(prior / "manifest.json")
    assert parent["sha256"] == CENSUS_PARENT
    route_inputs = read_json(PARENT / "input-manifest.json")["inputs"]
    assert parent["input_hashes"] == route_inputs
    parent_paths = [Path(line.strip('"')) for line in (prior / "link.rsp").read_text().splitlines() if line]
    assert len(parent_paths) == len(set(parent_paths))
    trusted = census["baseline_link_inputs"]
    assert set(trusted) == set(map(str, parent_paths))
    checked_inputs(trusted)
    checked_inputs(census["external"])
    assert all(trusted[path] == h for path, h in parent["generated_objects"].items())
    print(f"Verified existing play-reference link inputs ({len(trusted)})", flush=True)

    restored = {}
    current = {}
    initializers = {}
    stock_paths = {}
    with ZipFile(archive) as z:
        for name in z.namelist():
            path = SOURCE / name
            value = z.read(name)
            expected = data_digest(value)
            assert name in route_inputs
            assert digest(path) == route_inputs[name], str(path)
            if route_inputs[name] != expected:
                assert name.startswith("runtime/") and name.removeprefix("runtime/") in RESTORE, name
            stock_paths[name] = expected
            if name.startswith("runtime/") and name.endswith((".c", ".cpp", ".h", ".inc")):
                text = value.decode("utf-8", errors="replace")
                lines = [(i, row.strip()) for i, row in enumerate(text.splitlines(), 1)
                         if re.search(r"\bRcVmaRequest\b", row)]
                if lines and name not in {"runtime/resource_core_vma.c", "runtime/resource_core_vma.h"}:
                    assert all(re.search(r"\bRcVmaRequest\s+\w+\s*=\s*\{\s*\.producer\s*=", row)
                               for _, row in lines), (name, lines)
                    initializers[name] = lines
        assert set(initializers) == {"runtime/" + f for f in ABI_CALLERS} | {"runtime/vk_texture_allocation.h"}
        for name in RESTORE:
            restored[name] = z.read("runtime/" + name)
        old_exec_h = restored[RESTORE_HEADER].decode("utf-8").replace("\r\n", "\n")
    old_decl = ("\nvoid vk_lookahead_t2t(struct VkExec *, const VkTexImage *, const VkTexImage *,\n"
                "                      VkImageSubresourceLayers, VkImageSubresourceLayers, VkOffset3D, VkOffset3D,\n"
                "                      VkExtent3D, VkExtent3D, unsigned);\n")
    parent_exec_h = (SOURCE / "runtime/vk_exec.h").read_text(encoding="utf-8")
    assert parent_exec_h.count(old_decl) == 1 and parent_exec_h.replace(old_decl, "") == old_exec_h
    assert set(route_inputs) - set(stock_paths) == {
        "runtime/" + OBSERVER_HEADER, "tools/mod_files.py", "tools/nup.py", "tools/prompt_art.py"
    }
    assert all(data_digest((SOURCE / name).read_bytes()) == value for name, value in route_inputs.items())
    for name in CURRENT:
        current[name] = (REPO / "runtime" / name).read_bytes()
    for name in ("resource_core_admission.h", "resource_budget.h", "resource_core_lifetime.h"):
        assert digest(REPO / "runtime" / name) == stock_paths["runtime/" + name]

    # All execution and resource lifetimes compile against the archived renderer headers, including VkCtx
    # and VkExec. Only the allocator pair and rerouted source/header contents come from this overlay.
    overlay_dir = OUT / "inputs"
    overlay_dir.mkdir(exist_ok=True)
    inputs = {**restored, **current}
    for name, payload in inputs.items():
        (overlay_dir / name).write_bytes(payload)
    mapping = OUT / "overlay.json"
    dump(mapping, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": [
        {"type": "file", "name": (SOURCE / "runtime" / name).as_posix(),
         "external-contents": (overlay_dir / name).as_posix()} for name in inputs
    ]})

    cc, cxx, env, vma = kit.toolchain(TC)
    includes = [SOURCE / "runtime", HEADERS, HEADERS / "ui", SOURCE / "runtime/third_party/imgui",
                GAME / "build-cache/lift", GAME / "build-cache/gen", vma]
    factory = kit.runtime_cmd(cc, cxx, ["-I" + str(path) for path in includes], first=kit.vulkan_headers(cc, env))
    sources = sorted(set(ABI_CALLERS) | {name for name in inputs if name.endswith(".c")})
    assert len(sources) == 10
    new_objects = OUT / "objects"
    new_objects.mkdir(exist_ok=True)
    commands = {}
    objects = {}
    for name in sources:
        output = new_objects / f"rt_{Path(name).stem}.o"
        command = [str(f) for f in factory(SOURCE / "runtime" / name, output)]
        command[1:1] = ["-ivfsoverlay", str(mapping)]
        commands[name] = command
        objects[output.name] = output
    assert all(sum(p.name == name for p in parent_paths) == 1 for name in objects)

    def compile_unit(command):
        subprocess.run(command, env=env, check=True)

    print(f"Building {len(commands)} matched objects (2 current modules, archived callers and restored observer units)", flush=True)
    with ThreadPoolExecutor(max_workers=2) as threads:
        list(threads.map(compile_unit, commands.values()))
    rebuilt = {str(path): digest(path) for path in objects.values()}
    selected = [objects.get(path.name, path) for path in parent_paths]
    response = OUT / "link.rsp"
    response.write_text("\n".join(f'"{p.as_posix()}"' for p in selected) + "\n", encoding="utf-8")
    executable = OUT / "ocarina.exe"
    link_map = OUT / "ocarina.map"
    link = [str(p) for p in (cxx, "-Wl,--stack,16777216", "-Wl,-Map," + str(link_map), "-o", executable,
                            "@" + str(response), "-L", TC / "lib", *kit.LINK_LIBS)]
    subprocess.run(link, env=env, check=True)
    checked_inputs(trusted)
    checked_inputs(census["external"])
    checked_inputs(rebuilt)
    assert all(digest(REPO / "runtime" / name) == data_digest(payload) for name, payload in current.items())
    assert all(digest(overlay_dir / name) == data_digest(payload) for name, payload in inputs.items())
    witness = {}
    nm = TC / "bin/nm.exe"
    for name in ABI_CALLERS:
        obj = objects[f"rt_{Path(name).stem}.o"]
        refs = subprocess.check_output([nm, "-u", obj], env=env, text=True)
        references = [line.strip().split()[-1] for line in refs.splitlines() if re.search(
            r"\bresource_core_vma_(create_(image|buffer|pool)|allocate_memory)\b", line)]
        assert references, name
        witness[name] = references
    link_map_text = link_map.read_text(encoding="utf-8", errors="replace")
    for name in ("rt_resource_core_vma.o", "rt_resource_core_budget.o"):
        assert str(objects[name]).replace("\\", "/").lower() in link_map_text.replace("\\", "/").lower(), name
    (OUT / "allocator-link-references.json").write_text(json.dumps(witness, indent=2) + "\n", encoding="utf-8")

    proof = {"variant": "compatibility-hybrid", "version": "NEXT - 7", "base": retained["head"],
             "head": retained["head"], "parent_exe_sha256": BASE_SHA, "parent_archive": str(archive),
             "parent_archive_sha256": BASE_ZIP, "reused_object_parent": CENSUS_PARENT,
             "stock_source_inputs": stock_paths, "old_initializers": initializers,
             "source_overlay": {name: data_digest(payload) for name, payload in inputs.items()},
             "baseline_link_inputs": trusted, "generated_or_external_inputs": census["external"],
             "recompiled_objects": rebuilt, "reused_link_count": len(selected) - len(objects),
             "compile": commands, "link": link, "link_response_sha256": digest(response),
             "link_map_sha256": digest(link_map), "allocator_link_references": witness,
             "exe": str(executable), "sha256": digest(executable), "artifact_root": str(OUT),
             "live_game_evidence": None}
    dump(OUT / "input-manifest.json", proof)
    output_zip = OUT / "source-overlay.zip"
    with ZipFile(output_zip, "w", compression=ZIP_DEFLATED, compresslevel=5) as z:
        for name in CURRENT:
            z.write(overlay_dir / name, "runtime/" + name)
        for name in ("build_hybrid.py", "input-manifest.json"):
            z.write(OUT / name, name)
    with ZipFile(output_zip) as z:
        assert z.testzip() is None
        assert all(data_digest(z.read("runtime/" + name)) == proof["source_overlay"][name] for name in CURRENT)
    verified = {k: proof[k] for k in ("variant", "version", "head", "base", "parent_exe_sha256",
                                    "exe", "sha256", "artifact_root", "live_game_evidence")}
    verified.update(archive=str(output_zip), archive_sha256=digest(output_zip), exe_sha256=proof["sha256"],
                    input_manifest_sha256=digest(OUT / "input-manifest.json"))
    dump(OUT / "verified-build.json", verified)
    dump(OUT / "checkpoint-verification.json", verified)
    print(f"Verified hybrid {proof['sha256']} at {executable}", flush=True)


if __name__ == "__main__":
    main()
