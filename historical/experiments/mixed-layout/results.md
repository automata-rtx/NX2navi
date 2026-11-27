# WIP33 compiled mixed layout

The same WIP33 executable ran with the new path disabled and enabled. Each save completed both diagnostic arms with visible movement and no observed compile-linked hitch. A CPU differential checked descriptor values, write shapes and ordered resource choices with the two production walkers. The saved default remains WIP27.

| Save and setting | Average FPS | Median FPS | 5% low | 1% low | Draw preparation outside named bindings per delivery | Sampled mixed preparation per eligible draw |
|---|---:|---:|---:|---:|---:|---:|
| Field off | 18.69 | 19.80 | 14.17 | 12.21 | 17.59 ms | 8.05 µs |
| Field on | 17.94 | 18.89 | 13.66 | 10.03 | 17.99 ms | 8.12 µs |
| Kokiri off | 12.68 | 12.61 | 10.53 | 9.97 | 26.89 ms | 8.60 µs |
| Kokiri on | 13.34 | 13.11 | 10.70 | 10.00 | 25.71 ms | 8.01 µs |

The enabled path finished 794,906 Field and 163,664 Kokiri draws in complete interior reporting windows. No custom descriptor-write templates were built for these draws. Kokiri's disabled arm repaired part of the startup cache. Both Field arms and Kokiri's enabled arm reported partial residency. Each value is from one diagnostic arm. The candidate did not demonstrate a repeatable improvement across the two routes, and the formal reference numbers still come from WIP27.

[Enabled captures](../runs/diagnostic-replay-prebuild-mixed-layout-8157c8d82c-on-01/) · [Disabled captures](../runs/diagnostic-replay-prebuild-mixed-layout-8157c8d82c-off-01/) · [Build identity](build.json)
