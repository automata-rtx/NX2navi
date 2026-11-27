"""Record an operator's scored entry-image verdict, then remove the reviewed image."""
import argparse
import hashlib
import json
import os
from pathlib import Path
from compact_warmups import RUNS,phase,verify_path

def review(label,engine,scene,passed,note):
    if phase(label,scene)!='scored' or '/' in label or chr(92) in label: raise ValueError('Expected a scored attempt label')
    folder=RUNS/label/(engine+"-"+scene)
    for root in (RUNS,folder.parent,folder): verify_path(root,True)
    raw=folder/"run.json"; verify_path(raw)
    receipt=json.loads(raw.read_bytes())
    if (engine,scene)!=(receipt["engine"],receipt["scene"]): raise ValueError("Run identity differs")
    shot=folder/"visual-entry.png"; verify_path(shot)
    result=dict(run_sha256=hashlib.sha256(raw.read_bytes()).hexdigest(),phase="entry",passed=passed,
                evidence=note,images={shot.name:hashlib.sha256(shot.read_bytes()).hexdigest()})
    saved=folder/"visual-review.json"
    if saved.exists():
        verify_path(saved)
        if json.loads(saved.read_bytes())!=result: raise ValueError("An existing image review differs")
    else:
        temp=folder/"visual-review.tmp"
        with temp.open("x",encoding="utf8") as f:
            json.dump(result,f,indent=2);f.flush();os.fsync(f.fileno())
        os.replace(temp,saved)
    if json.loads(saved.read_bytes())!=result or hashlib.sha256(shot.read_bytes()).hexdigest()!=result["images"][shot.name]:
        raise ValueError("Image or saved review changed")
    shot.unlink()
    return saved

if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__);p.add_argument("label");p.add_argument("engine",choices=["nx","fork"])
    p.add_argument("scene",choices=["field","kokiri"]);p.add_argument("verdict",choices=["pass","fail"]);p.add_argument("note")
    a=p.parse_args();print(review(a.label,a.engine,a.scene,a.verdict=="pass",a.note))
