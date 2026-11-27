"""Use the existing finite ordered authority epoch when sealing an original prefix."""
from hashlib import file_digest
import json
from pathlib import Path


OUT=Path(__file__).resolve().parents[1]
BASE=OUT.parent/"resource-core-hybrid-player-retained-heap-fixed"
INPUT=BASE/"inputs/runtime"
LANE=OUT/"lane/runtime"
LANE.mkdir(parents=True,exist_ok=True)
SHA="9066d7190693991a01e8e1cc36e7c951f363e94ee0d7960ad11a4c9413cf9023"
manifest=json.loads((BASE/"input-manifest.json").read_bytes())


def digest(path):
    with path.open("rb") as f:
        return file_digest(f,"sha256").hexdigest()


def edit(name,pairs):
    source=INPUT/name
    assert digest(source)==manifest["effective_source_inputs"]["runtime/"+name]
    s=source.read_text(encoding="utf-8")
    for a,b in pairs:
        if s.count(a)!=1:
            raise ValueError((name,a))
        s=s.replace(a,b)
    (LANE/name).write_text(s,encoding="utf-8")


assert digest(BASE/"ocarina.exe")==SHA
counters = ("proof_race_mapping","proof_race_protection","proof_race_bytes","proof_race_ordered",
            "proof_race_closed","proof_legacy_only_accepted")
edit("route_cadence.h", [
    ("    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS",
     "".join(f"    CAD_{key.upper()},\n" for key in counters)+"    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS"),
])
edit("route_cadence.inc", [
    ("sizeof(RouteCadenceApp) == 624", f"sizeof(RouteCadenceApp) == {624 + 8*len(counters)}"),
    ('{"NX2CAD5", route_cadence_apps,', '{"NX2CAD6", route_cadence_apps,'),
])
edit("texture_table_draw.inc", [
    ("    uint64_t mapping, protection, bytes, authority;", "    uint64_t mapping, protection, bytes, ordered, legacy;"),
    ("""    return (NamedTableProofEpoch){mem_mapping_serial(), mem_protection_serial(),
        vk_mem_dependency_serial(), rc_registry_authority_epoch(rc_registry_runtime())};""",
     """    RcRegistry *registry = rc_registry_runtime();
    return (NamedTableProofEpoch){mem_mapping_serial(), mem_protection_serial(),
        vk_mem_dependency_serial(), rc_registry_ordered_epoch(registry), rc_registry_authority_epoch(registry)};"""),
    ("""static int named_table_proof_epoch_current(NamedTableProofEpoch before) {
    const NamedTableProofEpoch now = named_table_proof_epoch();
    return before.mapping && before.protection && before.bytes && before.authority &&
        now.mapping == before.mapping && now.protection == before.protection &&
        now.bytes == before.bytes && now.authority == before.authority;
}""",
     """static int named_table_proof_epoch_current(NamedTableProofEpoch before, RcRegistryPosition at) {
    static int mode;
    if (!mode) mode = rt_knob("TEXTURE_TABLE_ORDERED_PROOF", "1") == 1 ? 2 : 1;
    // This read position was declared before the draw and remains owned by its recorder.
    // A later positioned producer or a cancellation cannot change what that finite read can see.
    // Earlier writes and unknown producers still invalidate the ordered epoch, as do lost authority
    // and every mapping, protection or byte observation transition.
    const int open = rc_registry_position_open(rc_registry_runtime(), at);
    const NamedTableProofEpoch now = named_table_proof_epoch();
    const int mapping = before.mapping && now.mapping == before.mapping;
    const int protection = before.protection && now.protection == before.protection;
    const int bytes = before.bytes && now.bytes == before.bytes;
    const int ordered = before.ordered && now.ordered == before.ordered;
    const int legacy = before.legacy && now.legacy == before.legacy;
    const int usable = open && mapping && protection && bytes && before.legacy && now.legacy &&
        (mode == 2 ? ordered : legacy);
    if (route_cadence_on && (!usable || !legacy)) {
        if (!mapping) route_cadence_add(CAD_PROOF_RACE_MAPPING, 1);
        if (!protection) route_cadence_add(CAD_PROOF_RACE_PROTECTION, 1);
        if (!bytes) route_cadence_add(CAD_PROOF_RACE_BYTES, 1);
        if (!ordered) route_cadence_add(CAD_PROOF_RACE_ORDERED, 1);
        if (!open) route_cadence_add(CAD_PROOF_RACE_CLOSED, 1);
        if (usable && !legacy) route_cadence_add(CAD_PROOF_LEGACY_ONLY_ACCEPTED, 1);
    }
    return usable;
}"""),
    ("if (proof_mode && !named_table_proof_epoch_current(proof_epoch))", "if (proof_mode && !named_table_proof_epoch_current(proof_epoch, at))"),
    ("journal_ok && named_table_proof_epoch_current(proof_epoch);", "journal_ok && named_table_proof_epoch_current(proof_epoch, position);"),
])
(OUT/"offline/extra-schema.json").write_text(json.dumps(counters,indent=2)+"\n",encoding="utf-8")
(OUT/"offline/source-closure.json").write_text(json.dumps({
    "parent":SHA,"sources":{p.name:digest(p) for p in sorted(LANE.iterdir())}
},indent=2)+"\n",encoding="utf-8")
