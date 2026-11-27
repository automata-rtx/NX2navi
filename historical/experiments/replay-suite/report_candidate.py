"""Compare only route-qualified 2NX runs with the frozen baseline; retain a compact table."""
import csv
import json
from pathlib import Path
from statistics import median
import sys

OUT=Path(__file__).resolve().parent
MATCH=OUT.parent
sys.path.insert(0,str(MATCH))
from match_score import BUNDLE

KEYS=("average_fps","median_fps","p5_low_fps","p1_low_fps")


def measure(folder):
    metrics=json.loads((folder/"run.json").read_bytes())["metrics"]
    first,last=metrics["first_present"],metrics["last_present"]
    work=metrics["diagnostics"]["work_total_exclusive_ns"]
    row={k:metrics["fps_distributions"]["successful_host_call"][k] for k in KEYS}
    row.update({k.removesuffix("_ns")+"_ms":work[k]/(last-first)/1e6 for k in BUNDLE["CPU"]})
    row["application_p1_low_fps"]=metrics["fps_distributions"]["application"]["p1_low_fps"]
    row["missed_present_pct"]=100*len(metrics["missed_app_ids"])/(last-first+1)
    app=BUNDLE["read_capture"](folder/"cadence.bin.gz")[0]
    slowest=max(((b[1]-a[1],b) for a,b in zip(app,app[1:]) if first<b[0]<=last),key=lambda pair:pair[0])
    row["worst_application_ms"]=slowest[0]/1e6
    fields=BUNDLE["WORK"][:-2]+BUNDLE["EXTRA"]+BUNDLE["PRECISION"]
    samples=[dict(zip(fields,b[12:-2])) for b in app if first<b[0]<=last]
    row["max_frontier_rows_in_frame"]=max(s["dirty_frontier_rows"] for s in samples)
    row["max_material_lookups_in_frame"]=max(s["material_lookups"] for s in samples)
    return row


def main():
    data=json.loads((OUT/"scores.json").read_bytes())
    prior=json.loads((MATCH/"comparison/qualification.json").read_bytes())["attempts"]
    table=[]
    for scene in ("kokiri","field"):
        for version,rows in (("baseline",prior),("candidate",data)):
            runs=[r for r in rows if r.get("engine","nx")=="nx" and r["scene"]==scene and r["status"]=="qualified" and
                  (version!="baseline" or r["attempt"].startswith("scored-before-bloom-"))]
            assert len(runs)==3,(scene,version,len(runs))
            measurements=[measure(MATCH/"runs"/r["attempt"]/("nx-"+scene)) for r in runs]
            for r,m in zip(runs,measurements):
                table.append(dict(scene=scene,build=version,attempt=r["attempt"],**m))
            table.append(dict(scene=scene,build=version,attempt="median",**{k:median(x[k] for x in measurements) for k in measurements[0]}))
    with (OUT/"comparison.csv").open("w",newline="",encoding="utf-8") as f:
        writer=csv.DictWriter(f,fieldnames=list(table[0]))
        writer.writeheader()
        writer.writerows(table)
    for row in table:
        if row["attempt"]=="median":
            print(row["scene"],row["build"],{k:round(v,2) for k,v in row.items() if isinstance(v,(int,float))})

if __name__=="__main__":
    main()
