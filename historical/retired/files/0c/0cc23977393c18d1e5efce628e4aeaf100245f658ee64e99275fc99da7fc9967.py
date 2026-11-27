"""Exercise the exact buffer binding selector with known raw and VMA limits."""
from hashlib import sha256
import json
from pathlib import Path
import subprocess


HERE = Path(__file__).resolve().parent
SOURCE = HERE.parent / "explicit-buffer-final/runtime/vk_memory.c"
RUN = HERE / "selected-buffer-footprint"
CLANG = Path.home() / "AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe"


def main():
    text = SOURCE.read_text(encoding="utf-8")
    start = text.index("int vk_mem_physical_buffer_write(")
    end = text.index("\n}\n", start) + 3
    RUN.mkdir(exist_ok=True)
    function = text[start:end].encode()
    (RUN / "selected_buffer_footprint.inc").write_bytes(function)
    command = [str(CLANG), "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
               "-fsanitize-trap=undefined", "-I", str(RUN), str(HERE / "buffer_footprint.c"), "-o", str(RUN / "fixture.exe")]
    subprocess.run(command, check=True)
    result = subprocess.check_output([str(RUN / "fixture.exe")], text=True).strip()
    (RUN / "run.json").write_text(json.dumps({"selector_sha256": sha256(function).hexdigest(),
        "source_sha256": sha256(SOURCE.read_bytes()).hexdigest(), "checks": result}, indent=2) + "\n", encoding="utf-8")
    print(result)


if __name__ == "__main__":
    main()
