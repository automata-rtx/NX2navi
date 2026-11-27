"""Offline checks only: no game, desktop, personal profile or shared cache access."""
from pathlib import Path
import json, tempfile, unittest
from unittest.mock import patch
from control import Client, alignment_errors, run_condition, validate_plan, publish_command
from analyze import stats, compare, audit
from session import compress, ensure_owned

REF=dict(base="338adb588f5a26501a29d66159600aaa31e9a413",area="Village",player=[1,2,3],camera=[1,3,2],forward=[0,0,1],
         day_seconds=45000,camera_age_ms=1,day_age_ms=1)
PLACES=[dict(area="Field",start="A"),dict(area="Forest",start="B"),dict(area="Village",start="C")]
PLAN=dict(schema=1,visits=[dict(area="Field",start="A"),dict(area="Forest",start="B")],
          **{"return":dict(area="Village",start="C")})

class Fake:
    def __init__(self,root,fail=None):self.root=Path(root);self.calls=[];self.fail=fail
    def command(self,verb,*args,**kw):
        self.calls.append((verb,args))
        if verb==self.fail:raise RuntimeError("synthetic failure")
        return dict(REF,id=123,world_us=5000000,ok=True,turn_degrees=-359)
    def wait(self,ms):self.calls.append(("wait",(ms,)))
    def catalog(self):return PLACES
    def snapshot(self,tag):self.calls.append(("snapshot",(tag,)));return {}

