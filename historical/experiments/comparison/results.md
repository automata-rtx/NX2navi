# Matched route measurements

The timed interval covers movement from world second 5 through second 20 in Kokiri Forest or second 70 in Hyrule Field. Vulkan returns measure successful present calls. Actual display scan-out is outside the recorder's scope.

## Per-run results

| Attempt | Build | Route | Stream | Frames | Average FPS | Median FPS | 5% low | 1% low | Qualification |
|---|---|---|---|---:|---:|---:|---:|---:|---|
| scored-before-bloom-01 | TriforceFork e28a0d52 | Hyrule Field | Application returns | 7557 | 116.17 | 122.12 | 91.06 | 69.45 | qualified |
| scored-before-bloom-01 | TriforceFork e28a0d52 | Hyrule Field | Vulkan returns | 7557 | 116.17 | 122.11 | 90.98 | 69.48 | qualified |
| scored-before-bloom-01 | TriforceFork e28a0d52 | Kokiri Forest | Application returns | 1226 | 81.65 | 86.04 | 57.44 | 50.21 | qualified |
| scored-before-bloom-01 | TriforceFork e28a0d52 | Kokiri Forest | Vulkan returns | 1226 | 81.65 | 86.04 | 57.44 | 50.20 | qualified |
| scored-before-bloom-01 | 2NX2Navi f295e2c6 | Hyrule Field | Application returns | 981 | 10.52 | 12.81 | 9.20 | 4.52 | qualified |
| scored-before-bloom-01 | 2NX2Navi f295e2c6 | Hyrule Field | Vulkan returns | 963 | 10.33 | 12.85 | 9.10 | 4.25 | qualified |
| scored-before-bloom-01 | 2NX2Navi f295e2c6 | Kokiri Forest | Application returns | 227 | 11.10 | 10.84 | 8.81 | 8.26 | qualified |
| scored-before-bloom-01 | 2NX2Navi f295e2c6 | Kokiri Forest | Vulkan returns | 224 | 10.95 | 11.06 | 8.67 | 5.45 | qualified |
| scored-before-bloom-02 | TriforceFork e28a0d52 | Hyrule Field | Application returns | 7637 | 117.48 | 123.59 | 92.12 | 69.91 | qualified |
| scored-before-bloom-02 | TriforceFork e28a0d52 | Hyrule Field | Vulkan returns | 7637 | 117.48 | 123.63 | 92.10 | 69.90 | qualified |
| scored-before-bloom-02 | TriforceFork e28a0d52 | Kokiri Forest | Application returns | 1250 | 82.92 | 90.89 | 55.56 | 41.45 | qualified |
| scored-before-bloom-02 | TriforceFork e28a0d52 | Kokiri Forest | Vulkan returns | 1250 | 82.92 | 90.73 | 55.56 | 41.45 | qualified |
| scored-before-bloom-02 | 2NX2Navi f295e2c6 | Hyrule Field | Application returns | 1084 | 15.60 | 16.55 | 11.80 | 7.35 | qualified |
| scored-before-bloom-02 | 2NX2Navi f295e2c6 | Hyrule Field | Vulkan returns | 1066 | 15.34 | 16.74 | 11.74 | 6.03 | qualified |
| scored-before-bloom-02 | 2NX2Navi f295e2c6 | Kokiri Forest | Application returns | 227 | 10.92 | 10.69 | 8.55 | 7.85 | qualified |
| scored-before-bloom-02 | 2NX2Navi f295e2c6 | Kokiri Forest | Vulkan returns | 223 | 10.73 | 10.76 | 8.43 | 4.82 | qualified |
| scored-before-bloom-03 | TriforceFork e28a0d52 | Hyrule Field | Application returns | 7583 | 116.42 | 123.31 | 91.30 | 64.85 | qualified |
| scored-before-bloom-03 | TriforceFork e28a0d52 | Hyrule Field | Vulkan returns | 7583 | 116.42 | 123.34 | 91.28 | 64.81 | qualified |
| scored-before-bloom-03 | TriforceFork e28a0d52 | Kokiri Forest | Application returns | 1245 | 82.80 | 92.22 | 56.67 | 30.98 | qualified |
| scored-before-bloom-03 | TriforceFork e28a0d52 | Kokiri Forest | Vulkan returns | 1245 | 82.80 | 92.26 | 56.67 | 30.97 | qualified |
| scored-before-bloom-03 | 2NX2Navi f295e2c6 | Hyrule Field | Application returns | 1081 | 15.62 | 16.43 | 11.67 | 8.65 | qualified |
| scored-before-bloom-03 | 2NX2Navi f295e2c6 | Hyrule Field | Vulkan returns | 1064 | 15.37 | 16.67 | 11.79 | 7.26 | qualified |
| scored-before-bloom-03 | 2NX2Navi f295e2c6 | Kokiri Forest | Application returns | 227 | 10.80 | 10.77 | 8.37 | 7.47 | qualified |
| scored-before-bloom-03 | 2NX2Navi f295e2c6 | Kokiri Forest | Vulkan returns | 223 | 10.60 | 10.78 | 8.26 | 4.58 | qualified |

## Medians across measured runs

