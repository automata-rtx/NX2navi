from pathlib import Path
p=Path('build/private-compute-descriptors/stage.py')
s=p.read_text()
s=s.replace("""('''"prepared graphics descriptor layout changed"''','''"prepared descriptor layout changed"'''),""","""('''vk_exec_required_graphics_unavailable(ex, 0, "prepared graphics descriptor layout changed");''',
'''vk_exec_required_graphics_unavailable(ex, 0, "prepared descriptor layout changed");'''),""")
p.write_text(s)
