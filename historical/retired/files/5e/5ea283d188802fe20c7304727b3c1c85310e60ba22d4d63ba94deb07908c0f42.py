"""Create the native exact-descriptor witness from the checked frozen source and existing sample probe."""
import argparse
import difflib
import hashlib
import json
import re
import shutil
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--base", default="next-joint-foundation-wide")
parser.add_argument("--out", default="diagnostic-next7-selected-descriptor-native")
args = parser.parse_args()
assert all(re.fullmatch(r"[a-z0-9-]+", label) for label in (args.out, args.base))
root = Path.cwd()
base = root/"build"/args.base
out = root/"build"/args.out
out.mkdir(exist_ok=True)
frozen = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/args.base/"worktree-frozen"
native = Path("D:/NX2NaviPrivateDiagnostics/resource-path-descriptor-witness")
capture = json.loads((base/"live-capture.json").read_text())
verified = json.loads((base/"checkpoint-verification.json").read_text())

def sha(data):
    return hashlib.sha256(data).hexdigest()

bind = """static VkDescriptorSet draw_descriptor_bind_set(VkExec *ex, const VkPipeInfo *info, uint32_t index) {"""
binding_tail = """        grant->set[index] = NULL;
        return cell->set;
    }
    return alloc_set(ex, layout);
}"""
binding_observed = """        grant->set[index] = NULL;
        probe_descriptor_set(ex, info, index, layout, cell->set);
        return cell->set;
    }
    probe_descriptor_set(ex, info, index, layout, VK_NULL_HANDLE);
    return alloc_set(ex, layout);
}"""
sample = "static int test_sample_restore(const GfxBackend *b, uint8_t *guest) {"
first_submit = """    uint64_t fence = b->submit(&handle, 1);
    CHECK(b->fence_wait(fence, UINT64_C(5000000000)), "first actual sampled draw completed");"""
submit_observed = """    const int descriptor_probe = rt_knob("PROBE_SELECTED_DESCRIPTOR_GRANT", "0") == 1;
    if (descriptor_probe) vk_exec_probe_descriptor_arm(program.serial);
    uint64_t fence = b->submit(&handle, 1);
    CHECK(b->fence_wait(fence, UINT64_C(5000000000)), "first actual sampled draw completed");"""
pixel_check = """    CHECK(!memcmp(warm, cold, sizeof warm), "all forced-cold output pixels equal the known warm sampled texels");"""
qualified = """    CHECK(!memcmp(warm, cold, sizeof warm), "all forced-cold output pixels equal the known warm sampled texels");
    if (descriptor_probe) {
        uint64_t granted, late;
        vk_exec_probe_descriptor_finish(&granted, &late);
        printf("probe-vkexec: selected descriptor warm/cold exact %u pixels each; native fragment set grants %llu, late allocations %llu\\n",
               SIDE * SIDE, (unsigned long long)granted, (unsigned long long)late);
        CHECK(granted && !late, "real selected non-push fragment set must consume its exact grant without late allocation");
    }"""
changes = {
    "runtime/vk_exec_draw.c": [
        (bind,(native/"bind-qualification.c").read_text()+bind),
        (binding_tail,binding_observed),
    ],
    "runtime/vk_exec_probe.c": [
        (sample,"void vk_exec_probe_descriptor_arm(uint64_t);\n"
                "void vk_exec_probe_descriptor_finish(uint64_t *, uint64_t *);\n\n"+sample),
        (first_submit,submit_observed),
        (pixel_check,qualified),
    ],
}
files = {}
patch_lines = []
for name, replacements in changes.items():
    before = (frozen/name).read_bytes()
    assert sha(before) == capture["worktree_paths"][name]
    text = before.decode().replace("\r\n","\n")
    for old,new in replacements:
        assert text.count(old) == 1, (name,old)
        text = text.replace(old,new)
    if b"\r\n" in before:
        text = text.replace("\n","\r\n")
    after = text.encode()
    target = out/"archive-overlay"/name
    target.parent.mkdir(exist_ok=True,parents=True)
    target.write_bytes(after)
    files[name] = {"original":sha(before),"result":sha(after),"payload":str(target)}
    patch_lines.extend(difflib.unified_diff(before.decode().splitlines(keepends=True),text.splitlines(keepends=True),"a/"+name,"b/"+name))
patch = "".join(patch_lines).encode()
(out/"reviewed.patch").write_bytes(patch)
spec = {
    "label": "Actual non-push fragment descriptor set grant for ordinary warm and restored Vulkan sample",
    "chain": [{"directory":args.base,"exe_sha256":verified["exe_sha256"],"archive_sha256":verified["archive_sha256"]}],
    "files":files,"patch":"reviewed.patch","patch_sha256":sha(patch),"recompile":list(changes),"private_artifacts":True,
}
(out/"diagnostic.json").write_text(json.dumps(spec,indent=2)+"\n")
for name in ("terminal_report.py","run_correctness.py","fg_companion.py","resource-path-game-stage.json"):
    shutil.copy2(base/name,out/name)
runner = (base/"run_probe.py").read_text()
runner_edits = [
    ('parser.add_argument("--storage-first-write", action="store_true")',
     'parser.add_argument("--storage-first-write", action="store_true")\nparser.add_argument("--selected-descriptor-grant", action="store_true")'),
    ('    ("present-only",',
     '    ("selected-descriptor-grant", options.selected_descriptor_grant, "PROBE_SAMPLE_RESTORE", "probe-vkexec: ordered sample restore passed"),\n    ("present-only",'),
    ('if options.bc_only:',
     'if options.selected_descriptor_grant:\n    settings.update(PROBE_SELECTED_DESCRIPTOR_GRANT="1", FEEDBACK="0")\nif options.bc_only:'),
    ('        if options.storage_first_write:',
     '        if options.selected_descriptor_grant:\n'
     '            meta["native_checks_passed"] &= (re.search(r"selected non-push fragment set 1 consumed grant scene \\d+ operation \\d+ layout \\S+ set \\S+", text) is not None and\n'
     '                re.search(r"selected descriptor warm/cold exact 1024 pixels each; native fragment set grants [1-9]\\d*, late allocations 0", text) is not None and\n'
     '                "retained direct sampled texture restored once and rendered 1024 exact warm/cold pixels" in text)\n'
     '        if options.storage_first_write:'),
]
for old,new in runner_edits:
    assert runner.count(old) == 1, old
    runner = runner.replace(old,new)
target = out/"run_probe.py"
compile(runner,str(target),"exec")
target.write_text(runner)
print(out, sha(patch))
