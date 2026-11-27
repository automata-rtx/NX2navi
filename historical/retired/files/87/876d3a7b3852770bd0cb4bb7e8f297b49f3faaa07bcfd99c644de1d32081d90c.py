import argparse, difflib, hashlib, json, pathlib, shutil
parser = argparse.ArgumentParser()
parser.add_argument("mode", choices=("regional", "sample"))
args = parser.parse_args()
root = pathlib.Path(__file__).resolve().parents[2]
candidate = root / "build" / ("diagnostic-next7-current-alias-" + args.mode)
dest = root / "build" / (candidate.name + "-numeric")
dest.mkdir(exist_ok=True)
sha = lambda data: hashlib.sha256(data).hexdigest()
name = "runtime/vk_exec_probe.c"
raw = (candidate / "archive-overlay" / name).read_bytes()
j = json.loads((candidate / "diagnostic.json").read_text())
assert sha(raw) == j["files"][name]["result"]
f = json.loads((candidate / "checkpoint-verification.json").read_text())
chain = j["chain"] + [{"directory":candidate.name,"exe_sha256":f["exe_sha256"],"archive_sha256":f["archive_sha256"]}]
ending = b"\r\n" if b"\r\n" in raw else b"\n"
after = raw.replace(b"\r\n", b"\n")
old = b'    const int current_alias = rt_knob("PROBE_CURRENT_IMAGE_ALIAS", "0");\n'
new = b'    const char *alias_config = cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS");\n    const int current_alias = alias_config ? atoi(alias_config) : 0;\n'
assert after.count(old) == 1
after = after.replace(old, new)
if args.mode == "regional":
    old = b'    printf("probe-vkexec: current image alias preserved'
    assert after.count(old) == 1
    after = after.replace(old, b'''    if (partial) {
        printf("probe-vkexec: actual alias box %dx%d at (%d,%d) of %ux%u\\n",
               new_extent.width, new_extent.height, new_extent.xoffset, new_extent.yoffset,
               (unsigned)newer.d.width, (unsigned)newer.d.height);
    }
''' + old)
after = after.replace(b"\n", ending)
target = dest / "archive-overlay" / name
target.parent.mkdir(parents=True, exist_ok=True)
target.write_bytes(after)
patch = "".join(difflib.unified_diff(raw.decode().splitlines(keepends=True), after.decode().splitlines(keepends=True),
                                     "a/" + name, "b/" + name)).encode()
(dest / "reviewed.patch").write_bytes(patch)
for fname in ("run_correctness.py","fg_companion.py","resource-path-game-stage.json"):
    shutil.copy2(candidate / fname, dest / fname)
run = (candidate / "run_probe.py").read_text()
if args.mode == "regional":
    line = "        if options.graphics_device_pointer:\n"
    assert run.count(line) == 1
    run = run.replace(line, '        if options.current_image_alias == 2:\n'
                            '            meta["native_checks_passed"] &= "actual alias box 16x8 at (5,3) of 32x16" in text\n' + line)
(dest / "run_probe.py").write_text(run)
j = {"label":"Use numeric alias probe selection and assert selected " + args.mode + " witness",
     "chain":chain,"files":{name:{"original":sha(raw),"result":sha(after),"payload":str(target)}},
     "recompile":[name],"patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest / "diagnostic.json").write_text(json.dumps(j,indent=2)+"\n")
print(dest, j["patch_sha256"], sha(after))

