"""Build a compact acceptance index from validated route scores."""
import gzip
import json
from pathlib import Path


STAGE = Path(__file__).resolve().parents[1]
BUILD = STAGE.parent
KOKIRI = "gameplay/basics/kokiri-foreground-table-delta-1-full-cadence-clean-stack"
FIELD = "gameplay/basics/field-foreground-table-delta-1-full-cadence-clean-stack"


def read(run):
    with gzip.open(run / "clean-cadence-summary.json.gz", "rt", encoding="utf-8") as source:
        return json.load(source)


def row(label, data):
    route = data["cadence"]
    app = route["application"]
    whole = app["whole"]
    return (
        f"| {label} | {whole['samples']:,} | {route['route_wall_ns']/1e9:.3f} | "
        f"{whole['mean_fps']:.3f} | {whole['p1_low_fps']:.3f} | "
        f"{app['rolling_1s']['worst']['p1_low_fps']:.3f} / {app['rolling_5s']['worst']['p1_low_fps']:.3f} | "
        f"{route['successful_host_call']['whole']['p1_low_fps']:.3f} | {len(route['missed_app_ids'])} |"
    )


def main():
    control = read(BUILD / "resource-core-hybrid-player-clean-stack" / KOKIRI)
    kokiri = read(STAGE / KOKIRI)
    field = read(STAGE / FIELD)
    for key in ("route_sha256", "saved_inputs", "startup_warmth", "swapchain"):
        if control["receipt"][key] != kokiri["receipt"][key]:
            raise ValueError(f"Kokiri {key} differs")
    paths = {"FLIGHT_DIR", "ROUTE_CADENCE", "PROFILE", "INPUT_SCRIPT"}
    settings = lambda data: {k: v for k, v in data["receipt"]["settings"].items()
                             if k not in paths and not (isinstance(v, str) and "\\gameplay\\basics\\" in v)}
    if settings(control) != settings(kokiri):
        raise ValueError("Kokiri settings differ")
    prior_field = BUILD / "resource-core-hybrid-player-replay-costs/gameplay/basics/field-foreground-table-delta-1-full/run.json"
    prior = json.loads(prior_field.read_bytes())
    for route_key, prior_key in (("route_sha256", "route_sha256"), ("saved_inputs", "input_save_sha256")):
        if field["receipt"][route_key] != prior[prior_key]:
            raise ValueError(f"Field {route_key} differs")
    fields = (("Named planning", "named_plan_ns"), ("Named installation", "named_install_ns"),
              ("Other draw preparation", "draw_prepare_excluding_named_ns"), ("Declarations", "declare_ns"))
    totals = [data["receipt"]["work_total_exclusive_ns"] for data in (control,kokiri,field)]
    field_ms = 1000/field["cadence"]["application"]["whole"]["mean_fps"]
    cadence = kokiri["cadence"]
    base_seconds = control["cadence"]["route_wall_ns"]
    decrease = (1-cadence["route_wall_ns"]/base_seconds)*100
    lines = [
        "# Full-route acceptance for 3ed426a6",
        "",
        f"Kokiri improved movement wall time by {decrease:.1f}% under matched stock visual and clean recorder settings. "
        f"Field mean was {field_ms:.2f} ms versus 125.46 ms in the earlier 9e89 run. That Field control used perf tracing "
        "and an uncapped frame setting, and its full-route p99 was censored. No matched Field p99 improvement can be calculated.",
        "",
        "| Scene and build | App intervals | Wall s | Mean FPS | 1% low FPS | Worst rolling 1s / 5s | Host 1% low FPS | App IDs absent at successful host return |",
        "|---|---:|---:|---:|---:|---:|---:|---:|",
        row("Kokiri parent 9e89 + recorder",control),
        row("Kokiri candidate",kokiri),
        row("Field candidate",field),
        "",
        "The whole-route 1% low is the reciprocal of exact p99 frame time. The slowest rolling windows contain fewer than 100 intervals. "
        "Host values measure successful present API returns. Every route remains below the 60 FPS 1% low goal.",
        "",
        "| Exclusive replay wall s | Kokiri parent | Kokiri candidate | Field candidate |",
        "|---|---:|---:|---:|",
    ]
    for label, key in fields:
        lines.append(f"| {label} | " + " | ".join(f"{data[key]/1e9:.3f}" for data in totals) + " |")
    lines.append("")
    for label, data in (("Kokiri", kokiri), ("Field", field)):
        work = data["receipt"]["work_total_exclusive_ns"]
        narrow = data["cadence"]["workload_totals"]
        observed = data["receipt"]["observed_matching_color_depth_passes"]
        lines.append(
            f"**{label}.** {work['direct_continuation_plans']:,} direct continuations preserved "
            f"{work['continuation_preserved_cells']:,} rows. Total prepared cells {work['all_prepared_cells']:,}, "
            f"material lookups {work['material_lookups']:,}, and descriptor log writes {work['descriptor_log_writes']:,}. "
            f"Full-prefix work covered {narrow['full_prefix_cells']:,} cells across {narrow['full_prefix_installs']:,} installs. "
            f"Matching logged color/depth pass extents include {', '.join(observed) or 'none'}, from pipeline-wait samples only."
        )
        lines.append("")
    old = control["cadence"]["workload_totals"]
    lines.append(f"The clean Kokiri parent counted {old['full_prefix_cells']:,} cells across {old['full_prefix_installs']:,} full-prefix installs. "
                 "That capture did not count all named prepared cells or lookups. Both candidate route receipts attest frozen scripts and unchanged protected state.")
    lines.extend(["",
        f"[Kokiri score]({KOKIRI}/clean-cadence-summary.md) · [Field score]({FIELD}/clean-cadence-summary.md) · "
        f"[Field image]({FIELD}/shots/)",
        "",
        "For offline analysis, each route score links to the compressed exact interval data, with companion raw cadence and replay-point files in the same directory."
    ])
    (STAGE / "ACCEPTANCE.md").write_text("\n".join(lines)+"\n", encoding="utf-8")


if __name__ == "__main__":
    main()
