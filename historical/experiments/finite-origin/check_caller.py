"""Check that finite-origin instrumentation preserves the production draw path."""

import json
from pathlib import Path


HERE = Path(__file__).resolve().parent
BASE = HERE.with_name("finite-handles")


def remove_once(source, before, after=""):
    if source.count(before) != 1:
        raise AssertionError(f"Unexpected instrumentation boundary: {before.strip()}")
    return source.replace(before, after, 1)


def check():
    runtime = HERE / "source/runtime"
    original = BASE / "source/runtime"
    draw = (runtime / "vk_exec_draw.c").read_text()
    binding = """        finite_shadow_read(shadow, ex, info, d, nd, graphics, compute_shader);
        VkDescriptorSet pool = pool_sync_draw(ex, info, shadow);
        finite_shadow_finish(shadow, ex, info, pool);
"""
    normalized = remove_once(draw, binding,
        """        VkDescriptorSet pool = pool_sync_draw(ex, info, shadow);
        finite_shadow_finish(shadow, ex, info, d, nd, pool, graphics, compute_shader);
""")
    for addition in (
        """    VkCommandBuffer finite_shadow_command;
    VkPipeline finite_shadow_pipeline;
    unsigned finite_shadow_ticket, finite_shadow_compute;
""",
        "        if (shadow) shadow->indirect_attempted = 1;\n",
        "    cx->finite_shadow_ticket = 0;\n",
    ):
        normalized = remove_once(normalized, addition)
    if normalized.replace("draw_pool_issued(ex);", "named_table_issued(ex);") != (original / "vk_exec_draw.c").read_text():
        raise AssertionError("Unexpected change to ordinary or mesh draw/dispatch output")

    shadow = (runtime / "vk_finite_handle_shadow.inc").read_text()
    issued = shadow.split("static void draw_pool_issued", 1)[1].split("\n}\n", 1)[0]
    if not issued.endswith("\n    named_table_issued(ex);") or "return" in issued:
        raise AssertionError("The wrapper dropped or gated the original issued hook")

    overlay = json.loads((BASE / "objects/overlay.json").read_bytes())
    (table_entry,) = (item for item in overlay["roots"] if item["name"].endswith("/runtime/texture_table_draw.inc"))
    table = (runtime / "texture_table_draw.inc").read_text()
    table = remove_once(table, "prefix_delta, shadow_prefix_reason;", "prefix_delta;")
    table = remove_once(table,
        """    if (route_cadence_on && r.full && ex->dc->table_prefix_cut) {
        const unsigned reason = named_table_prefix_fallback_reason(prefix, &r, ex->dc->table_prefix_at,
            journal_ok, epoch_ok, writes_known, census);
        r.shadow_prefix_reason = (uint8_t)(reason - CAD_PREFIX_NO_BASE + 1);
        route_cadence_add(reason, 1);
    }
""",
        """    if (route_cadence_on && r.full && ex->dc->table_prefix_cut)
        route_cadence_add(named_table_prefix_fallback_reason(prefix, &r, ex->dc->table_prefix_at,
            journal_ok, epoch_ok, writes_known, census), 1);
""")
    if table != Path(table_entry["external-contents"]).read_text():
        raise AssertionError("Unexpected change to texture table planning or submission")
    print("Original Vulkan draws, descriptor bindings, and texture planning match after stripping observation hooks.")


if __name__ == "__main__":
    check()
