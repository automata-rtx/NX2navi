from hashlib import sha256
import json
from pathlib import Path
from zipfile import ZipFile


here = Path(__file__).resolve().parent
baseline = here.parent / "resource-core-hybrid-10b"
proof = json.loads((baseline / "verified-build.json").read_text())
manifest_path = baseline / "input-manifest.json"
archive_path = baseline / "source-overlay.zip"
assert proof["sha256"] == "b7affc9704bfd480ef41c9cc361202340b93df302f1f73949c33274d0c9614df"
assert sha256(manifest_path.read_bytes()).hexdigest() == proof["input_manifest_sha256"]
assert sha256(archive_path.read_bytes()).hexdigest() == proof["archive_sha256"]
manifest = json.loads(manifest_path.read_text())


def once(text, before, after):
    if text.count(before) != 1:
        raise ValueError(f"Unexpected original source anchor: {before!r}")
    return text.replace(before, after, 1)


def fragment(name):
    return (here / name).read_text(encoding="utf-8").strip()


names = ("memory.c", "vk_memory.c", "vk_regular_buffer.h", "vk_regular_buffer_draw.inc")
with ZipFile(archive_path) as sources:
    inputs = {}
    for name in names:
        path = "runtime/" + name
        if path in manifest["source_overlay"]:
            data = sources.read(path)
            expected = manifest["source_overlay"][path]
        else:
            data = (baseline / "baseline" / path).read_bytes()
            expected = manifest["effective_source_inputs"][path]
        assert sha256(data).hexdigest() == expected, name
        inputs[name] = data

memory = once(inputs["memory.c"].decode(), "void mem_read_release(void) { plat_mutex_unlock_shared(&lock); }",
              "void mem_read_release(void) { plat_mutex_unlock_shared(&lock); }\n\n" + fragment("host_mapping_hold.inc"))
mirror = inputs["vk_memory.c"].decode()
start = mirror.index("// A selected mirror can contain later or unpublished GPU bytes.")
end = mirror.index("VkBuffer vk_mem_guest_twin(", start)
mirror = mirror[:start] + fragment("host_origin.inc") + "\n\n" + mirror[end:]
mirror = once(mirror, "if (r->wb_kept) continue;", "if (__atomic_load_n(&r->wb_kept, __ATOMIC_ACQUIRE)) continue;")
mirror = once(mirror, "r->wb_kept = 1;", "__atomic_store_n(&r->wb_kept, 1, __ATOMIC_RELEASE);")

header = inputs["vk_regular_buffer.h"].decode()
header = once(header, "typedef struct {\n    RcRegistryPosition position;", """typedef enum {
    REGULAR_CPU_UNAVAILABLE,
    REGULAR_CPU_IMPORT,
    REGULAR_CPU_MIRRORED_IMPORT
} VkRegularCpuOrigin;

typedef struct {
    RcRegistryPosition position;""")
header = once(header, "    VkRegularBufferStorage storage_kind;", "    VkRegularBufferStorage storage_kind;\n    VkRegularCpuOrigin origin;")
header = once(header, "int vk_regular_raw_origin(uint64_t address, uint64_t size, const VkMemSpan *span);", """VkRegularCpuOrigin vk_regular_cpu_origin(uint64_t address, uint64_t size, const VkMemSpan *span);
int mem_regular_read_hold(uint64_t address, uint64_t size);
void mem_regular_read_release(void);""")

buffers = inputs["vk_regular_buffer_draw.inc"].decode()
start = buffers.index("static int regular_frozen(")
end = buffers.index("static int regular_raw_extent(", start)
buffers = buffers[:start] + buffers[end:]
start = buffers.index("static int regular_raw_capture(")
end = buffers.index("static int regular_raw_input(", start)
buffers = buffers[:start] + fragment("host_input.inc") + "\n\n" + buffers[end:]
buffers = once(buffers, "    uint64_t topology = vk_mem_gen();\n", "")
buffers = once(buffers, ".role = role, .provider = REGULAR_BUFFER_RAW_CAPTURE, .topology = topology,",
               ".role = role, .provider = REGULAR_BUFFER_RAW_CAPTURE,")
buffers = once(buffers, "    // Keep these bytes across an allocation retry.",
               "    const char *reason;\n    if (!regular_cpu_read_select(&read, span, &reason)) return 0;\n\n"
               "    // Keep these bytes across an allocation retry.")
buffers = once(buffers, "    int captured = regular_raw_capture(&read, span, payload);\n    if (captured) {",
               """    const uint8_t *original = regular_cpu_read_hold(&read, &reason);
    if (original) {
        memcpy(payload, original, (size_t)bytes);
        mem_regular_read_release();""")
buffers = once(buffers, "    return captured;", "    return original != NULL;")
start = buffers.index("    RcRegistry *registry = rc_registry_runtime();", buffers.index("static int regular_index_input("))
end = buffers.index("    uint16_t inline_payload", start)
buffers = buffers[:start] + """    VkRegularBufferRead read = {.position = vk_exec_resource_position(), .address = address, .bytes = bytes,
        .role = REGULAR_BUFFER_INDEX, .provider = REGULAR_BUFFER_RAW_CAPTURE, .index_type = VK_INDEX_TYPE_UINT16,
        .slot = NVN_INDEX_TYPE_UNSIGNED_BYTE, .restart = (uint32_t)restart};
    const char *reason;
    if (!regular_cpu_read_select(&read, span, &reason)) return regular_index_decline(address, bytes, reason, span);

""" + buffers[end:]
start = buffers.index("    // Preserve the existing semantics of the single widening read.")
end = buffers.index("        read.descriptor.range = expanded;", start)
buffers = buffers[:start] + """    // Widen once at the original cut. The owned output survives native scratch admission and CPU changes.
    const uint8_t *original = regular_cpu_read_hold(&read, &reason);
    if (original) {
        regular_index_widen(payload, original, bytes, restart);
        mem_regular_read_release();
""" + buffers[end:]
buffers = once(buffers, 'return captured || regular_index_decline(address, bytes, "original-mapping-or-cut-changed", span);',
               "return original || regular_index_decline(address, bytes, reason, span);")
buffers = once(buffers, '"offset=%llu range=%llu index_type=%u restart=%u",',
               '"offset=%llu range=%llu index_type=%u restart=%u cpu_origin=%s",')
buffers = once(buffers, "(unsigned)read->index_type, read->restart);",
               "(unsigned)read->index_type, read->restart,\n"
               '            read->origin == REGULAR_CPU_MIRRORED_IMPORT ? "mirrored-import" :\n'
               '                read->origin == REGULAR_CPU_IMPORT ? "import" : "captured");')

outputs = {"memory.c": memory, "vk_memory.c": mirror, "vk_regular_buffer.h": header, "vk_regular_buffer_draw.inc": buffers}
out = here / "host-source/runtime"
out.mkdir(parents=True, exist_ok=True)
for name, text in outputs.items():
    (out / name).write_text(text, encoding="utf-8", newline="")
hashes = lambda leaf, source: {"runtime/" + name: sha256(source(name, value)).hexdigest() for name, value in leaf.items()}
(here / "host-source/source-inputs.json").write_text(json.dumps({"diagnostic": proof["sha256"],
    "inputs": hashes(inputs, lambda name, data: data), "outputs": hashes(outputs, lambda name, _: (out / name).read_bytes())},
    indent=2) + "\n", encoding="utf-8")
