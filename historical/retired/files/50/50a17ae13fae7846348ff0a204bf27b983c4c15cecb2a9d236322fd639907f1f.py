"""Compatibility import for candidate recipes that used the ignored helper."""
from pathlib import Path
from runpy import run_path

_maintained = Path(__file__).resolve().parents[2] / 'tools/normal_build_postlink.py'
publish_normal = run_path(str(_maintained))['publish_normal']
