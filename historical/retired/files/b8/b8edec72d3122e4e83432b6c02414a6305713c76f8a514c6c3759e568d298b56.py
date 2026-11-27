import sys
"""Materialize the private storage stand-in draft against the exact current draw TU."""
import difflib
import hashlib
from pathlib import Path

source = (Path(sys.argv[1]) if len(sys.argv) > 1 else Path.cwd()) / "runtime/vk_exec_draw.c"
out = Path(__file__).resolve().parent
original = source.read_bytes()
text = original.decode().replace("\r\n", "\n")
s = text[:text.index("// The lazy storage-format owner")] + text[text.index("// Sampled stand-ins read as mid grey"):]
s = s[:s.index("static struct { int used, di; VkFormat fmt;")] + s[s.index("static int fixed_peak_add("):]
at = s.index("static void fixed_draw_destroy(")
part = (out/"storage-prerequisite.cpart").read_text().split("\n", 1)[1]
s = s[:at] + ("static VkImageViewType res_view_type(uint16_t type);\n"
              "static int dummy_index(VkImageViewType type, int ms);\n\n" + part.strip() + "\n\n") + s[at:]
a = s.index("    for (int i = 0; i < 48 && SD[i].used; i++)")
b = s.index("    nvn_hm_clear(&binding_recipes, NULL);", a)
s = s[:a] + "    storage_standins_shutdown(c);\n" + s[b:]
(out/"vk_exec_draw-storage-draft.c").write_bytes(s.encode())
(out/"storage-prerequisite.partial.patch").write_text("".join(difflib.unified_diff(
    text.splitlines(True), s.splitlines(True), "a/runtime/vk_exec_draw.c", "b/runtime/vk_exec_draw.c")))
print("Private storage producer drafted against", hashlib.sha256(original).hexdigest())
