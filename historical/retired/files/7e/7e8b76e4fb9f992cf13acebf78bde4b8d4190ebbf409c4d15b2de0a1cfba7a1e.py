"""Retire both surviving admissions of an exact filled buffer at its real queue point."""
from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
TESTED = HERE.with_name("resource-core-hybrid-area-part-transfer-safe")
OUT = HERE.with_name("resource-core-hybrid-area-part-buffer-complete")


def one(text, text_before, text_after):
    assert text.count(text_before) == 1, text_before
    return text.replace(text_before, text_after)


def effects(text):
    text = one(text, "    int reflected_writes_matched;",
               "    int reflected_writes_matched, exact_fill_prefix;")
    text = one(text, "static int raw_prefix_claim(const EffectClaim *claim) {\n"
                     "    if (claim->kind != RC_REGISTRY_BUFFER || claim->descriptor.mapping || !claim->ticket.id ||",
                     "static int buffer_prefix_claim(const EffectClaim *claim, int include_normalized) {\n"
                     "    if (claim->kind != RC_REGISTRY_BUFFER || (claim->descriptor.mapping && !include_normalized) || !claim->ticket.id ||")
    text = one(text, "if (raw_prefix_claim(claim) ||", "if (buffer_prefix_claim(claim, 0) ||")
    text = one(text, "static int raw_prefix_ready(void *arg, uint64_t epoch, uint64_t point) {",
        """void resource_effects_record_fill_part(ResourceCommandEffects *e) {
    if (e && e == current && e->dispositions && !e->dispositions->next && e->native.emissions &&
        !e->native.untracked && !e->native.mixed) e->exact_fill_prefix = 1;
}

static int buffer_prefix_ready(void *arg, uint64_t epoch, uint64_t point) {""")
    text = one(text, "    return stamp.epoch == epoch && stamp.point && stamp.point <= point;\n}\n\n"
                     "static void detach_raw_prefix_claims(ResourceCommandEffects *e) {",
        """    return stamp.epoch == epoch && stamp.point && stamp.point <= point &&
        (!e->exact_fill_prefix || (e->native.epoch == stamp.epoch && e->native.recording.part == stamp.part));
}

static void detach_buffer_prefix_claims(ResourceCommandEffects *e) {""")
    text = one(text, "if (!raw_prefix_claim(claim))", "if (!buffer_prefix_claim(claim, e->exact_fill_prefix))")
    text = one(text, "            prefix->emitted = 1;\n            prefix->dispositions = copy;",
                     "            prefix->emitted = 1;\n"
                     "            prefix->exact_fill_prefix = e->exact_fill_prefix;\n"
                     "            prefix->native = e->native;\n"
                     "            prefix->dispositions = copy;")
    text = one(text, "prefix, raw_prefix_ready, writers", "prefix, buffer_prefix_ready, writers")
    return one(text, "    detach_raw_prefix_claims(e);", "    detach_buffer_prefix_claims(e);")


def draw(text):
    text = one(text, "        (resource_effects_is_opaque(d->commands) || d->gpa)) {",
                     "        (resource_effects_is_opaque(d->commands) || d->gpa || d->opcode == OP_CLEAR_BUF)) {")
    return one(text, "        if (part && exact_command && part == active_part) {\n"
                     "            resource_effects_record_opaque_part(emitted_native.recording, d->possible_linear_writes);",
        """        if (part && exact_command && part == active_part) {
            if (d->opcode == OP_CLEAR_BUF) resource_effects_record_fill_part(d->commands);
            resource_effects_record_opaque_part(emitted_native.recording, d->possible_linear_writes);""")


def transfer(text):
    text = one(text, "        vkCmdFillBuffer(ex->cb, d.buffer, d.offset, n, p->value);\n"
                     "        vk_exec_graphics_effect_emitted(ex);",
                     "        vkCmdFillBuffer(ex->cb, d.buffer, d.offset, n, p->value);")
    return one(text, "        if (twin) vkCmdFillBuffer(ex->cb, twin, d.offset, n, p->value), ex->recorded++;\n"
                     "        end_gpu_write(ex, write);",
                     "        if (twin) vkCmdFillBuffer(ex->cb, twin, d.offset, n, p->value), ex->recorded++;\n"
                     "        vk_exec_graphics_effect_emitted(ex);\n        end_gpu_write(ex, write);")


def main():
    proof = json.loads((TESTED / "verified-build.json").read_bytes())
    assert proof["sha256"] == "b6fedaccd95b38d2a161329cb7671211316b8be683e54164eff8e32d8fd13503"
    archive = TESTED / "source-overlay.zip"
    assert sha256(archive.read_bytes()).hexdigest() == proof["archive_sha256"]
    review = json.loads((TESTED / "lane.json").read_bytes())
    assert review["parent_exe_sha256"] == proof["parent_exe_sha256"]
    target = OUT / "lane/runtime"
    target.mkdir(parents=True, exist_ok=True)
    changes = {
        "resource_command_effects.c": effects,
        "resource_command_effects.h": lambda text: one(text, "void resource_effects_release(ResourceCommandEffects *);",
            "void resource_effects_record_fill_part(ResourceCommandEffects *);\n"
            "void resource_effects_release(ResourceCommandEffects *);"),
        "vk_exec_draw.c": draw,
        "vk_exec_xfer.c": transfer,
    }
    with ZipFile(archive) as bundle:
        for name in sorted(set(review["files"]) | {"runtime/" + name for name in changes}):
            raw = bundle.read(name)
            if name in review["files"]:
                assert sha256(raw).hexdigest() == review["files"][name]["sha256"]
            transform = changes.get(Path(name).name)
            data = transform(raw.decode()).encode() if transform else raw
            (OUT / "lane" / name).write_bytes(data)
            review["files"][name] = {"sha256": sha256(data).hexdigest()}
    (OUT / "lane.json").write_text(json.dumps(review, indent=2) + "\n", encoding="utf8")
    fixture = OUT / "focused-native"
    fixture.mkdir(exist_ok=True)
    for name in ("build_driver.py", "patch_probe.py", "probe.inc", "run.py"):
        text = (TESTED / "focused-native" / name).read_text(encoding="utf8")
        if name == "probe.inc":
            text = one(text, '    CHECK(vk_mem_mirror_probe(address), "initialize actual mirrored writable storage");',
                """    CHECK(vk_mem_mirror_probe(address), "initialize actual mirrored writable storage");
    VkMemSpan actual;
    CHECK(vk_mem_resolve(address, bytes, &actual), "resolve the mirrored writing carrier");
    vk_mem_use(&actual);
    CHECK(vk_mem_guest_twin(&actual), "the actual mirrored fills also address the guest twin");""")
            text = one(text, "    unsigned written = 0, guard = 0;",
                """    b->guest_read(address, bytes);
    unsigned written = 0, guard = 0;
    const uint8_t *twin = (const void *)(uintptr_t)address;""")
            text = one(text, '        CHECK(out[i] == expected, "final byte %u got %#x expected %#x", i, out[i], expected);',
                """        CHECK(out[i] == expected, "final byte %u got %#x expected %#x", i, out[i], expected);
        CHECK(twin[i] == expected, "guest twin byte %u got %#x expected %#x", i, twin[i], expected);""")
        elif name == "run.py":
            text = one(text, ">= 12417", ">= 2 * 12417")
            text = one(text, '"MEMORY": "mirror", "FIX_ZERO":',
                             '"MEMORY": "mirror", "GPA_TWIN": "1", "FIX_ZERO":')
        (fixture / name).write_bytes(text.encode())


if __name__ == "__main__":
    main()
