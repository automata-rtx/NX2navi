from hashlib import sha256
import json
from pathlib import Path
import subprocess
from zipfile import ZipFile


here = Path(__file__).resolve().parent
stage = here.parent
manifest_path = stage / "input-manifest.json"
archive_path = stage / "source-overlay.zip"
proof = json.loads((stage / "verified-build.json").read_text())
assert proof["sha256"] == "3daab4f4c9025a6904ccafc43855e6160803c1532318202cae3fd2beb3451722"
assert sha256(manifest_path.read_bytes()).hexdigest() == proof["input_manifest_sha256"]
assert sha256(archive_path.read_bytes()).hexdigest() == proof["archive_sha256"]
manifest = json.loads(manifest_path.read_text())


def once(text, before, after):
    if text.count(before) != 1:
        raise ValueError(f"Unexpected original source anchor: {before!r}")
    return text.replace(before, after, 1)


draw = "runtime/vk_exec_draw.c"
adapter = "runtime/vk_regular_buffer_draw.inc"
with ZipFile(archive_path) as files:
    originals = {name: files.read(name) for name in (draw, adapter)}
assert all(sha256(data).hexdigest() == manifest["source_overlay"][name] for name, data in originals.items())

code = originals[draw].decode()
a = code.index("    VkRegularBufferRead acquired;", code.index("static void op_draw_idx("))
b = code.index("    if (retained) {", a)
code = code[:a] + """    if (!pinned_indices && !vk_mem_resolve(d->ibuf, bytes, &sp))
        return warn_once(W_INDEX, "index buffer %#llx is not backed: draws with it are skipped", (unsigned long long)d->ibuf);
    VkRegularBufferRead acquired;
    int retained = !pinned_indices && d->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE &&
        regular_index_input(ex, d->ibuf, bytes, restart, &sp, &acquired);
""" + code[b:]
code = once(code, "        vk_mem_count(VK_MCLS_SCRATCH, VK_MUSE_IB, acquired.descriptor.range);",
            "        vk_mem_count(sp.cls, VK_MUSE_CPU_READ, bytes);\n"
            "        vk_mem_count(VK_MCLS_SCRATCH, VK_MUSE_IB, acquired.descriptor.range);")
code = once(code, """        for (int i = 0; i < d->count; i++) {
            uint8_t v = ((const uint8_t *)(uintptr_t)d->ibuf)[i];
            ix[i] = restart && v == 0xff ? 0xffff : v;
        }""", "        regular_index_widen(ix, (const uint8_t *)(uintptr_t)d->ibuf, bytes, restart);")

read = originals[adapter].decode()
read = once(read, """static int regular_raw_capture(VkRegularBufferRead *read, const VkMemSpan *span, void *bytes) {
    RcRegistry *registry = rc_registry_runtime();
    const RtGuestLayout *layout = mem_layout();
    const RtRange ranges[] = {layout->heap, layout->alias};
    int confined = 0;
    for (unsigned i = 0; i < sizeof ranges / sizeof ranges[0]; i++) {
        if (read->address >= ranges[i].base && read->address - ranges[i].base < ranges[i].size &&
            read->bytes <= ranges[i].size - (read->address - ranges[i].base)) confined = 1;
    }
    if (!confined ||""", """static int regular_raw_extent(uint64_t address, uint64_t bytes) {
    const RtGuestLayout *layout = mem_layout();
    const RtRange ranges[] = {layout->heap, layout->alias};
    for (unsigned i = 0; i < sizeof ranges / sizeof ranges[0]; i++)
        if (address >= ranges[i].base && address - ranges[i].base < ranges[i].size &&
            bytes <= ranges[i].size - (address - ranges[i].base)) return 1;
    return 0;
}

static int regular_raw_capture(VkRegularBufferRead *read, const VkMemSpan *span, void *bytes) {
    RcRegistry *registry = rc_registry_runtime();
    if (!regular_raw_extent(read->address, read->bytes) ||""")
read = once(read, "uint64_t bytes, uint64_t native_align, VkIndexType type, int widen, int restart,\n"
                  "                             const VkMemSpan *selected, VkRegularBufferRead *out) {",
                  "uint64_t bytes, uint64_t native_align, const VkMemSpan *span, VkRegularBufferRead *out) {")
read = once(read, """    VkMemSpan span;
    if (selected) span = *selected;
    else if (!vk_mem_lookup(address, bytes, &span)) return 0;
    if (role == REGULAR_BUFFER_INDEX && span.offset % native_align) return 0;
""", "")
read = once(read, ".index_type = type, .slot = slot, .restart = (uint32_t)restart};",
                  ".index_type = VK_INDEX_TYPE_MAX_ENUM, .slot = slot};")
read = once(read, "int captured = regular_raw_capture(&read, &span, payload);",
                  "int captured = regular_raw_capture(&read, span, payload);")
read = once(read, "read.descriptor.range = widen ? 2 * bytes : bytes;", "read.descriptor.range = bytes;")
read = once(read, "        if (widen) regular_index_widen(mapped, payload, bytes, restart);\n"
                  "        else memcpy(mapped, payload, (size_t)bytes);",
                  "        memcpy(mapped, payload, (size_t)bytes);")
read = once(read, "align, VK_INDEX_TYPE_MAX_ENUM, 0, 0, span, &read)", "align, span, &read)")
read = once(read, "static int regular_descriptor_raw(",
            (here / "capture.inc").read_text().strip() + "\n\nstatic int regular_descriptor_raw(")

changes = {draw: code.encode(), adapter: read.encode()}
for name, data in changes.items():
    target = here / name
    target.parent.mkdir(exist_ok=True)
    target.write_bytes(data)

vfs = json.loads((stage / "overlay.json").read_text())
for mapping in vfs["roots"]:
    name = "runtime/" + Path(mapping["name"]).name
    if name in changes:
        mapping["external-contents"] = (here / name).as_posix()
vfs_path = here / "syntax-overlay.json"
vfs_path.write_text(json.dumps(vfs, indent=2) + "\n", encoding="utf-8")
command = manifest["compile"]["vk_exec_draw.c"].copy()
command[command.index("-ivfsoverlay") + 1] = str(vfs_path)
for option in ("-o", "-MF", "-MT"):
    start = command.index(option)
    del command[start:start + 2]
for option in ("-MD", "-c"):
    command.remove(option)
command.insert(1, "-fsyntax-only")
subprocess.run(command, cwd=stage, check=True)
(here / "source-check.json").write_text(json.dumps({"parent": proof["sha256"],
    "inputs": {name: sha256(orig).hexdigest() for name, orig in originals.items()},
    "outputs": {name: sha256(data).hexdigest() for name, data in changes.items()}}, indent=2) + "\n")
