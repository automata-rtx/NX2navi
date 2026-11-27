"""Prepare a focused exact-parent compile check or link."""
from pathlib import Path
import json

out = Path(__file__).resolve().parents[1]
source = out.parent / "resource-core-hybrid-player-precision-graph/build_candidate.py"
recipe = source.read_text(encoding="utf-8")
start, end = recipe.index("NATIVE_UNITS = "), recipe.index("OPTIONAL_UNITS")
recipe = recipe[:start] + "NATIVE_UNITS = {'vk_exec_draw.c', 'vk_texture.c'}\n" + recipe[end:]
recipe = recipe.replace('NATIVE_PRIVATE = {', 'NATIVE_PRIVATE = {\n    "runtime/vk_texture_uses.h", "runtime/vk_texture_lifetime.h",')
(out/"build_candidate.py").write_text(recipe, encoding="utf-8")
files = [p.relative_to(out/"lane").as_posix() for p in sorted((out/"lane/runtime").iterdir())]
(out/"lane.json").write_text(json.dumps({"layout_changes":False,"files":files},indent=2)+"\n",encoding="utf-8")
