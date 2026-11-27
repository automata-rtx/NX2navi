"""Exercise short-span checkpoint joins and refusal controls without running the game."""
from short_span import observations, window


def sample(frame, level, n, zero=False):
    draws = 0 if zero else 160*n
    compared = 0 if zero else 130*n
    equal = 0 if zero else 100*n
    values = dict(draws=draws, compared=compared, candidates=2000*n, observed_equal=equal,
                  owner_or_patch=120*n if not zero else 0, declare_ns=draws*4, replay_ns=draws*8,
                  compatible_declare_ns=equal*4, compatible_replay_ns=equal*8)
    counters = " ".join(f"{key}={value}" for key,value in values.items())
    reasons = f"first_diff(pipeline,target,dynamic)={compared-equal},0,0"
    return f"[host] exec-span frame={frame} level={level} {counters} {reasons}"


rows = [sample(frame, level, i, level == "child") for i,frame in enumerate(range(130,191,10),1)
        for level in ("parent","child")]
footer = [f"exec-span frame=190 level={level} final=1" for level in ("parent","child")]
observed = observations(rows + footer, require_final=True)
first, last, score = window(observed, 135, 177)
assert (first,last) == (140,170)
assert score["parent"]["counts"]["compared"] == 390 and score["parent"]["counts"]["diff_pipeline"] == 90
assert score["parent"]["optimistic_covered_share_of_observed_work"] == 0.625
assert not score["parent"]["repeat_count_below_250"] and score["child"]["repeat_count_below_250"]
for bounds in ((139,159), (176,179)):
    try:
        window(observed, *bounds)
    except ValueError:
        pass
    else:
        raise AssertionError("Incomplete checkpoint coverage silently accepted")
try:
    observations(rows + [sample(150,"parent",600)])
except ValueError:
    pass
else:
    raise AssertionError("Inconsistent cumulative duplicate silently accepted")
try:
    observations(rows + footer[:1], require_final=True)
except ValueError:
    pass
else:
    raise AssertionError("Incomplete flush silently accepted")
print("Short span capture: cumulative delta, marker trims, zero child coverage, truncation and duplicate tests passed.")
