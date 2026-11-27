"""Qualify supported synchronous replay and real presentation-slot custody using existing native probes."""
import difflib,hashlib,json,shutil
from pathlib import Path

repo=Path.cwd()
base=repo/"build/next-joint-foundation-wide"
dest=repo/"build/diagnostic-next7-held-queue-native"
dest.mkdir(exist_ok=True)
frozen=Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/base.name/"worktree-frozen"
capture=json.loads((base/"live-capture.json").read_text())
verified=json.loads((base/"checkpoint-verification.json").read_text())
sha=lambda data:hashlib.sha256(data).hexdigest()
settings=[
("runtime/gfx_present.c",[
('''    completed_source = g_slot_source[slot];
    g_slot_source[slot] = NULL;''',
'''    completed_source = g_slot_source[slot];
    if (completed_source && rt_knob("PROBE_HELD_QUEUE_LIFETIME", "0"))
        rt_log("probe-vkexec: present fence completed slot %u owner %p before frame %llu reuse",
               slot,(void *)completed_source,(unsigned long long)frame);
    g_slot_source[slot] = NULL;'''),
('''    if (!unsent && owner) {
        g_slot_source[slot] = *owner;
        *owner = NULL;
    }''',
'''    if (!unsent && owner) {
        g_slot_source[slot] = *owner;
        if (r == VK_SUCCESS && *owner && rt_knob("PROBE_HELD_QUEUE_LIFETIME", "0"))
            rt_log("probe-vkexec: queued present capture handed to native slot %u owner %p source %p frame %llu",
                   slot,(void *)*owner,(void *)src,(unsigned long long)frame);
        *owner = NULL;
    }'''),
]),
("runtime/vk_exec_probe.c",[
('''    int bad = test_present_frame(b, &t, &source, (const float[]){0.2f, 0.4f, 0.6f, 1.0f}, &w, &h);
    int resized_w''',
'''    int bad = test_present_frame(b, &t, &source, (const float[]){0.2f, 0.4f, 0.6f, 1.0f}, &w, &h);
    if (!bad && rt_knob("PROBE_HELD_QUEUE_LIFETIME", "0")) {
        const float sequence[][4] = {{0.4f, 0.6f, 0.2f, 1.0f}, {0.6f, 0.2f, 0.4f, 1.0f}};
        for (unsigned i=0;i<sizeof sequence/sizeof sequence[0] && !bad;i++)
            bad = test_present_frame(b, &t, &source, sequence[i], &w, &h);
    }
    int resized_w'''),
('''    int present_only = present_probe && !strcmp(present_probe, "1");''',
'''    int present_only = present_probe && !strcmp(present_probe, "1");
    int held_queue = rt_knob("PROBE_HELD_QUEUE_LIFETIME", "0");'''),
('''    if (current_alias_only) {
        bad = test_current_image_alias''',
'''    if (held_queue) {
        bad = test_sync(b, guest, &first, &last);
        if (!bad)
            printf("probe-vkexec: supported queue fences %llu..%llu; %ld ordered completion callbacks and exact guest word\\n",
                   (unsigned long long)first,(unsigned long long)last,ran_now());
        if (!bad) bad = test_present(b, guest, &w, &h);
    } else if (current_alias_only) {
        bad = test_current_image_alias'''),
('''    if (segmented_only) {
        printf("probe-vkexec: ordered segmented buffer transfer''',
'''    if (held_queue) {
        printf("probe-vkexec: held queue lifetime %s (four exact native presents including resize and checked shutdown)\\n",
               bad || errors ? "FAILED" : "passed");
        return !!(bad || errors);
    }
    if (segmented_only) {
        printf("probe-vkexec: ordered segmented buffer transfer'''),
]),
("runtime/mesh_fb_probe.c",[
('''    static uint32_t px[2][CASES][TEX_W * TEX_H];
    int native = c->has_mesh_shader, was = c->mesh_fallback;''',
'''    static uint32_t px[2][CASES][TEX_W * TEX_H];
    int native = c->has_mesh_shader, was = c->mesh_fallback;
    if (rt_knob("PROBE_MFB_CANCEL_BEFORE_SUBMIT", "0")) {
        c->mesh_fallback = 1;
        int failed = draw_picture(b, &pool, &color, cases[0], 1, px[1][0], 0, NULL);
        if (!failed) {
            int drawn = drawn_texels(px[1][0]);
            if (drawn <= TEX_W * TEX_H / 20) failed = 1;
            else printf("probe-meshfb: cancellation control completed %d actual mesh pixels\\n", drawn);
        }
        if (!failed) {
            uint32_t slots = (uint32_t)(vk_meshfb_mesh_words() / 540);
            const MeshDraw bounded = {plain, slots + 1000, 1, {6, 4}, {1, 1, 1, 1}};
            failed = draw_picture(b, &pool, &color, &bounded, 1, NULL, 1, NULL);
        }
        c->mesh_fallback = was;
        b->texture_release(&color);
        b->pool_fini(&pool);
        return failed;
    }'''),
])]
files={}
diff=[]
for name,edits in settings:
    raw=(frozen/name).read_bytes()
    assert sha(raw)==capture["worktree_paths"][name]
    s=raw.decode().replace("\r\n","\n")
    for old,new in edits:
        assert s.count(old)==1,(name,old,s.count(old))
        s=s.replace(old,new)
    if b"\r\n" in raw:s=s.replace("\n","\r\n")
    staged=dest/"archive-overlay"/name
    staged.parent.mkdir(exist_ok=True,parents=True)
    staged.write_bytes(s.encode())
    files[name]={"original":sha(raw),"result":sha(s.encode()),"payload":str(staged)}
    diff.extend(difflib.unified_diff(raw.decode().splitlines(keepends=True),s.splitlines(keepends=True),"a/"+name,"b/"+name))
