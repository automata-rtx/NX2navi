"""Pin the full stock texture demand observed in the accepted paired gameplay."""
import hashlib
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent
proof = HERE.parents[1] / "resource-core-hybrid-converted-arrays/gameplay/visual-review.json"
data = proof.read_bytes()
source = json.loads(data)
candidate = {}
expected = {(128, 131), (142, 138)}
for save in ("field", "kokiri"):
    rows = source[save]["observed_large_compatibility_recipes"]
    assert {(row["nvn_format"], row["format"]) for row in rows} == expected
    for row in rows:
        assert row["in_world"] and not row["retained"] and row["target"] == 4 and row["view_type"] == 5
        assert (row["width"], row["height"], row["layers"], row["mips"], row["bytes"]) == (1365, 1365, 90, 11, 59212800)
        assert (row["authored_view_base"], row["authored_view_levels"], row["authored_view_layer"],
                row["authored_view_layers"]) == (0, 11, 0, 90)
    candidate[save] = [{key: row[key] for key in ("frame", "scene", "ordinal", "registration", "nvn_format", "format",
                        "width", "height", "layers", "mips", "bytes")} for row in rows]
receipt = {"visual_review_sha256": hashlib.sha256(data).hexdigest(), "stock_array_demand": candidate}
(HERE.parent / "stock-demand.json").write_text(json.dumps(receipt, indent=2) + "\n", encoding="utf-8")
