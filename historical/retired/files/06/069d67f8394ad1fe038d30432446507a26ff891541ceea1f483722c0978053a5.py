"""Reject settings-table reads for diagnostics that deliberately have no settings row."""
from pathlib import Path
import re
import sys

SCHEMA_ONLY = re.compile(
    r'\bcfg_(?:value|bool|int|double)\s*\(\s*"NX2NAVI_(?:GRAPHICS_PREP_TRACE|IMAGE_BASELINE_TRACE)"'
)


def validate_optional_trace_defaults(runtime: Path):
    failures = []
    for path in sorted(runtime.rglob("*")):
        if not path.is_file() or path.suffix.lower() not in {".c", ".cpp", ".h", ".inc"}:
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for call in SCHEMA_ONLY.finditer(text):
            line = text.count("\n", 0, call.start()) + 1
            failures.append(f"{path.relative_to(runtime.parent).as_posix()}:{line} {call.group()})")
    if failures:
        raise RuntimeError("Optional renderer trace readers require defaults with absent settings:\n" +
                           "\n".join(failures))


if __name__ == "__main__":
    validate_optional_trace_defaults(Path(sys.argv[1]))
    print("Optional graphics and image-baseline trace defaults verified in the actual runtime source")
