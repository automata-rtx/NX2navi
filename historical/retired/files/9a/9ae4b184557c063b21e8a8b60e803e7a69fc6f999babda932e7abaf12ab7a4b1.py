"""Read named diagnostic counters from the exact staged executable without pausing it."""
import ctypes as c
from ctypes import wintypes as w
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import zipfile
from collections import Counter, defaultdict

root = Path(__file__).resolve().parent
stage = (root / sys.argv[2] / "ocarina.exe").resolve()
pid = int(sys.argv[1])
build = json.loads((root / "verified-build.json").read_text())
with stage.open("rb") as binary:
    assert hashlib.file_digest(binary, "sha256").hexdigest() == build["sha256"]
    binary.seek(0x3c)
    pe = struct.unpack("<I", binary.read(4))[0]
    binary.seek(pe + 24 + 24)
    image_base = struct.unpack("<Q", binary.read(8))[0]

compiler = Path(build["compiler"])
names = {"runtime_registry", "cur_fence", "done", "issued", "image_requests", "image_unique",
         "mapped_image_requests", "mapped_image_unique", "host_backing_failure", "host_backing_store"}
symbols = {}
with subprocess.Popen([str(compiler.with_name("nm.exe")), str(stage)], stdout=subprocess.PIPE, text=True) as nm:
    for line in nm.stdout:
        fields = line.split()
        if len(fields) == 3 and fields[2] in names:
            symbols[fields[2]] = int(fields[0], 16) - image_base
assert symbols.keys() == names

with zipfile.ZipFile(root / "source-checkpoint.zip") as archive:
    header = archive.read(next(n for n in archive.namelist() if n.endswith("runtime/resource_core_registry.h"))).decode()
stats_body = header[header.rindex("typedef struct {", 0, header.index("} RcRegistryStats;")):header.index("} RcRegistryStats;")]
types = {"uint32_t": c.c_uint32, "uint64_t": c.c_uint64, "int": c.c_int}


class Stats(c.Structure):
    _fields_ = [(name.strip(), types[typ]) for typ, fields in
                re.findall(r"^\s*(uint32_t|uint64_t|int) ([\w, ]+);", stats_body, flags=re.M)
                for name in fields.split(",")]


kernel = c.WinDLL("kernel32", use_last_error=True)
kernel.OpenProcess.argtypes = [w.DWORD, w.BOOL, w.DWORD]
kernel.OpenProcess.restype = w.HANDLE
kernel.QueryFullProcessImageNameW.argtypes = [w.HANDLE, w.DWORD, w.LPWSTR, c.POINTER(w.DWORD)]
kernel.K32EnumProcessModules.argtypes = [w.HANDLE, c.POINTER(c.c_void_p), w.DWORD, c.POINTER(w.DWORD)]
kernel.ReadProcessMemory.argtypes = [w.HANDLE, c.c_void_p, c.c_void_p, c.c_size_t, c.POINTER(c.c_size_t)]
kernel.CloseHandle.argtypes = [w.HANDLE]
process = kernel.OpenProcess(0x400 | 0x10, False, pid)  # QUERY_INFORMATION | VM_READ
if not process:
    raise c.WinError(c.get_last_error())

try:
    path = c.create_unicode_buffer(32768)
    length = w.DWORD(len(path))
    assert kernel.QueryFullProcessImageNameW(process, 0, path, c.byref(length))
    assert Path(path.value).resolve() == stage
    module, size = c.c_void_p(), w.DWORD()
    assert kernel.K32EnumProcessModules(process, c.byref(module), c.sizeof(module), c.byref(size))

    def read(address, value):
        read_size = c.c_size_t()
        assert kernel.ReadProcessMemory(process, address, c.byref(value), c.sizeof(value), c.byref(read_size))
        assert read_size.value == c.sizeof(value)
        return value

    global_values = {name: read(module.value + offset, c.c_uint32() if name == "host_backing_failure" else c.c_uint64()).value
                     for name, offset in symbols.items()}
    address = global_values.pop("runtime_registry")
    host_store = global_values.pop("host_backing_store")
    # Layout is LP64-width Win64 pointers, UCRT64 alignment, with the frozen RcRegistry prefix through both trees.
    sample = read(address + 264, Stats())
    fields = ("records", "writers", "writer_pending", "writer_submitted", "writer_foreign", "writer_holds",
              "writer_image", "writer_buffer", "writer_unknown", "record_refusals", "writer_refusals",
              "image_positions", "image_position_peak", "image_position_refusals", "late_declarations",
              "observations", "blocked_fail_closed", "completion_range_refusals", "fail_closed")
    values = {name: getattr(sample, name) for name in fields}
    values.update(global_values)
    if host_store:
        # After lock, config, and three pointers, these latter four values are store usage.
        usage = struct.unpack("<IIIIII", bytes(read(host_store + 56, c.create_string_buffer(24))))
        values["host_store_counts"] = dict(free_segments=usage[1], live_backings=usage[2], live_maps=usage[3],
                                            live_captures=usage[4], captured_segments=usage[5])
    values["writer_counts_consistent"] = values["writers"] == sum(values["writer_" + state] for state in (
        "pending", "submitted", "foreign", "holds"))
    values["timestamp"] = datetime.now(timezone.utc).isoformat()
    writer_array = read(address + 32, c.c_uint64()).value
    writer_capacity = read(address + 12, c.c_uint32()).value
    assert writer_capacity == 8192
    entries = bytes(read(writer_array, c.create_string_buffer((writer_capacity + 1) * 160)))
    writers = defaultdict(Counter)
    top_scene = Counter()
    raw_buffer_sizes = defaultdict(Counter)
    for off in range(160, len(entries), 160):
        state, kind = entries[off + 116:off + 118]
        if not state:
            continue
        backing, begin, length = struct.unpack_from("<QQQ", entries, off)
        scene = struct.unpack_from("<Q", entries, off+88)[0]
        guard = int(entries[off+150] != 0)
        key = (state, kind, "raw" if backing == 1 else "canonical" if backing else "guard", bool(scene), guard)
        writers[key][(backing, begin, length, scene)] += 1
        if state == 1:
            top_scene[scene] += 1
            if kind == 1 and backing == 1:
                raw_buffer_sizes[bool(scene)][length] += 1
    values["writer_groups"] = [{ "class": str(k), "total": sum(v.values()), "distinct": len(v), "max_repeat": max(v.values())}
                               for k, v in sorted(writers.items())]
    values["pending_scene_top"] = top_scene.most_common(5)
    values["pending_raw_buffer_size_top"] = {str(k): v.most_common(12) for k, v in raw_buffer_sizes.items()}
    print(json.dumps(values))
finally:
    kernel.CloseHandle(process)
