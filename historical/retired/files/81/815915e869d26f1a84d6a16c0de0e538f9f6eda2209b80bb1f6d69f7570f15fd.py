import argparse
import gzip
import re

parser = argparse.ArgumentParser(description="Summarize opt-in replay split counters per interval.")
parser.add_argument("log")
parser.add_argument("--from-frame", default=0, type=int)
args = parser.parse_args()
with (gzip.open if args.log.endswith(".gz") else open)(args.log, "rt", encoding="utf-8", errors="replace") as log:
    rows = []
    replay_ms = {}
    for line in log:
        if "replay split: frame=" in line:
            rows.append(dict((key, int(value)) for key, value in re.findall(r"(\w+)=(\d+)", line)))
        elif "replay avg " in line:
            match = re.search(r"perf: frame (\d+): .* replay avg ([\d.]+) ms;", line)
            if match:
                replay_ms[int(match[1])] = float(match[2])
if len(rows) < 2:
    raise SystemExit("Two replay split snapshots are required")
stages = ("setup", "snapshot", "resume", "walk", "tail")
for start, end in zip(rows, rows[1:]):
    if start["frame"] < args.from_frame:
        continue
    n = end["frame"] - start["frame"]
    if n <= 0 or any(end[key] < start[key] for key in start):
        raise SystemExit("Replay split snapshots are not cumulative")
    def delta(key):
        return end[key] - start[key]
    def ms(key):
        return delta(key + "_ns") / (n * 1e6)
    folded = " ".join(f"{stage}={ms(stage):.2f}" for stage in stages)
    total = sum(ms(stage) for stage in stages)
    surrounding = replay_ms.get(end["frame"])
    gap = f" wider_replay={surrounding:.2f} gap={surrounding - total:.2f}" if surrounding is not None and n == 60 else ""
    print(f"{start['frame']}-{end['frame']} submits/frame={delta('submits')/n:.1f} "
          f"ms/frame record={total:.2f}{gap} {folded} "
          f"prefixes_in_walk desc={delta('descriptor_prefix_n')}/{ms('descriptor_prefix'):.2f} "
          f"writer={delta('writer_prefix_n')}/{ms('writer_prefix'):.2f} "
          f"effects_sampled n={delta('effect_samples')} "
          f"declare_est={32*ms('declare_sample'):.2f} retire_est={32*ms('retire_sample'):.2f}")

