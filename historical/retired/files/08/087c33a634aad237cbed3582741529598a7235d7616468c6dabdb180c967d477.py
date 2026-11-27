"""Change only the reviewed texture registration lookup/claim header."""
from hashlib import sha256
from pathlib import Path

CHANGES = ("runtime/vk_texture_pool_names.h",)


def patched(name, original):
    assert name == CHANGES[0]
    result = Path(__file__).with_name("reviewed-vk_texture_pool_names.h").read_bytes()
    assert sha256(result).hexdigest() == "e34936dc53901b55a6d48d3324a891fa1d8d6ad232b3fa0e11f7acfd8d637eb8"
    assert original != result
    return result