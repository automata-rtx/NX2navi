from pathlib import Path
p=Path('build/private-gpa-definite/stage_draw.py')
s=p.read_text()
key="""edit('''static void dispatch_direct_emit(VkExec *ex, const p_dispatch *d, const GfxShader *cs,''',
'''static void dispatch_gpa_definite_written"""
new="""edit('''static int mfb_device_pointer_descriptor(VkExec *ex, int stage, const GfxShaderRes *resource,''',
'''static void dispatch_gpa_definite_written"""
assert s.count(key)==1
s=s.replace(key,new)
key="""static void dispatch_direct_emit(VkExec *ex, const p_dispatch *d, const GfxShader *cs,''')
"""
new="""static int mfb_device_pointer_descriptor(VkExec *ex, int stage, const GfxShaderRes *resource,''')
"""
assert s.count(key)==1
p.write_text(s.replace(key,new))
