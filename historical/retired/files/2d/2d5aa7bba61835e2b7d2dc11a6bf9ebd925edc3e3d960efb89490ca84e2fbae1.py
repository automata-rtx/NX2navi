import argparse, difflib, hashlib, importlib.util, json, os, pathlib, re, shutil
parser=argparse.ArgumentParser()
parser.add_argument('--base', default='next-joint-foundation-native')
parser.add_argument('--out', default='diagnostic-next7-ordered-ubo-native')
args=parser.parse_args()
assert re.fullmatch(r'[a-z0-9-]+', args.base) and re.fullmatch(r'[a-z0-9-]+', args.out)
root=pathlib.Path.cwd().resolve()
base=root/"build"/args.base
frozen=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/base.name/"worktree-frozen"
fixture=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-uniform-merge-witness")
dest=root/"build"/args.out
dest.mkdir(exist_ok=True)
out=dest/"archive-overlay"
sha=lambda b:hashlib.sha256(b).hexdigest()
record=json.loads((base/"live-capture.json").read_text())
verified=json.loads((base/"checkpoint-verification.json").read_text())

spec=importlib.util.spec_from_file_location("build_shaders",frozen/"tools/build_shaders.py")
assets=importlib.util.module_from_spec(spec)
spec.loader.exec_module(assets)
temp=pathlib.Path(os.environ["TEMP"])/"navi-meshfb-capacity-20261119"
sdk=pathlib.Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin")
glslc=temp/"tool-shaderc-2026.4-1/ucrt64/bin"
validator=temp/"tool-spirv-tools-3~1.4.363.0-1/ucrt64/bin"
os.environ["PATH"]=os.pathsep.join(map(str,[glslc,validator,sdk,os.environ.get("PATH","")]))
assets.BIN=glslc
stems=["ordered_uniform_merge_probe_vs.vert","ordered_uniform_merge_probe_fs.frag"]
shader_sources=[fixture/"runtime/shaders"/s for s in stems]
assets.build(fixture/"runtime",shader_sources)
generated={}
for f in shader_sources:
    header=fixture/"runtime"/f"{f.stem}_spv.h"
    first=header.read_bytes()
    second=assets.header_of(f,assets.words_of(f)).encode()
    assert first==second, f
    generated[header.name]={"source_sha256":sha(f.read_bytes()),"generated_header_sha256":sha(first)}
(dest/"generated-authored-shaders.json").write_text(json.dumps(generated,indent=2)+"\n")

n="runtime/vk_exec_probe.c"
orig=(frozen/n).read_bytes()
assert sha(orig)==record["worktree_paths"][n]
s=orig.decode().replace("\r\n","\n")
changes=[
 ('#include "device_pointer_draw_spv.h"\n',
  '#include "device_pointer_draw_spv.h"\n#include "ordered_uniform_merge_probe_vs_spv.h"\n#include "ordered_uniform_merge_probe_fs_spv.h"\n'),
 ('static int test_graphics_device_pointer(const GfxBackend *b, uint8_t *guest) {',
  (fixture/"fixture.c").read_text(encoding="utf8")+'\nstatic int test_graphics_device_pointer(const GfxBackend *b, uint8_t *guest) {'),
 ('    const char *alias_setting = cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS");',
  '    const char *ordered_ubo_setting = cfg_get("NX2NAVI_PROBE_ORDERED_UBO_MERGE");\n'
  '    int ordered_ubo = ordered_ubo_setting ? atoi(ordered_ubo_setting) : 0;\n'
  '    const char *alias_setting = cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS");'),
 ('    if (current_alias_only) {\n        bad = test_current_image_alias',
  '    if (ordered_ubo) {\n        bad = test_ordered_uniform_merge(b, guest, ordered_ubo == 2);\n'
  '    } else if (current_alias_only) {\n        bad = test_current_image_alias'),
 ('    if (current_alias_only) {\n        printf("probe-vkexec: current image alias',
  '    if (ordered_ubo) {\n        printf("probe-vkexec: ordered uniform %s (%ld validation errors)\\n", bad || errors ? "FAILED" : "passed", errors);\n'
  '        return !!(bad || errors);\n    }\n'
  '    if (current_alias_only) {\n        printf("probe-vkexec: current image alias')]
for a,b in changes:
    assert s.count(a)==1,a
    s=s.replace(a,b)

rows,diffs={},[]
def add(name,raw,original=None):
    target=out/name
    target.parent.mkdir(parents=True,exist_ok=True)
    target.write_bytes(raw)
    rows[name]={"original":sha(original) if original is not None else None,"result":sha(raw),"payload":str(target)}
    if original is None:
        diffs.extend([f"diff --git a/{name} b/{name}\n","new file mode 100644\n"])
    diffs.extend(difflib.unified_diff(original.decode().splitlines(keepends=True) if original else [],
        raw.decode().splitlines(keepends=True),f"a/{name}" if original else "/dev/null",f"b/{name}"))
for f in shader_sources:
    for p in [f,fixture/"runtime"/f"{f.stem}_spv.h"]:
        add(p.relative_to(fixture).as_posix(),p.read_bytes())
if b"\r\n" in orig:s=s.replace("\n","\r\n")
add(n,s.encode(),orig)
patch="".join(diffs).encode()
(dest/"reviewed.patch").write_bytes(patch)
j={"label":"Actual 64 KiB vertex UBO snapshot, earlier middle 64-byte UpdateUniform, fresh guest reload and guards",
   "chain":[{"directory":base.name,"exe_sha256":verified["exe_sha256"],"archive_sha256":verified["archive_sha256"]}],
   "files":rows,"recompile":[n],"patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(j,indent=2)+"\n")
for n in ("run_correctness.py","fg_companion.py","resource-path-game-stage.json"):shutil.copy2(base/n,dest/n)
p=(base/"run_probe.py").read_text()
edits=[
 ('parser.add_argument("--graphics-device-pointer", action="store_true")',
  'parser.add_argument("--graphics-device-pointer", action="store_true")\nparser.add_argument("--ordered-ubo", choices=("control","merge"))'),
 ('    ("present-only",',
  '    ("ordered-ubo-" + str(options.ordered_ubo), options.ordered_ubo, "PROBE_ORDERED_UBO_MERGE", "probe-vkexec: ordered uniform passed"),\n    ("present-only",'),
 ('if options.bc_only:',
  'if options.ordered_ubo:\n    settings.update(PROBE_ORDERED_UBO_MERGE="1" if options.ordered_ubo == "merge" else "2", FEEDBACK="0")\nif options.bc_only:'),
 ('        if options.graphics_device_pointer:',
  '        if options.ordered_ubo:\n'
  '            meta["native_checks_passed"] &= "ordered uniform round 0 checked 65536 exact native output bytes" in text\n'
  '            if options.ordered_ubo == "merge":\n'
  '                meta["native_checks_passed"] &= ("ordered uniform round 1 checked 65536 exact native output bytes" in text and\n'
  '                    "ordered uniform round 2 checked 65536 exact native output bytes" in text and\n'
  '                    "ordered uniform merge checked 65536 native bytes for each partial update, guest reload, first output retained and 128 adjacent guard bytes" in text)\n'
  '        if options.graphics_device_pointer:')]
for a,b in edits:
    assert p.count(a)==1,a
    p=p.replace(a,b)
(dest/"run_probe.py").write_text(p)
print(dest,j["patch_sha256"])

