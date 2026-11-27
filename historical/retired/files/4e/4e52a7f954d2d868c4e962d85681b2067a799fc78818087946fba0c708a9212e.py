"""Two reviewed, probe-only diagnostic source changes on immutable 5f5bf922."""
from pathlib import Path

CHANGES = ("runtime/vk_texture.c", "runtime/vk_exec_probe.c")


def patched(name, original):
    path = Path(__file__).resolve().parent
    basename = Path(name).name
    assert (path / "base" / basename).read_bytes().replace(b"\r\n", b"\n") == original.replace(b"\r\n", b"\n")
    return (path / "overlay" / basename).read_bytes()