"""Narrow diagnostic hunks for the actual prior GPA guard that blocked the first Field source."""

from pathlib import Path

CHANGES = ("runtime/vk_gpa.c", "runtime/vk_gpa.h", "runtime/vk_exec_draw.c", "runtime/vk_texture.c")
ROOT = Path(__file__).resolve().parent


def swap(source, old, new):
    assert source.count(old) == 1, old
    return source.replace(old, new)


def between(source, first, last):
    begin = source.index(first)
    return source[begin:source.index(last, begin)]


def patched(name, original):
    if name in CHANGES[:2]:
        return (ROOT / Path(name).name).read_bytes()
    newline = b"\r\n" if b"\r\n" in original else b"\n"
    text = original.decode().replace("\r\n", "\n")
    if name == "runtime/vk_exec_draw.c":
        reviewed = (ROOT / "reviewed-draw.c").read_text()
        text = swap(text, "static int effect_gpa_prepare(VkExec *);", "static int effect_gpa_prepare(VkExec *, int stage, const GfxShaderRes *);")
        text = swap(text, "    VkGpaEffectRange *gpa_effects;\n    uint32_t gpa_count;", 
                    "    VkGpaEffectRange *gpa_effects;\n    const GfxShaderRes *gpa_binding;\n    uint32_t gpa_count;\n    uint32_t opcode, gpa_stage;")
        first, last = "static int effect_gpa_prepare(VkExec *ex", "static VkDescriptorBufferInfo ssbo_info("
        text = swap(text, between(text, first, last), between(reviewed, first, last))
        text = swap(text, "t.buffer && !effect_gpa_prepare(ex)", "t.buffer && !effect_gpa_prepare(ex, st, r)")
        text = swap(text, "    EffectDeclaration *d=effect_declaration_new(ex,position);\n    d->images=",
                    "    EffectDeclaration *d=effect_declaration_new(ex,position);\n    d->opcode=opcode;\n    d->images=")
        edge = text.index("void *vk_exec_effects_declare(VkExec *ex")
        text = text[:edge] + swap(text[edge:], "    EffectDeclaration *d = effect_declaration_new(ex, position);\n",
                                  "    EffectDeclaration *d = effect_declaration_new(ex, position);\n    d->opcode=opcode;\n")
    else:
        assert name == "runtime/vk_texture.c"
        text = swap(text, '#include "vk_exec.h"\n', '#include "vk_exec.h"\n#include "vk_gpa.h"\n')
        first = "               (unsigned long long)blocker.writer_address, (unsigned long long)blocker.writer_mapping, s->flags);\n"
        text = swap(text, first + "        return;",
                    first + "        if (blocker.guard_reason == RC_REGISTRY_GUARD_GPA_PROJECTION)\n"
                            "            vk_gpa_report_write_blocker(s->writer, interval->range);\n"
                            "        return;")
    return text.encode().replace(b"\n", newline)