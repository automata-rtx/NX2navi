"""Forward earlier private harnesses to the maintained protected implementation."""
from pathlib import Path

_module = Path(__file__).resolve().parents[2] / "tools/protected_harness" / Path(__file__).name
exec(compile(_module.read_bytes(), str(_module), "exec"))
