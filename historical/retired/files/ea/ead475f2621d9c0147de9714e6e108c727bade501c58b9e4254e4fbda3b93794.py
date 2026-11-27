"""Route accepted feedback geometry to the same native 2D material adapter for array views."""

from pathlib import Path
import json

ROOT = Path(__file__).resolve().parent
BASE = ROOT / "baseline/runtime"
LANE = ROOT / "lane/runtime"


def replace(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f"Expected one accepted renderer location: {before!r}")
    return source.replace(before, after, 1)


draw = (BASE / "vk_exec_draw.c").read_text(encoding="utf-8")
draw = replace(draw, 'r->type == 3 && vk_cpu_sample_feedback_disjoint_locked(NVN_HANDLE_TEX(h), ex)',
               'vk_cpu_sample_feedback_disjoint_locked(NVN_HANDLE_TEX(h), r->type, ex)')
draw = replace(draw, '            if (res[r].type == 3) {\n'
               '                if (!locked) vk_texture_lock(), locked = 1;\n'
               '                if (vk_cpu_sample_feedback_disjoint_locked(NVN_HANDLE_TEX(h), ex)) {',
               '            if (vk_cpu_sample_direct_type(res[r].type)) {\n'
               '                if (!locked) vk_texture_lock(), locked = 1;\n'
               '                if (vk_cpu_sample_feedback_disjoint_locked(NVN_HANDLE_TEX(h), res[r].type, ex)) {')
draw = replace(draw,
               '        if (img) view = get_view_actual(ex, img, &v, hv, r->type, storage, image, demanded || flat3d_pool_consuming);',
               '        if (img) view = get_view_actual(ex, img, &v, hv, r->type, storage, image, demanded || flat3d_pool_consuming);\n'
               '        if (img && demanded && !storage && ex->in_pass && !vk_dlaa_swap_img && vk_cpu_sample_direct_type(r->type))\n'
               '            vk_cpu_sample_note_converted_locked(NVN_HANDLE_TEX(h), img, *image, view);')
(LANE / "vk_exec_draw.c").write_text(draw, encoding="utf-8", newline="\n")

names = ("vk_exec_draw.c", "vk_cpu_sample.h", "vk_cpu_sample_source.inc", "vk_cpu_sample_draw.inc")
(ROOT / "lane.json").write_text(json.dumps({"files": ["runtime/" + name for name in names], "layout_changes": False},
                                         indent=2) + "\n", encoding="utf-8", newline="\n")
