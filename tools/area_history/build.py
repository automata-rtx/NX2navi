"""Build only the diagnostic overlay on the recorded WIP 10 objects. Never install or launch."""
from pathlib import Path
import argparse, hashlib, json, subprocess, sys

BASE = "338adb588f5a26501a29d66159600aaa31e9a413"

def digest(p):
    h = hashlib.sha256()
    with Path(p).open("rb") as f:
        for b in iter(lambda: f.read(1024 * 1024), b""): h.update(b)
    return h.hexdigest()

def main():
    repo = Path(__file__).resolve().parents[2]
    project = repo.parent.parent
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, default=project / "build/area-history-diagnostic-build")
    ap.add_argument("--compile-only", action="store_true")
    ap.add_argument("--check-disabled", action="store_true", help="Also compile the modified units with diagnostic code excluded")
    a = ap.parse_args()
    assert subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip() == BASE
    original = project / "build/presentation-rework-build"
    original_source = project / "build/presentation-rework-src"
    shader_headers = project / "build/save-thumbnail-test"
    game = Path("F:/Games/2X2Navi")
    toolchain = Path("C:/msys64/ucrt64")
    if not (toolchain / "bin/clang.exe").exists():
        toolchain = Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64")
    sys.path.insert(0, str(repo / "tools"))
    import make_game as kit
    if subprocess.check_output(["git","-C",str(original_source),"rev-parse","HEAD"],text=True).strip()!=BASE:
        raise RuntimeError("The reusable runtime objects no longer have the expected WIP 10 source checkout")
    headers=hashlib.sha256()
    for p in sorted((original_source/"runtime").rglob("*.h")):headers.update(p.read_bytes())
    headers.update((original_source/"VERSION").read_bytes())
    signatures=json.loads((original/"compiled.json").read_text())
    for source,name in kit.runtime_sources():
        source=original_source/source.relative_to(repo)
        if hashlib.sha256(source.read_bytes()+headers.digest()).hexdigest()!=signatures.get(name):
            raise RuntimeError("Unverified baseline runtime object: "+name)
    cc, cxx, env, vma = kit.toolchain(toolchain)
    rt = repo / "runtime"
    includes = [rt, shader_headers, shader_headers / "ui", rt / "third_party/imgui",
                game / "build-cache/lift", game / "build-cache/gen", vma]
    command = kit.runtime_cmd(cc, cxx, ["-I" + str(p) for p in includes], first=kit.vulkan_headers(cc, env))
    a.out.mkdir(parents=True, exist_ok=True)
    if (a.out / "stage").exists(): raise RuntimeError("Remove the private staging before rebuilding its hardlinked executable")
    replaced = {}
    for name in ["debug_tools", "ov_input", "frame_rate", "vk_dlaa", "vk_texture", "flight"]:
        src = rt / (name + ".c"); obj = a.out / ("rt_" + name + ".o")
        cmd = command(src, obj)
        cmd[1:1] = ["-DAREA_HISTORY_DIAGNOSTIC=1", "-Wall", "-Wextra"]
        cmd = [x for x in cmd if x != "-w"]
        subprocess.run(cmd, env=env, check=True)
        replaced[obj.name] = obj.resolve()
        if a.check_disabled:
            # Compile out all diagnostic additions. These scratch objects are never linked.
            off = a.out / ("disabled_" + obj.name)
            subprocess.run(command(src,off),env=env,check=True)
            off.unlink()
    paths = [Path(p.strip('"')) for p in (original / "link.rsp").read_text().splitlines() if p]
    assert set(replaced) <= {p.name for p in paths}
    assert all(p.is_file() for p in paths), "A baseline object was removed; do not silently use another build."
    paths = [replaced.get(p.name, p) for p in paths]
    rsp = a.out / "link.rsp"
    rsp.write_text("\n".join('"' + p.as_posix() + '"' for p in paths))
    if a.compile_only: return
    exe = a.out / "ocarina-area-history-diagnostic.exe"
    subprocess.run([cxx, "-Wl,--stack,16777216", "-o", exe, "@" + str(rsp),
                    "-L", toolchain / "lib", *kit.LINK_LIBS], check=True, env=env)
    manifest = {"diagnostic_only": True, "base": BASE, "exe": str(exe.resolve()), "sha256": digest(exe),
                "compiler": str(cc), "objects": {str(p): digest(p) for p in paths},
                "source_diff": subprocess.check_output(["git", "-C", str(repo), "diff"], text=True)}
    manifest["diagnostic_sources"] = {str(p.relative_to(repo)):digest(p) for p in
        [rt/"area_diagnostic.h",rt/"area_diagnostic.inc",*sorted((repo/"tools/area_history").glob("*.py"))]}
    (a.out / "manifest.json").write_text(json.dumps(manifest, indent=2))
    print("Built diagnostic only:", exe, manifest["sha256"])

if __name__ == "__main__": main()
