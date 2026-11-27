# Named address mapping cache

The WIP29 captures used the same shadow controls on both saves. The table covers complete 60-frame windows inside movement. Per-delivery estimates scale sampled visits to all visits in each window, subtract measured probe work, and average by successful deliveries.

| WIP29 movement | Kokiri | Field |
|---|---:|---:|
| Successful deliveries in scope | 180 | 1,136 |
| Older native proof candidates / lookups | 16,761 / 88,479 | 203,580 / 652,192 |
| Older proof agrees / disagrees / lost stability | 16,761 / 0 / 0 | 203,572 / 0 / 8 |
| Older proof estimated net per delivery | 0.112 ms | 0.322 ms |
| Repeated exact mapping queries / total queries | 182,726 / 195,352 | 1,351,014 / 1,396,092 |
| Mapping result changed / unstable | 0 / 0 | 0 / 4,920 |
| Time in repeated mapping queries before probe costs | 1.05 ms | 1.15 ms |
| Mapping estimated net per delivery | 0.358 ms | 0.378 ms |

The mapping estimate was positive in all 22 windows. The older native proof estimate was negative in one Kokiri window. The two opportunities overlap. Mapping capture clocks include the pool shared lock and timer costs. The candidate still takes that lock, so the gross mapping time cannot be treated as a recoverable saving. The shadow estimate funds an actual paired measurement.

## Runtime

`NX2NAVI_TEXTURE_TABLE_MAPPING_CACHE=1` enables up to four successful mapping receipts per exact-address journal visit in the ordinary named visitor. A hit matches the actual authored address, virtual pool identity and flags, offset, byte extent and original serial cutoff. It confirms the original topology publication under the same pool shared lock as the ordinary mapping query. The atomic epoch alone cannot exclude an exclusive pool writer which is partway through a remap. The first mismatched topology disables reuse for the rest of that visit. Failed, unmapped, resized, different-pool and pre-cutoff queries fall through to the original query. Each receipt expires at the end of the address visit.

The cache supplies only the mapping result. The current resident selection, installed wrapper and held image, range, serial and writer permission checks, and all original dirty bits still run. Ordinary runs keep the cache off. Persistent groups and native history controls should also stay off when comparing this treatment. Use the same binary with the cache flag `0` and `1`, and compare `resource-core address mapping cache` counts with the complete address visitor and named preparation clocks over the same world window.

`tests/check_cache.py` syntax-checks the effective WIP29 runtime and compares production cache logic against the ordinary query. Cases include differently authored descriptors, different pool/offset/extent, the mapping serial cutoff and an exclusive remap published while a cached read is waiting. It checks that genuine hits bypass translation, still take the shared-lock check and expire at the end of a visit.
