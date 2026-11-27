"""Compare the targeted authority-watch repair against its WIP20 parent."""
import json
from pathlib import Path
import runpy
import threading

HERE = Path(__file__).resolve().parent
runner = runpy.run_path(str(HERE.parent / "native-choice-refresh/check_routes.py"))

if __name__ == "__main__":
    digest = json.loads((HERE / "build.json").read_bytes())["sha256"]
    threading.Thread(target=runner["watch"], daemon=True).start()
    for scene in ("field", "kokiri"):
        runner["check"](scene, digest, suite=HERE,
                        parent_label="diagnostic-replay-prebuild-choice-869c073dae-01",
                        label_prefix="watch", selection={"authority_watch": True})
