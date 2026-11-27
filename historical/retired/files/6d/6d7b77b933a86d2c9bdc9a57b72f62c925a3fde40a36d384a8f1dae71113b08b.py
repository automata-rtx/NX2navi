import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import struct
import subprocess


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("input_directory", type=Path)
    parser.add_argument("validator", type=Path)
    parser.add_argument("summary", type=Path)
    args = parser.parse_args()
    lane = Path(__file__).resolve().parent
    executable = lane / "probe.exe"
    output = lane / "corpus"
    output.mkdir(exist_ok=True)

    def validate(file):
        rewritten = output / file.name
        trial = subprocess.run([executable, file, rewritten, "1", "1"], capture_output=True)
        if trial.returncode == 3:
            return {"status": "without_recognized_image_pool"}
        if trial.returncode == 2:
            return {"status": "unsupported_pooled", "kinds": trial.stdout.decode().strip()}
        if trial.returncode:
            return {"status": "tool_error", "file": file.name, "exit": trial.returncode}
        _, version = struct.unpack_from("<2I", file.read_bytes())
        target = "vulkan1.3" if version >= 0x10600 else "vulkan1.2"
        check = subprocess.run([args.validator, "--target-env", target, rewritten], capture_output=True)
        if not check.returncode:
            return {"status": "valid_rewrite", "kinds": trial.stdout.decode().strip()}
        original = subprocess.run([args.validator, "--target-env", target, file], capture_output=True)
        return {
            "status": "preexisting_invalid" if original.returncode else "rewrite_invalid",
            "file": file.name,
            "error": check.stderr.decode(errors="replace").splitlines()[:4],
        }

    with ThreadPoolExecutor(max_workers=4) as pool:
        rows = list(pool.map(validate, sorted(args.input_directory.glob("*.spv"))))
    summary = {
        "modules": len(rows),
        "status": dict(Counter(row["status"] for row in rows)),
        "valid_kinds": dict(Counter(row["kinds"] for row in rows if row["status"] == "valid_rewrite")),
        "unsupported_image_kinds": dict(Counter(row["kinds"] for row in rows if row["status"] == "unsupported_pooled")),
        "failures": [row for row in rows if "file" in row],
    }
    args.summary.write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps({**summary, "failures": summary["failures"][:10]}, indent=2))
    return bool(summary["status"].get("rewrite_invalid") or summary["status"].get("tool_error"))


if __name__ == "__main__":
    raise SystemExit(main())
