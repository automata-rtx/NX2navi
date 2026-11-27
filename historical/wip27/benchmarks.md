# WIP27 matched benchmark

Three warm-ups and three scored runs per save. The six scored runs passed movement, visual and compile-stutter checks. The table uses the median across the three runs for each statistic and counts successful Vulkan presentation calls. Both games used 3440×1440 and fixed DLSS Quality before bloom.

| Route | Build | Avg FPS | Median FPS | 5% low | 1% low |
|---|---|---:|---:|---:|---:|
| Hyrule Field | Previous full replay | 15.06 | 16.93 | 8.31 | 5.22 |
| Hyrule Field | WIP27 | 18.71 | 19.63 | 14.53 | 11.83 |
| Hyrule Field | Triforce | 116.42 | 123.34 | 91.28 | 69.48 |
| Kokiri Forest | Previous full replay | 10.73 | 10.92 | 8.59 | 5.19 |
| Kokiri Forest | WIP27 | 13.22 | 13.24 | 10.46 | 9.52 |
| Kokiri Forest | Triforce | 82.80 | 90.73 | 56.67 | 41.45 |

WIP27 averaged roughly 16% of Triforce's frame rate in both saves. Draw preparation outside the named-table steps still accounted for about 17.3 ms per Field delivery and 26.0 ms per Kokiri delivery. These figures cover the entire preparation step, including required work.

Across all six WIP27 movement recordings, application frames averaged 53.22 ms in Field and 75.60 ms in Kokiri (median of three route means). Replay occupied 44.86 and 68.08 ms. The matched Triforce replay occupied 6.51 and 10.20 ms. In WIP27, gaps when the next GPU submission had yet to arrive averaged about 40 and 57 ms. Those gaps overlap CPU replay.

WIP27 took one screenshot during movement. The historical runs took theirs at entry. The caches were warm in each suite, with different startup preparation. [Per-run evidence](formal-comparison.json).
