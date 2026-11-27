import argparse, difflib, hashlib, importlib.util, json, os, pathlib, re, shutil
parser=argparse.ArgumentParser()
parser.add_argument('--base', default='next-joint-foundation-native')
parser.add_argument('--out', default='diagnostic-next7-writable-ssbo-alignment')
args=parser.parse_args()
assert re.fullmatch(r'[a-z0-9-]+', args.base) and re.fullmatch(r'[a-z0-9-]+', args.out)
root=pathlib.Path.cwd().resolve()
base=root/"build"/args.base
frozen=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/base.name/"worktree-frozen"
fixture=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-ssbo-witness")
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
stems=["ssbo_alignment_write.comp","ssbo_alignment_read.comp"]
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
  '#include "device_pointer_draw_spv.h"\n#include "ssbo_alignment_write_spv.h"\n#include "ssbo_alignment_read_spv.h"\n'),
 ('static int test_graphics_device_pointer(const GfxBackend *b, uint8_t *guest) {',
  (fixture/"fixture.c").read_text(encoding="utf8")+'\nstatic int test_graphics_device_pointer(const GfxBackend *b, uint8_t *guest) {'),
 ('    const char *alias_setting = cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS");',
  '    const char *storage_alignment_setting = cfg_get("NX2NAVI_PROBE_STORAGE_ALIGNMENT");\n'
  '    int storage_alignment = storage_alignment_setting ? atoi(storage_alignment_setting) : 0;\n'
  '    const char *alias_setting = cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS");'),
 ('    if (current_alias_only) {\n        bad = test_current_image_alias',
  '    if (storage_alignment) {\n        bad = test_storage_alignment(b, guest, storage_alignment == 2);\n'
  '    } else if (current_alias_only) {\n        bad = test_current_image_alias'),
 ('    if (current_alias_only) {\n        printf("probe-vkexec: current image alias',
  '    if (storage_alignment) {\n        printf("probe-vkexec: physical SSBO alignment %s (%ld validation errors)\\n", bad || errors ? "FAILED" : "passed", errors);\n'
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
j={"label":"Native writable storage with actual physical offset 4096 under logical SSBO alignment 8192",
   "chain":[{"directory":base.name,"exe_sha256":verified["exe_sha256"],"archive_sha256":verified["archive_sha256"]}],
   "files":rows,"recompile":[n],"patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(j,indent=2)+"\n")
for n in ("run_correctness.py","fg_companion.py","resource-path-game-stage.json"):shutil.copy2(base/n,dest/n)
p=(base/"run_probe.py").read_text()
edits=[
 ('parser.add_argument("--graphics-device-pointer", action="store_true")',
  'parser.add_argument("--graphics-device-pointer", action="store_true")\nparser.add_argument("--storage-alignment", choices=("import","mirror"))'),
 ('    ("present-only",',
  '    ("ordered-ubo-" + str(options.storage_alignment), options.storage_alignment, "PROBE_STORAGE_ALIGNMENT", "probe-vkexec: physical SSBO alignment passed"),\n    ("present-only",'),
 ('if options.bc_only:',
  'if options.storage_alignment:\n    settings.update(PROBE_STORAGE_ALIGNMENT="2" if options.storage_alignment == "mirror" else "1", MEMORY=options.storage_alignment, VK_SSBO_ALIGN="8192", FEEDBACK="0")\nif options.bc_only:'),
 ('        if options.graphics_device_pointer:',
  '        if options.storage_alignment:\n'
  '            meta["native_checks_passed"] &= all(f"physical SSBO alignment round {i} verified 16 guest, 15 shader and 15 transfer words; 192 guards" in text for i in range(3))\n'
  '            meta["native_checks_passed"] &= f"physical SSBO {options.storage_alignment} aligned provider checked baseline, zero-work writer and actual ordered writer with raw CPU change" in text\n'
  '        if options.graphics_device_pointer:')]
for a,b in edits:
    assert p.count(a)==1,a
    p=p.replace(a,b)
(dest/"run_probe.py").write_text(p)
print(dest,j["patch_sha256"])

