from pathlib import Path
import difflib,hashlib
root=Path.cwd()
out=root/'build/mapped-sample-receipt'
current=(root/'runtime/vk_texture.c').read_text()
before=current.index("static RcRegistryResult source_binding_mapped_permission(")
after=current.index("static int source_binding_current(",before)
helpers=current[before:after]
call="    if (e->source_canonical) return source_binding_mapped_current(e, position, needs_version, &key);\n"
insert="        source_binding_proof_stable(&key)) return 1;\n"
archives={
    '6bba0c5f':'build/diagnostic-next7-graphics-texture-proof/archived-input/runtime/vk_texture.c',
    'b1f240c2':'build/diagnostic-next7-graphics-finite/archived-input/runtime/vk_texture.c',
}
for version,name in archives.items():
    path=root/name
    pristine=path.read_bytes()
    before=pristine.decode().replace('\r\n','\n')
    head=before.index("static int source_binding_current(")
    tail=before.index("static int source_binding_compat_receipt(",head)
    functions=helpers
    if 'graphics_receipt_denied(' in before:
        guarded='''        source_note_refusal(e, SOURCE_REFUSAL_PERMISSION, result);'''
        assert guarded in functions
        functions=functions.replace(guarded,guarded+'''
        if (graphics_receipt_diag.active) graphics_receipt_diag.registry_result = result;
        graphics_receipt_denied("ordinary_path:mapped permission");''')
        guarded='''        source_note_refusal(e, SOURCE_REFUSAL_PERMISSION, RC_REGISTRY_STALE);'''
        functions=functions.replace(guarded,guarded+'''
        if (graphics_receipt_diag.active) graphics_receipt_diag.registry_result = RC_REGISTRY_STALE;
        graphics_receipt_denied(fresh ? "ordinary_path:mapped material" : "ordinary_path:mapped freshness");''')
    body=before[head:tail]
    assert body.count(insert)==1
    after=before[:head]+functions+body.replace(insert,insert+call)+before[tail:]
    patch=out/f'{version}-scoped-texture-proof.patch'
    patch.write_bytes(''.join(difflib.unified_diff(before.splitlines(True),after.splitlines(True),
        fromfile='a/runtime/vk_texture.c',tofile='b/runtime/vk_texture.c')).encode())
    print(version,'exact input',hashlib.sha256(pristine).hexdigest(),'patch',hashlib.sha256(patch.read_bytes()).hexdigest())
    (out/f'{version}-vk_texture.c').write_bytes(after.encode())