class Tests(unittest.TestCase):
    def fixture(self,root):
        import csv
        root=Path(root);(root/"timing/dump").mkdir(parents=True);(root/"control").mkdir()
        settings=dict(DLSS="quality",TAA="dlss",FRAMEGEN="dlss",FRAMEGEN_MULTIPLIER="2",FPS_LIMIT="unlimited",REPLAY_ASYNC="0",INPUT="auto")
        (root/"session.json").write_text(json.dumps(dict(exit_code=0,settings=settings,stage=dict(exe_hash="test",dll_hashes={}),save_hashes={},ini="")))
        (root/"condition.json").write_text(json.dumps(dict(condition="fresh",reference=REF,aligned=REF,
            measurement=dict(id=42,turn_degrees=-359),route_file="control/route-42.tsv")))
        lines=["[host] gfx: window gained the focus"]
        for name,frame,world in [("movement-start",20,5000000),("walk-end",770,20000000),("turn-start",795,20500000),("movement-end",1020,25000000)]:
            lines.append(f"area-diag: id 42 tag fresh {name} frame {frame} world_us {world} qpc_ns {frame*20000000}")
            if name=="movement-start":lines.append("dlssg: through game frame 500: latest 2 frames/present, status 0")
        (root/"game.log").write_text("\n".join(lines))
        columns=["frame","t_ms","interval_ms","fence_ms","pipe_ms","tex_ms","draws","passes","submits","tex_new","tex_up","tex_reup"]
        with (root/"timing/dump/frames.tsv").open("w",newline="") as f:
            w=csv.writer(f,delimiter="\t");w.writerow(columns)
            for i in range(1,1051):w.writerow([i,i*20,20,2,0,0,3000,125,7,0,0,0])
        with (root/"delivery.tsv").open("w",newline="") as f:
            w=csv.writer(f,delimiter="\t");w.writerow(["frame","queued_ns","flip_end_ns","shown"])
            for i in range(1,1051):w.writerow([i,i*20000000,i*20000000+300000,1])
        with (root/"control/route-42.tsv").open("w",newline="") as f:
            w=csv.writer(f,delimiter="\t");w.writerow(["frame","world_us","phase","day","px","py","pz","cx","cy","cz","fx","fy","fz"])
            for i in range(20,1021):w.writerow([i,5000000+(i-20)*20000,0 if i<770 else 2,45000,1,2,3,1,3,2,0,0,1])
        (root/"timing/dump/events.tsv").write_text("# texture events: frames 1-1050\nframe\tevent\tdetail\tus\n1\tup\t0 WriteTexels\t1\n500\tdrop\tpast count limit\t0\n")
    def test_audit_complete_capture_and_missing_frame(self):
        with tempfile.TemporaryDirectory() as d:
            self.fixture(d);result=audit(d)
            self.assertTrue(result["accepted"],result["errors"])
            self.assertEqual(result["walk"]["average_fps"],50)
            p=Path(d)/"timing/dump/frames.tsv";lines=p.read_text().splitlines();p.write_text("\n".join(l for l in lines if not l.startswith("100\t")))
            result=audit(d);self.assertFalse(result["accepted"])
            self.assertIn("Missing 1 scored frames",result["errors"])
    def test_audit_rejects_focus_loss_and_wrong_fg(self):
        with tempfile.TemporaryDirectory() as d:
            self.fixture(d);p=Path(d)/"game.log"
            p.write_text(p.read_text().replace("latest 2 frames/present","latest 1 frames/present").replace("dlssg:","window lost the focus\ndlssg:"))
            result=audit(d);self.assertFalse(result["accepted"])
            self.assertIn("Game not focused throughout scored route",result["errors"])
            self.assertIn("Missing/incorrect actual FG2X status",result["errors"])
    def test_audit_rejects_truncated_texture_ring(self):
        with tempfile.TemporaryDirectory() as d:
            self.fixture(d);p=Path(d)/"timing/dump/events.tsv"
            p.write_text(p.read_text().replace("1\tup","100\tup"))
            self.assertIn("Texture-event ring does not cover scored route",audit(d)["errors"])
    def test_alignment_rejects_camera_and_position(self):
        self.assertEqual(alignment_errors(REF,REF),[])
        self.assertIn("camera direction",alignment_errors(dict(REF,forward=[1,0,0]),REF))
        self.assertIn("player position",alignment_errors(dict(REF,player=[2,2,3]),REF))
        self.assertIn("stale telemetry",alignment_errors(dict(REF,camera_age_ms=251),REF))
    def test_no_implicit_destination_fallback(self):
        validate_plan(PLAN,PLACES,REF)
        with self.assertRaises(ValueError):validate_plan(dict(PLAN,visits=[dict(area="Field",start="typo"),PLAN["visits"][1]]),PLACES,REF)
        with self.assertRaises(ValueError):validate_plan(dict(PLAN,visits=[PLAN["visits"][0]]),PLACES,REF)
    def test_tour_precedes_reset_and_measure(self):
        with tempfile.TemporaryDirectory() as d:
            c=Fake(d);r=run_condition(c,"tour",REF,PLAN)
            verbs=[v for v,a in c.calls]
            self.assertEqual(verbs.count("warp"),3)
            self.assertLess(max(i for i,v in enumerate(verbs) if v=="warp"),verbs.index("align"))
            self.assertLess(verbs.index("day"),verbs.index("measure"))
            self.assertFalse(r["accepted"])
            self.assertEqual(next(args for v,args in c.calls if v=="day"),(44760,))
            with self.assertRaises(RuntimeError):run_condition(c,"fresh",REF)
    def test_failed_warp_never_runs_route(self):
        with tempfile.TemporaryDirectory() as d:
            c=Fake(d,fail="warp")
            with self.assertRaises(RuntimeError):run_condition(c,"tour",REF,PLAN)
            self.assertNotIn("measure",[v for v,a in c.calls])
            self.assertEqual(json.loads((Path(d)/"condition.json").read_text())["phase"],"failed")
    def test_metric_definition_and_missing_values(self):
        rows=[dict(interval_ms=str(x),**{k:"0" for k in ["fence_ms","pipe_ms","tex_ms","draws","passes","submits","tex_new","tex_up","tex_reup"]}) for x in [10,20,30]]
        self.assertEqual(stats(rows)["average_fps"],50)
        with self.assertRaises(ValueError):stats([])
    def test_comparison_rejects_nonmatching_route(self):
        x=dict(accepted=True,identity={},trajectory={"0":REF})
        y=dict(x,trajectory={"0":dict(REF,player=[100,2,3])})
        self.assertFalse(compare(x,y)["comparable"])
        with self.assertRaises(ValueError):compare(dict(x,accepted=False),y)
    def test_commands_have_exclusive_controller(self):
        with tempfile.TemporaryDirectory() as d:
            c=Client(d)
            try:
                with self.assertRaises(FileExistsError):Client(d)
            finally:c.close()
    def test_command_publication_retries_windows_reader_collision(self):
        import os
        with tempfile.TemporaryDirectory() as d:
            tmp=Path(d)/"command.tmp"; target=Path(d)/"command.txt"
            tmp.write_text("42 status\n"); target.write_text("41 status\n")
            original=os.replace
            error=PermissionError("reader holds file"); error.winerror=5
            calls=[]
            def replace(src,dst):
                calls.append((src,dst))
                if len(calls)<3:
                    self.assertEqual(target.read_text(),"41 status\n")
                    raise error
                return original(src,dst)
            with patch("control.os.replace",side_effect=replace):
                publish_command(tmp,target)
            self.assertEqual(len(calls),3)
            self.assertEqual(target.read_text(),"42 status\n")
            self.assertFalse(tmp.exists())
    def test_command_publication_failure_is_bounded_and_preserves_old_command(self):
        with tempfile.TemporaryDirectory() as d:
            tmp=Path(d)/"command.tmp"; target=Path(d)/"command.txt"
            tmp.write_text("42 status\n"); target.write_text("41 status\n")
            error=PermissionError("persistent denial"); error.winerror=5
            with patch("control.os.replace",side_effect=error) as replace:
                with self.assertRaises(PermissionError):publish_command(tmp,target,timeout=0)
                self.assertEqual(replace.call_count,1)
            self.assertEqual(target.read_text(),"41 status\n")
            self.assertFalse(tmp.exists())
    def test_compression_is_lossless_and_owned_only(self):
        import gzip
        with tempfile.TemporaryDirectory() as d:
            p=Path(d)/"data.tsv";data=b"frame\tms\n1\t16.7\n"*200;p.write_bytes(data)
            compress(p);self.assertFalse(p.exists());self.assertEqual(gzip.open(str(p)+".gz","rb").read(),data)
            with self.assertRaises(ValueError):ensure_owned(Path(d),Path(d))
            with self.assertRaises(ValueError):ensure_owned(Path(d).parent,Path(d))

if __name__=="__main__":unittest.main()
