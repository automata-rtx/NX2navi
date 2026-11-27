"""Stage an enabled-only bounded graphics failure trace from an immutable checkpoint."""
import argparse
import difflib
import hashlib
import json
from pathlib import Path
import re
import shutil

repo = Path.cwd()
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("baseline", nargs="?", default="next-joint-position-qualified-native")
parser.add_argument("diagnostic", nargs="?", default="diagnostic-next7-graphics-preparation-terminal")
args = parser.parse_args()
base = repo / "build" / args.baseline
dest = repo / "build" / args.diagnostic
store = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")
frozen = store / base.name / "worktree-frozen"
capture = json.loads((base / "live-capture.json").read_text())
verified = json.loads((base / "checkpoint-verification.json").read_text())


def sha(data):
    return hashlib.sha256(data).hexdigest()


def replace_one(source, before, after):
    assert source.count(before) == 1, before
    return source.replace(before, after)


def function_bounds(source, function, types):
    pattern = re.compile(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\x27(?:\\.|[^\x27\\])*\x27', re.S)
    masked = pattern.sub(lambda m: "".join("\n" if c == "\n" else " " for c in m.group()), source)
    matches = list(re.finditer(r"(?m)^(?:static )?(?:inline )?(?:" + types + r")\s*"
                      + function + r"\s*\([^;{}]*\)\s*\{", masked))
    assert len(matches) == 1, (function, matches)
    sig = matches[0]
    depth = 1
    for token in re.finditer(r"[{}]", masked[sig.end():]):
        depth += 1 if token.group() == "{" else -1
        if not depth:
            return sig.start(), sig.end() - 1, sig.end() + token.end(), masked
    raise RuntimeError(function)


def add_notes(body, notes):
    for point, note in notes:
        assert body.count(point) == 1, point
        at = body.index(point) + len(point)
        body = body[:at] + "\n" + note + body[at:]
    return body


def trace_returns(source, rules, observations):
    edits = []
    for name, good in rules.items():
        _, start, end, masked = function_bounds(source, name,
            r"VkExecGraphicsResult|VkExecGraphicsPassResult|VkTextureSampleStatus|RcRegistryResult|int")
        body = source[start:end]
        for match in reversed(list(re.finditer(r"\breturn\s+([^;]+);", masked[start:end]))):
            value = body[match.start(1):match.end(1)].strip()
            line = source.count("\n", 0, start + match.start()) + 1
            trace = f'return vk_exec_graphics_trace_result("{name}", {line}, ({value}), {good});'
            body = body[:match.start()] + trace + body[match.end():]
        body = add_notes(body, observations.get(name, ()))
        edits.append((start, end, body))
    for start, end, body in sorted(edits, reverse=True):
        source = source[:start] + body + source[end:]
    return source


EVENTS = r"""
enum { GRAPHICS_TRACE_LIMIT = 64 };
typedef struct GraphicsTraceEvent {
    const char *gate;
    uint64_t values[4];
    unsigned line;
    int result;
} GraphicsTraceEvent;

static _Thread_local struct {
    GraphicsTraceEvent events[GRAPHICS_TRACE_LIMIT], first;
    unsigned total, attempts;
    uint64_t scene, operation;
    uint32_t opcode;
    int active;
    char shaders[4][65];
} graphics_trace;

static void graphics_trace_start(uint64_t scene, uint64_t operation, uint32_t opcode) {
    if (!cfg_bool("NX2NAVI_GRAPHICS_PREP_TRACE")) {
        graphics_trace.active = 0;
        return;
    }
    if (graphics_trace.scene != scene || graphics_trace.operation != operation || graphics_trace.opcode != opcode) {
        memset(&graphics_trace, 0, sizeof graphics_trace);
        graphics_trace.scene = scene;
        graphics_trace.operation = operation;
        graphics_trace.opcode = opcode;
    }
    graphics_trace.active = 1;
}

void vk_exec_graphics_trace_note(const char *gate, uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    if (graphics_trace.active)
        graphics_trace.events[graphics_trace.total++ % GRAPHICS_TRACE_LIMIT] =
            (GraphicsTraceEvent){.gate = gate, .values = {a, b, c, d}};
}

int vk_exec_graphics_trace_result(const char *gate, unsigned line, int result, int ready) {
    if (graphics_trace.active && result != ready) {
        GraphicsTraceEvent event = {.gate = gate, .line = line, .result = result};
        if (!graphics_trace.first.gate) graphics_trace.first = event;
        graphics_trace.events[graphics_trace.total++ % GRAPHICS_TRACE_LIMIT] = event;
    }
    return result;
}

static void graphics_trace_shader(unsigned role, const GfxShader *shader) {
    if (!graphics_trace.active || role >= 4) return;
    char *key_text = graphics_trace.shaders[role];
    const uint8_t *key = shader ? gfx_shader_key(shader) : NULL;
    if (!key) return;
    for (unsigned i = 0; i < 32; i++) snprintf(key_text + 2 * i, 3, "%02x", key[i]);
}

static void graphics_trace_event(const char *kind, const GraphicsTraceEvent *event) {
    rt_log("vk: graphics trace %s %s source-line %u result %d operands %#llx/%#llx/%#llx/%#llx",
           kind, event->gate, event->line, event->result, (unsigned long long)event->values[0],
           (unsigned long long)event->values[1], (unsigned long long)event->values[2],
           (unsigned long long)event->values[3]);
}
"""
FINISH = r"""
void vk_exec_graphics_trace_finish(const VkExec *ex, uint32_t opcode, uint64_t operation) {
    if (!cfg_bool("NX2NAVI_GRAPHICS_PREP_TRACE") || graphics_trace.scene != ex->fence ||
        graphics_trace.opcode != opcode || graphics_trace.operation != operation) return;
    uint64_t program = ex->prog ? ex->prog->serial : 0;
    rt_log("vk: graphics trace terminal scene %llu op %u original %llu program %llu attempts %u "
           "VS %s FS %s TASK %s MESH %s",
           (unsigned long long)ex->fence, opcode, (unsigned long long)operation, (unsigned long long)program,
           graphics_trace.attempts, graphics_trace.shaders[0], graphics_trace.shaders[1],
           graphics_trace.shaders[2], graphics_trace.shaders[3]);
    if (graphics_trace.first.gate) graphics_trace_event("first", &graphics_trace.first);
    unsigned start = graphics_trace.total > GRAPHICS_TRACE_LIMIT ? graphics_trace.total - GRAPHICS_TRACE_LIMIT : 0;
    for (unsigned i = start; i < graphics_trace.total; i++)
        graphics_trace_event("event", &graphics_trace.events[i % GRAPHICS_TRACE_LIMIT]);
}
"""

draw_rules = dict.fromkeys("""
    graphics_indirect_select graphics_byte_index_select graphics_arguments graphics_prepare_index_mirror
    graphics_vertices_select graphics_stage_select graphics_sample_admit graphics_restore_sample
    graphics_prepare_alias_samples graphics_stage_samples graphics_feedback_select graphics_device_pointers_prepare
    device_shader_pointers_prepare graphics_pipeline_ready graphics_pool_restore_member graphics_pool_missing
    graphics_pool_alias_prepare vk_exec_pool_prepare_info graphics_required_device_inputs graphics_pool_capture_indices
    graphics_pool_prepare_selected graphics_pool_prepare graphics_scratch_ready graphics_standins_ready
    draw_descriptor_grant_prepare graphics_phase_descriptors_ready graphics_descriptors_ready graphics_load_peers_prepare
    vk_exec_storage_phase_prepare selected_storage_writers_prepare graphics_draw_select vk_exec_graphics_draw_prepare
    mfb_transform_ready mfb_compute_ready mfb_provider_ready mfb_final_select mfb_storage_phase_ready
    mfb_task_pointer_prepare mfb_device_pointers_prepare mfb_dependencies_ready mfb_draw_prepare
    mfb_scratch_cohort_ready mfb_late_scratch_ready
""".split(), "VK_EXEC_GRAPHICS_READY")
draw_rules.update(graphics_compat_pool_prepare="VK_EXEC_GRAPHICS_COMPAT", vk_exec_graphics_draw_current="1",
                  selected_storage_plan="0")
draw_observations = {
    "graphics_arguments": [
        ("RcRegistryResult selected = vk_mem_span_native_input(d->ibuf, bytes, 0, &draw->index, &draw->index_hold);",
         '                vk_exec_graphics_trace_note("index span", selected, d->ibuf, bytes, draw->index.offset);')],
    "graphics_prepare_index_mirror": [
        ("RcRegistryResult result = vk_mem_span_prepare_native_input(index->ibuf, bytes, 0, policy, &selected, &capture);",
         '    vk_exec_graphics_trace_note("index mirror", result, index->ibuf, bytes, policy);')],
    "graphics_stage_select": [
        ("    *out = stage.shader;",
         '    graphics_trace_shader(st == NVN_STAGE_VS ? 0 : st == NVN_STAGE_FS ? 1 : st == NVN_STAGE_TASK ? 2 : 3, *out);')],
    "graphics_stage_samples": [
        ("                    graphics_select_sample_locked(logical, flags, &sample, &alias, &alias_shape, &alias_failure);",
         '                if (status != VK_TEXTURE_SAMPLE_READY && status != VK_TEXTURE_SAMPLE_ABSENT) {\n'
         '                    vk_exec_graphics_trace_note("sample role/status/handle/registration", nvn_stage, status, handle, sample.registration);\n'
         '                    if (alias_failure.status)\n'
         '                        vk_exec_graphics_trace_note("alias phase/status/mapping/backing", alias_failure.phase, alias_failure.status,\n'
         '                                                   alias_failure.receiver.mapping, alias_failure.receiver.range.backing);\n'
         '                }')],
    "graphics_pipeline_ready": [
        ("    compiler.result = vk_pipeline_graphics_prepare(&draw->state, 0, &draw->wait, &draw->use, &compiler.failure);",
         '    if (compiler.result != VK_GRAPHICS_READY) vk_exec_graphics_trace_note("pipeline result/VkResult/layout",\n'
         '        compiler.result, (uint64_t)(int64_t)compiler.failure.error, draw->state.feedback, draw->state.samples);')],
    "draw_descriptor_grant_prepare": [
        ("            VkResult result = draw_descriptor_set_claim(grant->owner, layout, ordered, &grant->set[i], &wait);",
         '            if (result != VK_SUCCESS) vk_exec_graphics_trace_note("descriptor set/result/layout/fence", i,\n'
         '                (uint64_t)(int64_t)result, (uintptr_t)layout, grant->owner->fence);')],
    "selected_storage_writers_prepare": [
        ("        int match = selected_storage_plan(ex, &info->bindings[i], &candidate, ordered);",
         '        if (match) vk_exec_graphics_trace_note("storage writer classification", (uint64_t)(int64_t)match,\n'
         '            ((uint64_t)info->bindings[i].stage << 32) | info->bindings[i].binding,\n'
         '            candidate.mapping.address, candidate.native.mirror_incarnation);')],
}


def edit_draw(source):
    source = trace_returns(source, draw_rules, draw_observations)
    anchor = "static _Thread_local DrawDescriptorGrant *descriptor_binding_grant;"
    source = replace_one(source, anchor, anchor+"\n"+EVENTS)
    anchor = "static _Thread_local VkExecGraphicsDraw *graphics_current;"
    source = replace_one(source, anchor, FINISH+"\n"+anchor)
    name = "vk_exec_graphics_draw_prepare"
    sig, start, end, _ = function_bounds(source, name, "VkExecGraphicsResult")
    original = source[sig:start]
    impl = original.replace(name, "trace_graphics_draw_prepare_impl")
    wrapper = original + r"""{
    graphics_trace_start(ex->fence, ex->resource_op, opcode);
    if (graphics_trace.active) {
        graphics_trace.attempts++;
        vk_exec_graphics_trace_note("attempt ordered/previous-prefix/provisional", ordered,
                                    attempted.scene, attempted.ordinal, vk_exec_resource_position().ordinal);
        if (opcode == OP_DRAW_IDX) {
            const p_draw_idx *index = payload;
            vk_exec_graphics_trace_note("index address/count/type/primitive", index->ibuf,
                                        index->count, index->itype, index->prim);
        }
    }
    VkExecGraphicsResult result = trace_graphics_draw_prepare_impl(ex, opcode, payload, ordered, attempted, pending, out);
    if (graphics_trace.active && *out) {
        const VkExecGraphicsDraw *draw = *out;
        vk_exec_graphics_trace_note("selected compatibility/mesh/pass/bindings", draw->compatibility, draw->mesh,
                                     draw->pass != NULL, draw->use.info ? draw->use.info->n_bindings : 0);
        vk_exec_graphics_trace_note("selected registration/direct samples/pool grant/pointers", draw->registration,
                                     draw->sample_count, draw->pool_grant != NULL, draw->pointer_count);
        if (draw->failure.owner)
            vk_exec_graphics_trace_note("typed owner/reason/detail/role-slot", draw->failure.owner,
                draw->failure.reason, (uint64_t)(int64_t)draw->failure.detail,
                ((uint64_t)draw->failure.role << 32) | draw->failure.slot);
    }
    graphics_trace.active = 0;
    return result;
}
"""
    source = source[:sig] + "static " + impl + source[start:end] + "\n\n" + wrapper + source[end:]
    enter_begin, _, enter_end, _ = function_bounds(source, "vk_exec_graphics_draw_enter", r"VkExecGraphicsDraw \*")
    enter = source[enter_begin:enter_end]
    enter = replace_one(enter, "    graphics_current = draw;",
        """    graphics_current = draw;
    if (draw) graphics_trace_start(draw->scene, draw->read_position.ordinal / 2, draw->opcode);
    else graphics_trace.active = 0;""")
    source = source[:enter_begin] + enter + source[enter_end:]

    sig, start, end, _ = function_bounds(source, "prepare_draw_phase", "int")
    phase = source[start:end]
    phase = replace_one(phase, "    VkPipeState s = ex->pipe;\n    s.vs = vs, s.fs = fs, s.ts = ts;",
        """    graphics_trace_shader(mesh ? 3 : 0, vs);
    graphics_trace_shader(1, fs);
    graphics_trace_shader(2, ts);
    VkPipeState s = ex->pipe;
    s.vs = vs, s.fs = fs, s.ts = ts;""")
    phase = replace_one(phase, """        if (result == VK_EXEC_GRAPHICS_READY && !flat_needed)
            result = graphics_pool_prepare(ex, draw, 1, prepare != NULL,
                                           prepare ? prepare->attempted : (RcRegistryPosition){0},
                                           prepare ? prepare->pending : NULL, 0);""",
        """        const char *component = "compatibility pipeline";
        if (result == VK_EXEC_GRAPHICS_READY && !flat_needed) {
            component = "compatibility pool";
            result = graphics_pool_prepare(ex, draw, 1, prepare != NULL,
                                           prepare ? prepare->attempted : (RcRegistryPosition){0},
                                           prepare ? prepare->pending : NULL, 0);
        }""")
    phase = replace_one(phase, "        if (result == VK_EXEC_GRAPHICS_READY) result = graphics_scratch_ready(ex, draw, 1);",
        """        if (result == VK_EXEC_GRAPHICS_READY) {
            component = "compatibility scratch";
            result = graphics_scratch_ready(ex, draw, 1);
        }
        vk_exec_graphics_trace_result(component, __LINE__, result, VK_EXEC_GRAPHICS_READY);""")
    source = source[:start] + phase + source[end:]
    return source


def edit_exec(source):
    source = trace_returns(source, {
        "vk_exec_graphics_pass_capture_seeded": "VK_EXEC_GRAPHICS_PASS_READY",
        "vk_exec_graphics_pass_capture_reopen": "VK_EXEC_GRAPHICS_PASS_READY",
        "vk_exec_graphics_pass_attachment_peers": "1",
        "vk_exec_graphics_pass_attachment_read": "1",
    }, {})
    line = '    rt_log("vk: required graphics preparation failed: %s (op %u, submission %llu, operation %llu)", reason, opcode,'
    source = replace_one(source, line, "    vk_exec_graphics_trace_finish(ex, opcode, operation);\n"+line)
    return source


def edit_texture(source):
    header = '#include "vk_exec.h"'
    if header not in source:
        source = replace_one(source, '#include "vk.h"', '#include "vk.h"\n' + header)
    return trace_returns(source, {
        "image_alias_capture_sources": "1",
        "image_alias_read_capture_locked": "1",
        "vk_texture_alias_sample_capture_locked": "1",
        "vk_texture_alias_sample_current_locked": "1",
    }, {})


def edit_header(source):
    anchor = "const VkExecPreparationFailure *vk_exec_graphics_failure(const VkExecGraphicsDraw *);"
    return replace_one(source, anchor, anchor + """
void vk_exec_graphics_trace_note(const char *, uint64_t, uint64_t, uint64_t, uint64_t);
int vk_exec_graphics_trace_result(const char *, unsigned, int, int);
void vk_exec_graphics_trace_finish(const VkExec *, uint32_t, uint64_t);""")


file_edits = {
    "runtime/vk_exec_draw.c": edit_draw,
    "runtime/vk_exec.c": edit_exec,
    "runtime/vk_exec.h": edit_header,
    "runtime/vk_texture.c": edit_texture,
}
patches, files, recompile = [], {}, []
for name, edit in file_edits.items():
    original = (frozen / name).read_bytes()
    assert sha(original) == capture["worktree_paths"][name]
    text = original.decode().replace("\r\n", "\n")
    modified = edit(text)
    assert text != modified
    if b"\r\n" in original:
        modified = modified.replace("\n", "\r\n")
    staged = dest / "archive-overlay" / name
    staged.parent.mkdir(parents=True, exist_ok=True)
    staged.write_bytes(modified.encode())
    patches.extend(difflib.unified_diff(original.decode().splitlines(keepends=True),
                    modified.splitlines(keepends=True), "a/"+name, "b/"+name))
    files[name] = {"original": sha(original), "result": sha(modified.encode()), "payload": str(staged)}
    if name.endswith(".c"):
        recompile.append(name)
patch = "".join(patches).encode()
(dest / "reviewed.patch").write_bytes(patch)
spec = {"label": "Bounded terminal graphics preparation trace, selection and compatibility recording",
        "chain": [{"directory": base.name, "exe_sha256": verified["exe_sha256"],
                   "archive_sha256": verified["archive_sha256"]}],
        "files": files, "recompile": recompile, "patch": "reviewed.patch", "patch_sha256": sha(patch),
        "private_artifacts": True}
(dest / "diagnostic.json").write_text(json.dumps(spec, indent=2)+"\n")
for filename in ("run_correctness.py", "fg_companion.py", "resource-path-game-stage.json", "terminal_report.py"):
    shutil.copy2(base / filename, dest / filename)
runner = dest / "run_correctness.py"
source = runner.read_text()
anchor = 'r"probe graphics|graphics sample revalidation'
source = replace_one(source, anchor, 'r"graphics trace|probe graphics|graphics sample revalidation')
anchor = '    env = {k: v for k, v in os.environ.items() if not k.startswith("NX2NAVI_")}'
source = replace_one(source, anchor, '    settings["GRAPHICS_PREP_TRACE"] = "1"\n' + anchor)
compile(source, str(runner), "exec")
runner.write_text(source)
print(dest, sha(patch))
