"""Exercise the exact cache loader and host buffer accounting with controlled driver responses."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import subprocess


HERE = Path(__file__).resolve().parent
LANE = HERE.parent / "lane" / "runtime"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent_runtime", type=Path)
    parser.add_argument("--cc", type=Path, required=True)
    args = parser.parse_args()
    source = (LANE / "vk_pipeline.c").read_text(encoding="utf-8")
    begin = source.index("static VkPipelineCache cache_make(")
    end = source.index("static void cache_load(", begin)
    extracted = HERE / "make_under_test.inc"
    extracted.write_text(source[begin:end], encoding="utf-8")
    output = HERE / "cache_budget.exe"
    subprocess.run([str(args.cc), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
                    f"-I{LANE}", f"-I{args.parent_runtime.resolve()}",
                    str(HERE / "cache_budget.c"), "-o", str(output)], check=True)
    result = subprocess.run([str(output), str(HERE / "controlled-cache.bin")], check=True, text=True, capture_output=True)
    receipt = {
        "result": result.stdout.strip(),
        "compiled_source_sha256": {name: sha256((LANE / name).read_bytes()).hexdigest()
            for name in ("vk_pipeline.c", "vk_pipeline_cache_budget.inc", "vk_cache_file.h")},
    }
    (HERE / "host-receipt.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
    print(receipt["result"])


if __name__ == "__main__":
    main()
