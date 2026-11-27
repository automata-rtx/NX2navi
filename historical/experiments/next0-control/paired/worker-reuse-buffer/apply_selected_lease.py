"""Reuse the immutable selection carried by a just-resolved submit-snapshot lease."""

import hashlib
from pathlib import Path


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[2]
SOURCE = {
    'vk_usnap.c': MATCH / 'ordered-successor/source/runtime/vk_usnap.c',
    'vk_mixed_uniform_snapshot.h': MATCH / 'ordered-successor/source/runtime/vk_mixed_uniform_snapshot.h',
    'vk_regular_buffer_draw.inc': MATCH / 'mixed-live/source/runtime/vk_regular_buffer_draw.inc',
}


REVALIDATE = '''// A just-returned selector already validated immutable region geometry and selected the
// exact descriptor. Keep the capture and original consumer cut checks after permission.
int vk_usnap_selected_lease_current(const VkUsnapLease *lease) {
    if (!U.reuse_selection) return vk_usnap_lease_valid(lease);
    if (!U.on || !lease->capture || U.capture != lease->capture || lease->region >= (uint32_t)U.nreg)
        return 0;
    const Reg *r = &U.reg[lease->region];
    const uint64_t dropped = __atomic_load_n(&r->dropped, __ATOMIC_ACQUIRE);
    return !dropped || dropped > vk_exec_epoch(0);
}

'''


def once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f'Expected one source anchor {old!r}')
    return source.replace(old, new, 1)


def edit_snapshot(source):
    source = once(source, '    int on;                     // this submission has a snapshot\n',
                  '    int on;                     // this submission has a snapshot\n'
                  '    int reuse_selection;        // enabled before workers read this capture\n')
    source = once(source, '    if (!U.mode) U.mode = rt_knob("UBO_SNAPSHOT", "1") + 1;   // stored +1: 0 is "not read yet"\n',
                  '    if (!U.mode) {\n'
                  '        U.mode = rt_knob("UBO_SNAPSHOT", "1") + 1;   // stored +1: 0 is "not read yet"\n'
                  '        U.reuse_selection = rt_knob("UBO_SELECTED_LEASE", "0") != 0;\n'
                  '    }\n')
    return once(source, 'uint64_t vk_usnap_capture(void) { return U.on ? U.capture : 0; }',
                REVALIDATE + 'uint64_t vk_usnap_capture(void) { return U.on ? U.capture : 0; }')


def edit_header(source):
    return once(source, '#endif\n',
                '// The caller must pass the unmodified result of this operation\'s successful UBO lookup.\n'
                '// A saved prepared descriptor still has to use the full lease validator.\n'
                'int vk_usnap_selected_lease_current(const VkUsnapLease *lease);\n\n#endif\n')


def edit_binder(source):
    return once(source, '    } else if (!vk_usnap_lease_valid(lease)) return;\n',
                '    } else {\n'
                '        const int current = looked_up ? vk_usnap_selected_lease_current(lease) : vk_usnap_lease_valid(lease);\n'
                '        if (!current) return;\n'
                '    }\n')


def generate():
    edits = dict(zip(SOURCE, (edit_snapshot, edit_header, edit_binder), strict=True))
    target = HERE / 'source/runtime'
    target.mkdir(parents=True, exist_ok=True)
    receipts = {}
    for name, path in SOURCE.items():
        original = path.read_bytes()
        amended = edits[name](original.decode('utf-8').replace('\r\n', '\n')).encode('utf-8')
        (target / name).write_bytes(amended)
        receipts[name] = {'base_sha256': hashlib.sha256(original).hexdigest(),
                          'candidate_sha256': hashlib.sha256(amended).hexdigest()}
    return receipts


if __name__ == '__main__':
    import json
    print(json.dumps(generate(), indent=2))
