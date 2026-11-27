"""Seal the actual assisted prefix and bootstrap build plan."""
import argparse
from hashlib import file_digest
import json
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


OUT=Path(__file__).resolve().parents[1]
BUILD=OUT.parent
PARENT=BUILD/"resource-core-hybrid-player-tail-repair"
BOOTSTRAP=BUILD/"resource-core-hybrid-indirect-bootstrap/lane/runtime"
LANE=OUT/"lane/runtime"
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument("--bank",type=Path)
args=parser.parse_args()
sha="67b09af3105008f5003eb253316b8a4d4f0ab838f1920b67a396fd6833bf2b19"


def digest(path):
    with path.open("rb") as f:
        return file_digest(f,"sha256").hexdigest()


receipt=json.loads((PARENT/"verified-build.json").read_bytes())
manifest=json.loads((PARENT/"input-manifest.json").read_bytes())
assert digest(PARENT/"ocarina.exe")==receipt["sha256"]==sha
(LANE/"texture_indirect_arena.inc").write_bytes((BOOTSTRAP/"texture_indirect_arena.inc").read_bytes())
if args.bank:
    bank=args.bank.resolve(strict=True)
    source=bank/"vk_exec_draw.c"
    assert source.is_file()
    shared=BUILD/"resource-core-hybrid-player-retained-heap-fixed/inputs/runtime/vk_exec_draw.c"
    with TemporaryDirectory(dir=OUT/"offline") as scratch:
        clean=[]
        for i,item in enumerate((PARENT/"inputs/runtime/vk_exec_draw.c",shared,source)):
            copy=Path(scratch)/f"{i}.c"
            copy.write_bytes(item.read_text(encoding="utf-8").encode())
            clean.append(str(copy))
        result=subprocess.run(["git","merge-file","-p","--diff3",*clean],capture_output=True)
    if result.returncode:
        (OUT/"offline/conflict-vk_exec_draw.c").write_bytes(result.stdout+result.stderr)
        raise ValueError("Resolve bank admission and authored journal conflict")
    opt_in=b'rt_knob("NAMED_DESCRIPTOR_SPARES", "0")'
    default=b'rt_knob("NAMED_DESCRIPTOR_SPARES", "1")'
    assert result.stdout.count(opt_in)==1
    (LANE/"vk_exec_draw.c").write_bytes(result.stdout.replace(opt_in, default))

files={p.relative_to(OUT/"lane").as_posix():digest(p) for p in sorted(LANE.iterdir())}
assert all(manifest["effective_source_inputs"].get(name)!=value for name,value in files.items())
(OUT/"lane.json").write_text(json.dumps({"layout_changes":False,"files":list(files)},indent=2)+"\n",encoding="utf-8")
(OUT/"offline/composition.json").write_text(json.dumps({"parent":sha,"bank":str(args.bank),"files":files},indent=2)+"\n",encoding="utf-8")

recipe=(PARENT/"build_candidate.py").read_text(encoding="utf-8")
recipe=recipe.replace("BASELINE = OUT / 'baseline-9066d719'", f"""TAIL_PARENT = OUT.parent / '{PARENT.name}'
TAIL_SHA = {sha!r}
TAIL_INPUT = {receipt["input_manifest_sha256"]!r}
TAIL_ARCHIVE = {receipt["archive_sha256"]!r}
BASELINE = OUT / 'baseline-67b09af3'""")
recipe=recipe.replace('    control = previous["baseline_link_control"]',
    """    previous, ordered, linked = verify_previous(hybrid, linked, ordered, TAIL_PARENT, TAIL_SHA,
        TAIL_INPUT, TAIL_ARCHIVE, FIELD_SHA)
    control = previous["baseline_link_control"]""")
start,end=recipe.index("NATIVE_UNITS = "),recipe.index("OPTIONAL_UNITS")
recipe=recipe[:start]+"NATIVE_UNITS = {'perf.c','vk_exec_draw.c','resource_core_registry.c'}\n"+recipe[end:]
recipe=recipe.replace("ZipFile(FIELD_PARENT /","ZipFile(TAIL_PARENT /")
recipe=recipe.replace('check_runnable(FIELD_PARENT, FIELD_SHA)','check_runnable(TAIL_PARENT, TAIL_SHA)')
for label in ('"exe_sha256"','"parent_exe_sha256"','"parent"'):
    recipe=recipe.replace(label+": FIELD_SHA",label+": TAIL_SHA")
recipe=recipe.replace('FIELD_SHA[:8]} with','TAIL_SHA[:8]} with')
recipe=recipe.replace('"parent_input_manifest_sha256": FIELD_INPUT','"parent_input_manifest_sha256": TAIL_INPUT')
(OUT/"build_candidate.py").write_text(recipe,encoding="utf-8")

schema=json.loads((PARENT/"offline/schema.json").read_bytes())+json.loads((OUT/"offline/schema-extra.json").read_bytes())
(OUT/"offline/schema.json").write_text(json.dumps(schema,indent=2)+"\n",encoding="utf-8")
scorer=(PARENT/"offline/score_bundle.py").read_text(encoding="utf-8")
scorer=scorer.replace('APP[b"NX2CAD6\\0"] = struct.Struct(f"<QQq{24+len(PRECISION)}Q")',
    'APP[b"NX2CAD6\\0"] = struct.Struct(f"<QQq{24+57}Q")\nAPP[b"NX2CAD7\\0"] = struct.Struct(f"<QQq{24+len(PRECISION)}Q")')
scorer=scorer.replace('b"NX2CAD5\\0", b"NX2CAD6\\0")','b"NX2CAD5\\0", b"NX2CAD6\\0", b"NX2CAD7\\0")')
scorer=scorer.replace('if blob[:8] == b"NX2CAD6\\0":','if blob[:8] in (b"NX2CAD6\\0", b"NX2CAD7\\0"):')
anchor='    lines.extend(["", f"Wall outside'
scorer=scorer.replace(anchor,'''    if blob[:8] == b"NX2CAD7\\0":
        lines.extend(["", f"Partial capture accepted {totals['capture_range_accepted']:,}; "
            f"rechecked rows {totals['capture_range_rechecked_rows']:,}; "
            f"unavailable {totals['capture_range_unavailable']:,}; "
            f"late recheck failures {totals['capture_range_recheck_failed']:,}."])
'''+anchor)
compile(scorer,"score_bundle.py","exec")
(OUT/"offline/score_bundle.py").write_text(scorer,encoding="utf-8")
for f in ("compare_bundle.py","score_waits.py"):
    (OUT/"offline"/f).write_bytes((PARENT/"offline"/f).read_bytes())
bench=(PARENT/"benchmark.ps1").read_text(encoding="utf-8")
bench=bench.replace("9066d7190693991a01e8e1cc36e7c951f363e94ee0d7960ad11a4c9413cf9023",sha)
(OUT/"benchmark.ps1").write_text(bench,encoding="utf-8")
