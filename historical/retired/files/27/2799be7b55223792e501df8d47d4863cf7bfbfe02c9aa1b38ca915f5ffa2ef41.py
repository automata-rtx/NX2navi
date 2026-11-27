import hashlib
import json
from pathlib import Path
import shutil

out=Path("build/combined-next7-exact-args").resolve(strict=True)
base=out/"diagnostic-stage"
partial=out/"diagnostic-stage-sync"
manifest=json.loads((out/"diagnostic-stage.json").read_text())
seed=Path(manifest["source"]).resolve(strict=True)
assert base.resolve(strict=True)==base and partial.resolve(strict=True)==partial
assert not base.is_junction() and not partial.is_junction()

def digest(path):
    if not path.is_file():
        return None
    with path.open("rb") as stream:
        return hashlib.file_digest(stream,"sha256").hexdigest()

def rehydrate(folder, origin, expected):
    folder.mkdir(exist_ok=True)
    assert folder.resolve(strict=True)==folder and not folder.is_junction()
    changed=0
    for name, checksum in expected.items():
        target=folder/name
        original=origin/name
        assert target.resolve().is_relative_to(folder) and original.resolve().is_relative_to(origin)
        assert not target.is_symlink()
        if digest(target)==checksum:
            continue
        assert digest(original)==checksum,original
        target.parent.mkdir(parents=True,exist_ok=True)
        shutil.copy2(original,target)
        assert digest(target)==checksum
        changed+=1
    return changed

for name, original in manifest["asset_links"].items():
    for stage in (base,partial):
        assert (stage/name).is_junction() and (stage/name).resolve(strict=True)==Path(original).resolve(strict=True)
assert rehydrate(base,seed,manifest["file_sha256"])==0
assert rehydrate(base/"shader-cache",seed/"shader-cache",manifest["shader_cache_seed_sha256"])==0
count=rehydrate(partial,seed,manifest["file_sha256"])
changed=rehydrate(partial/"shader-cache",seed/"shader-cache",manifest["shader_cache_seed_sha256"])
manifest["stage"]=str(partial)
(out/"diagnostic-stage-sync.json").write_text(json.dumps(manifest,indent=2)+chr(10))
print(f"Field seed verified; Kokiri validated all {len(manifest['shader_cache_seed_sha256'])} cache files and {len(manifest['file_sha256'])} companions, restored {changed} cache files and {count} companions")
