from pathlib import Path
p=Path('build/private-buffer-source/stage-draw-vb.py')
s=p.read_text()
a='''one(\'''    result = graphics_pipeline_ready(ex, draw, ordered);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    return graphics_scratch_ready(ex, draw, ordered);\''',\'''    result = graphics_pipeline_ready(ex, draw, ordered);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    result = graphics_vertices_select(ex, draw);
    if (result != VK_EXEC_GRAPHICS_READY) return result;
    return graphics_scratch_ready(ex, draw, ordered);\''')'''
b=a.replace('result = graphics_pipeline_ready(ex, draw, ordered);','result = graphics_pool_prepare(ex, draw, ordered, 1, attempted, pending);')
assert s.count(a)==1
p.write_text(s.replace(a,b))
