"""Compile the actual production journal and exercise it without launching the renderer."""
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "replay-suite"))
from build_overlay import FLAGS
sys.path.insert(0, str(HERE.parents[3] / "tools"))
from check_content import GENERATED_MARKER

src = (HERE.parent / "source/runtime/texture_table_members.inc").read_text()
body = src[src.index("enum { IMAGE_TABLE_SOURCE_HISTORY"):src.index("typedef struct TextureTableMembers")]
out = HERE / "journal-compiled"
out.mkdir(exist_ok=True)
(out / "address_journal_under_test.h").write_text("// " + GENERATED_MARKER + "\n" + body)
clang = Path(FLAGS["compile"]["vk_exec.c"][0])
env = dict(os.environ, PATH=str(clang.parent) + os.pathsep + os.environ["PATH"])
exe = out / "address_journal.exe"
subprocess.run([clang, "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                "-fsanitize-trap=all", "-I", out, HERE / "check_address_journal.c", "-o", exe], env=env, check=True)
subprocess.run([exe], env=env, check=True)
