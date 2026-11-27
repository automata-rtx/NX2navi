"""Verify two exact offscreen depth draws and their graphics residency lifecycle."""

from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
REFERENCE = HERE.parents[1] / 'resource-core-hybrid-compute-part-residency/focused-native/run.py'

if __name__ == '__main__':
    source = REFERENCE.read_text(encoding='utf-8')
    start = source.index('def verify(')
    stop = source.index('def main():', start)
    source = source[:start] + '''def verify(evidence):
    expected = 'focused graphics residency: held=1 retired=2 rebuilt=1 stable_metadata=1 libraries=4 exact_depth=1702'
    if sum(expected in line for line in evidence) != 1:
        raise ValueError('Expected one complete held/rebuilt graphics lifecycle and 1,702 matching depth texels')
    return {'earlier_handed_draw_retained': True, 'retired_handles': 2, 'rebuilt': 1, 'stable_metadata': True,
            'libraries_rebuilt': 4, 'exact_depth_texels': 1702}


''' + source[stop:]
    source = source.replace('FOCUSED_COMPUTE_RESIDENCY', 'FOCUSED_GRAPHICS_RESIDENCY')
    source = source.replace('compute-residency', 'graphics-residency')
    exec(compile(source, str(REFERENCE), 'exec'), {'__file__': __file__, '__name__': '__main__'})
