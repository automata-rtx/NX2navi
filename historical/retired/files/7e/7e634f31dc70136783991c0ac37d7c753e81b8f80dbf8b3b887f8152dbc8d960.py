"""Run the captured syntax and inherited-object closure for concrete budget owners."""

from pathlib import Path
import runpy
import sys

HERE = Path(__file__).resolve().parent
base = runpy.run_path(str(HERE.parent / "resource-core-hybrid-device-buffer/check_source.py"))
check = base["check"]
check.__globals__.update(
    STAGE=HERE,
    UNITS=("vk_crumbs.c", "vk_device.c", "vk_exec.c", "vk_exec_draw.c", "vk_gpa.c", "vk_memory.c", "vk_tonemap.c"),
    ABI={"shared_layout_changes": False, "private_owner_and_shutdown_entries": True},
)
assembly = Path(sys.argv[2]).resolve(strict=True) if len(sys.argv) > 2 else HERE
check(Path(sys.argv[1]).resolve(strict=True), assembly, False)