| Build | Route | Stream | Runs / requested | Average FPS | Median FPS | 5% low | 1% low |
|---|---|---|---:|---:|---:|---:|---:|
| TriforceFork e28a0d52 | Kokiri Forest | Application returns | 3 / 3 | 82.80 | 90.89 | 56.67 | 41.45 |
| TriforceFork e28a0d52 | Kokiri Forest | Vulkan returns | 3 / 3 | 82.80 | 90.73 | 56.67 | 41.45 |
| TriforceFork e28a0d52 | Hyrule Field | Application returns | 3 / 3 | 116.42 | 123.31 | 91.30 | 69.45 |
| TriforceFork e28a0d52 | Hyrule Field | Vulkan returns | 3 / 3 | 116.42 | 123.34 | 91.28 | 69.48 |
| 2NX2Navi f295e2c6 | Kokiri Forest | Application returns | 3 / 3 | 10.92 | 10.77 | 8.55 | 7.85 |
| 2NX2Navi f295e2c6 | Kokiri Forest | Vulkan returns | 3 / 3 | 10.73 | 10.78 | 8.43 | 4.82 |
| 2NX2Navi f295e2c6 | Hyrule Field | Application returns | 3 / 3 | 15.60 | 16.43 | 11.67 | 7.35 |
| 2NX2Navi f295e2c6 | Hyrule Field | Vulkan returns | 3 / 3 | 15.34 | 16.67 | 11.74 | 6.03 |

## Medians across qualified runs

| Build | Route | Stream | Runs / requested | Average FPS | Median FPS | 5% low | 1% low |
|---|---|---|---:|---:|---:|---:|---:|
| TriforceFork e28a0d52 | Kokiri Forest | Application returns | 3 / 3 | 82.80 | 90.89 | 56.67 | 41.45 |
| TriforceFork e28a0d52 | Kokiri Forest | Vulkan returns | 3 / 3 | 82.80 | 90.73 | 56.67 | 41.45 |
| TriforceFork e28a0d52 | Hyrule Field | Application returns | 3 / 3 | 116.42 | 123.31 | 91.30 | 69.45 |
| TriforceFork e28a0d52 | Hyrule Field | Vulkan returns | 3 / 3 | 116.42 | 123.34 | 91.28 | 69.48 |
| 2NX2Navi f295e2c6 | Kokiri Forest | Application returns | 3 / 3 | 10.92 | 10.77 | 8.55 | 7.85 |
| 2NX2Navi f295e2c6 | Kokiri Forest | Vulkan returns | 3 / 3 | 10.73 | 10.78 | 8.43 | 4.82 |
| 2NX2Navi f295e2c6 | Hyrule Field | Application returns | 3 / 3 | 15.60 | 16.43 | 11.67 | 7.35 |
| 2NX2Navi f295e2c6 | Hyrule Field | Vulkan returns | 3 / 3 | 15.34 | 16.67 | 11.74 | 6.03 |

## Qualification

- **fresh-warm-01 · TriforceFork · Hyrule Field**. warmup only. 
- **fresh-warm-01 · TriforceFork · Kokiri Forest**. warmup only. 
- **fresh-warm-01 · 2NX2Navi · Hyrule Field**. warmup only. 
- **fresh-warm-01 · 2NX2Navi · Kokiri Forest**. incomplete warmup. 
- **fresh-warm-02 · TriforceFork · Kokiri Forest**. warmup only. 
- **fresh-warm-02 · 2NX2Navi · Kokiri Forest**. warmup only. 
- **fresh-warm-03 · 2NX2Navi · Kokiri Forest**. warmup only. 
- **measured-before-bloom-02 · TriforceFork · Hyrule Field**. warmup only. 
- **measured-before-bloom-02 · 2NX2Navi · Hyrule Field**. warmup only. 
- **measured-before-bloom-03 · TriforceFork · Hyrule Field**. warmup only. 
- **measured-before-bloom-03 · TriforceFork · Kokiri Forest**. warmup only. 
- **measured-before-bloom-03 · 2NX2Navi · Hyrule Field**. warmup only. 
- **measured-before-bloom-03 · 2NX2Navi · Kokiri Forest**. warmup only. 
- **scored-before-bloom-01 · TriforceFork · Hyrule Field**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds
- **scored-before-bloom-01 · TriforceFork · Kokiri Forest**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds
- **scored-before-bloom-01 · 2NX2Navi · Hyrule Field**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds
- **scored-before-bloom-01 · 2NX2Navi · Kokiri Forest**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds
- **scored-before-bloom-02 · TriforceFork · Hyrule Field**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds
- **scored-before-bloom-02 · TriforceFork · Kokiri Forest**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds
- **scored-before-bloom-02 · 2NX2Navi · Hyrule Field**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds
- **scored-before-bloom-02 · 2NX2Navi · Kokiri Forest**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds
- **scored-before-bloom-03 · TriforceFork · Hyrule Field**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds
- **scored-before-bloom-03 · TriforceFork · Kokiri Forest**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds
- **scored-before-bloom-03 · 2NX2Navi · Hyrule Field**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds
- **scored-before-bloom-03 · 2NX2Navi · Kokiri Forest**. qualified. effective frame-generation and driver settings · global startup pipeline residency unconfirmed · in-motion camera orientation not independently recorded on both builds

Average FPS is frame count divided by elapsed time. Median FPS, 5% low and 1% low use the reciprocals of linearly interpolated P50, P95 and P99 frame intervals. Group medians give each run equal weight. The CSV summary includes observed ranges.
