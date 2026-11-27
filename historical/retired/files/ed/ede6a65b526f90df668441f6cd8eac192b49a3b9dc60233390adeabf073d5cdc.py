"""Inject an actual same-image color clear between attachment selection and final recheck."""
from pathlib import Path
from argparse import ArgumentParser
import sys

here = Path(__file__).resolve().parent
sys.path.insert(0, str(here))
from compose import unique


def vk_exec(source):
    anchor = "static void revalidate_native_attachment_versions(VkExec *ex, AttachmentLoad loads[9]) {"
    declarations = r"""void focused_native_attachment_intervening(VkExec *, uint64_t selected_version);
void focused_native_attachment_observed(VkExec *, VkImageView actual, uint64_t selected_version);

"""
    source = unique(source, anchor, declarations + anchor)
    cut = "    revalidate_native_attachment_versions(ex, loads);"
    source = unique(source, cut, "    focused_native_attachment_intervening(ex, loads[0].physical.version);\n" + cut)
    emit = "    vkCmdBeginRendering(ex->cb, &ri);"
    return unique(source, emit, emit + "\n    focused_native_attachment_observed(ex, ca[0].imageView, loads[0].physical.version);")


def attachment_order(source):
    source = unique(source, '#include "vk_texture_lifetime.h"',
                    '#include "vk_texture_lifetime.h"\n#include "vk_native_custody.h"\n#include "vk_native_image_plane.h"')
    source = unique(source, 'XI_PHYSICAL_CROSS_BATCH };', 'XI_PHYSICAL_CROSS_BATCH, XI_PHYSICAL_FINAL_CUT };')
    anchor = 'static int xi_physical_descendant('
    source = unique(source, anchor, (here / 'final-cut-probe.inc').read_text() + '\n' + anchor)
    source = unique(source, 'uint8_t *rgb, uint8_t *ds, uint8_t *upload, uint64_t seed) {',
                           'uint8_t *rgb, uint8_t *ds, uint8_t *upload, uint64_t seed, unsigned mode) {')
    source = unique(source, '        const uint64_t scene = xi_submit(b, stream, end);',
                           '        xi_final_cut_armed = !step && mode == XI_PHYSICAL_FINAL_CUT;\n'
                           '        const uint64_t scene = xi_submit(b, stream, end);')
    source = unique(source,'if (xi_verify_spliced(rgb, 0, step) ||',
                           'if (xi_verify_spliced(rgb, 0, step || mode == XI_PHYSICAL_FINAL_CUT) ||')
    source = unique(source, '    if (mode == XI_PHYSICAL_CROSS_BATCH && xi_physical_descendant(b, &targets, rgb, ds, host.mem + 0x40000, fence)) return 1;',
                    '    if (mode >= XI_PHYSICAL_CROSS_BATCH && xi_physical_descendant(b, &targets, rgb, ds, host.mem + 0x40000, fence, mode)) return 1;')
    return source


if __name__ == '__main__':
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path)
    parser.add_argument('attachment_order', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for path, transform in [(args.source, vk_exec), (args.attachment_order, attachment_order)]:
        (args.output / path.name).write_text(transform(path.read_text()), encoding='utf-8', newline='')
