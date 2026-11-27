from pathlib import Path
p=Path('build/private-gpa-definite/native-writer-effect.c')
s=p.read_text()
key='''    if (result != RC_EFFECT_COMPLETE || count != 2) return 6;
    for (unsigned i = 0; i < count; i++) {'''
assert key in s
s=s.replace(key,'''    if (result != RC_EFFECT_COMPLETE || count != 4 || !rc_effect_has_mirrored_gpa_store_plan(program)) return 6;
    for (unsigned i = 0; i < count; i++) {''')
s=s.replace('if (ranges[i].kind != RC_EFFECT_GPA ||', 'if (ranges[i].kind != (i & 1 ? RC_EFFECT_GPA_TWIN : RC_EFFECT_GPA) ||')
s=s.replace('(i ? 68 : 36)', '(i >= 2 ? 68 : 36)')
s=s.replace('''    free(inputs.workspace);
    rc_effect_free(program);
    free(spirv);''','''    free(inputs.workspace);
    rc_effect_free(program);
    uint32_t *store[4] = {0};
    for (size_t i = 5, n = 0; i < (size_t)bytes / 4; i += spirv[i] >> 16)
        if ((spirv[i] & 0xffffu) == 62 && n < 4) store[n++] = spirv + i;
    if (!store[3]) return 8;
    // Same definite addresses, but the first twin writes a different value.
    uint32_t first_value = store[1][2];
    store[1][2] = store[3][2];
    program = rc_effect_compile(spirv, bytes / 4);
    if (!program || !rc_effect_has_definite_store_plan(program) || rc_effect_has_mirrored_gpa_store_plan(program)) return 9;
    rc_effect_free(program);
    store[1][2] = first_value;
    // No first primary store at all. Twin executes but cannot authorize its primary counterpart.
    uint32_t words = *store[0] >> 16;
    for (uint32_t i = 0; i < words; i++) store[0][i] = 1u << 16;
    program = rc_effect_compile(spirv, bytes / 4);
    if (!program || !rc_effect_has_definite_store_plan(program) || rc_effect_has_mirrored_gpa_store_plan(program)) return 10;
    rc_effect_free(program);
    free(spirv);''')
p.write_text(s)