patch="".join(diff).encode()
(dest/"reviewed.patch").write_bytes(patch)
spec={"label":"Actual supported replay completion, presentation slot custody and mesh command cancellation prior to submit",
      "chain":[{"directory":base.name,"exe_sha256":verified["exe_sha256"],"archive_sha256":verified["archive_sha256"]}],
      "files":files,"recompile":list(files),"patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(spec,indent=2)+"\n")
for n in ("terminal_report.py","run_correctness.py","fg_companion.py","resource-path-game-stage.json"):shutil.copy2(base/n,dest/n)
s=(base/"run_probe.py").read_text()
edits=[
('parser.add_argument("--present-only", action="store_true")',
 'parser.add_argument("--present-only", action="store_true")\nparser.add_argument("--held-queue-lifetime", action="store_true")\n'
 'parser.add_argument("--held-queue-cancel", action="store_true")'),
('    ("present-only",',
 '    ("held-queue-lifetime", options.held_queue_lifetime, "PROBE_HELD_QUEUE_LIFETIME", "probe-vkexec: held queue lifetime passed"),\n'
 '    ("held-queue-cancel", options.held_queue_cancel, "PROBE_MFB_CANCEL_BEFORE_SUBMIT", "probe-meshfb: passed"),\n    ("present-only",'),
('if options.bc_only:',
 'if options.held_queue_lifetime or options.held_queue_cancel:\n'
 '    settings.update(EVENT_ORDER="0", REPLAY_ASYNC="0", REPLAY_PIPE="0", FEEDBACK="0")\nif options.bc_only:'),
('mesh_probe = options.meshfb or options.meshfb_negative or options.meshfb_storage_phases or options.meshfb_task_pointer',
 'mesh_probe = options.meshfb or options.meshfb_negative or options.meshfb_storage_phases or options.meshfb_task_pointer or options.held_queue_cancel'),
('        if options.meshfb_negative:',
 '        if options.held_queue_lifetime:\n'
 '            queued = re.findall(r"queued present capture handed to native slot (\\d+) owner (\\S+) source (\\S+) frame (\\d+)", text)\n'
 '            retired = re.findall(r"present fence completed slot (\\d+) owner (\\S+) before frame (\\d+) reuse", text)\n'
 '            meta["native_checks_passed"] &= (len(queued) == 4 and len({item[2] for item in queued}) == 1 and\n'
 '                any(a == c and b == d and int(f) > int(e) for a,b,_image,e in queued for c,d,f in retired) and\n'
 '                "110 ordered completion callbacks and exact guest word" in text and\n'
 '                "event order across queues off" in text)\n'
 '        if options.held_queue_cancel:\n'
 '            meta["native_checks_passed"] &= ("cancellation control completed" in text and\n'
 '                meta["meshfb_checked_teardown"] and meta["meshfb_canceled_unsubmitted"] and\n'
 '                "event order across queues off" in text)\n'
 '        if options.meshfb_negative:'),
]
for old,new in edits:
    assert s.count(old)==1,(old,s.count(old))
    s=s.replace(old,new)
p=dest/"run_probe.py"
compile(s,str(p),"exec")
p.write_text(s,newline="\n")
print(dest,sha(patch))
