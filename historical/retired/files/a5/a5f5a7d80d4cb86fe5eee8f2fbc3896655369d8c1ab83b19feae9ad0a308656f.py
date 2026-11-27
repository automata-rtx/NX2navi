from pathlib import Path
import sys

root = Path(__file__).resolve().parents[2]
test = root / 'tests/resource_command_effects_check.py'
text = test.read_text()
archived = Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/diagnostic-next7-current-alias-attribution/archived-input/runtime/resource_command_effects.c')
original = "source=(ROOT/'runtime/resource_command_effects.c').read_text()"
assert text.count(original) == 1
text = text.replace(original, f'source=Path({str(archived)!r}).read_text()')
sys.path.insert(0, str(test.parent))
exec(compile(text, str(test), 'exec'), {'__file__': str(test), '__name__': '__main__'})
