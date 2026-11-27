"""Stage the authored journal successor and finite prefix repairs on the exact proved Field bundle."""
from hashlib import file_digest
import json
from pathlib import Path


OUT=Path(__file__).resolve().parents[1]
BUILD=OUT.parent
PARENT=BUILD/"resource-core-hybrid-player-retained-heap-fixed"
PROOF=BUILD/"resource-core-hybrid-player-ordered-prefix"
JOURNAL=BUILD/"resource-core-hybrid-indirect-journal"
LANE=OUT/"lane/runtime"
LANE.mkdir(parents=True,exist_ok=True)
HASH="9066d7190693991a01e8e1cc36e7c951f363e94ee0d7960ad11a4c9413cf9023"


def digest(path):
    with path.open("rb") as f:
        return file_digest(f,"sha256").hexdigest()


receipt=json.loads((PARENT/"verified-build.json").read_bytes())
assert digest(PARENT/"ocarina.exe")==receipt["sha256"]==HASH
for stage in (PROOF,JOURNAL):
    for path in sorted((stage/"lane/runtime").iterdir()):
        assert path.is_file() and not (LANE/path.name).is_file(), path
        (LANE/path.name).write_bytes(path.read_bytes())
manifest=json.loads((PARENT/"input-manifest.json").read_bytes())
files={p.relative_to(OUT/"lane").as_posix():digest(p) for p in sorted(LANE.iterdir())}
assert all(manifest["effective_source_inputs"].get(name)!=sha for name,sha in files.items())
(OUT/"lane.json").write_text(json.dumps({"layout_changes":False,"files":list(files)},indent=2)+"\n",encoding="utf-8")

recipe=(PARENT/"build_candidate.py").read_text(encoding="utf-8")
recipe=recipe.replace("BASELINE = OUT / 'baseline-3ed426a6'", f"""FIELD_PARENT = OUT.parent / '{PARENT.name}'
FIELD_SHA = {HASH!r}
FIELD_INPUT = {receipt["input_manifest_sha256"]!r}
FIELD_ARCHIVE = {receipt["archive_sha256"]!r}
BASELINE = OUT / 'baseline-9066d719'""")
recipe=recipe.replace('    control = previous["baseline_link_control"]',"""    previous, ordered, linked = verify_previous(hybrid, linked, ordered, FIELD_PARENT, FIELD_SHA,
        FIELD_INPUT, FIELD_ARCHIVE, PUBLISHED_SHA)
    control = previous["baseline_link_control"]""")
recipe=recipe.replace('"vk_tonemap.c", "perf.c", "prof_win.c"}','"vk_tonemap.c", "perf.c", "prof_win.c", "fresh_deps.c"}')
start,end=recipe.index("NATIVE_UNITS = "),recipe.index("OPTIONAL_UNITS")
recipe=recipe[:start]+"NATIVE_UNITS = {'perf.c','vk_exec_draw.c'}\n"+recipe[end:]
recipe=recipe.replace("ZipFile(PUBLISHED_PARENT /","ZipFile(FIELD_PARENT /")
recipe=recipe.replace('check_runnable(PUBLISHED_PARENT, PUBLISHED_SHA)','check_runnable(FIELD_PARENT, FIELD_SHA)')
recipe=recipe.replace('PUBLISHED_SHA[:8]} with','FIELD_SHA[:8]} with')
recipe=recipe.replace('"parent_input_manifest_sha256": PUBLISHED_INPUT','"parent_input_manifest_sha256": FIELD_INPUT')
recipe=recipe.replace('"parent_exe_sha256": PUBLISHED_SHA','"parent_exe_sha256": FIELD_SHA')
recipe=recipe.replace('"exe_sha256": PUBLISHED_SHA','"exe_sha256": FIELD_SHA')
recipe=recipe.replace('"parent": PUBLISHED_SHA','"parent": FIELD_SHA')
(OUT/"build_candidate.py").write_text(recipe,encoding="utf-8")

schema=json.loads((PARENT/"offline/schema.json").read_bytes()) + json.loads((PROOF/"offline/extra-schema.json").read_bytes())
(OUT/"offline/schema.json").write_text(json.dumps(schema,indent=2)+"\n",encoding="utf-8")
parser=(PARENT/"offline/score_bundle.py").read_text(encoding="utf-8")
parser=parser.replace('APP[b"NX2CAD5\\0"] = struct.Struct(f"<QQq{24+len(PRECISION)}Q")',
     'APP[b"NX2CAD5\\0"] = struct.Struct(f"<QQq{24+51}Q")\nAPP[b"NX2CAD6\\0"] = struct.Struct(f"<QQq{24+len(PRECISION)}Q")')
parser=parser.replace('b"NX2CAD4\\0", b"NX2CAD5\\0")','b"NX2CAD4\\0", b"NX2CAD5\\0", b"NX2CAD6\\0")')
parser=parser.replace('            "[Per-interval precision counters](precision-intervals.tsv.gz)"])',
"""            "[Per-interval precision counters](precision-intervals.tsv.gz)"])
        if blob[:8] == b"NX2CAD6\\0":
            lines.extend(["", f"Finite proof accepted {totals['proof_legacy_only_accepted']:,} legacy-only changes; "
                f"hard rejections mapping/protection/bytes/ordered/closed "
                f"{totals['proof_race_mapping']:,}/{totals['proof_race_protection']:,}/"
                f"{totals['proof_race_bytes']:,}/{totals['proof_race_ordered']:,}/{totals['proof_race_closed']:,}."])""")
compile(parser,"score_bundle.py","exec")
(OUT/"offline/score_bundle.py").write_text(parser,encoding="utf-8")
(OUT/"offline/score_waits.py").write_bytes((PARENT/"offline/score_waits.py").read_bytes())
comp=(PARENT/"offline/compare_bundle.py").read_text(encoding="utf-8")
comp=comp.replace('    args = cli.parse_args()', '''
    cli.add_argument("--parent",type=Path,default=PARENT)
    args = cli.parse_args()''').replace('load(PARENT,name)','load(args.parent,name)')
comp=comp.replace('(path/"bundle-comparison.json")','(path/f"bundle-comparison-from-{a[\'executable_sha256\'][:8]}.json")')
compile(comp,"compare_bundle.py","exec")
(OUT/"offline/compare_bundle.py").write_text(comp,encoding="utf-8")
bench=(PARENT/"benchmark.ps1").read_text(encoding="utf-8")
bench=bench.replace("3ed426a666b341373cdf36f717946c5d89a7202e587b97a8c7a37d00c68c7275",HASH)
(OUT/"benchmark.ps1").write_text(bench,encoding="utf-8")
(OUT/"offline/composition.json").write_text(json.dumps({"parent":HASH,"sources":files},indent=2)+"\n",encoding="utf-8")
