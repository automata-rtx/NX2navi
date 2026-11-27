# Six sampled movement frames per save

Both routes passed the protected movement and compile-stutter checks. Entry and movement images were reviewed against their capture hashes.

| Measured elapsed time | Hyrule Field | Kokiri Forest |
|---|---:|---:|
| All 36 issued submissions | 381.99 ms | 449.80 ms |
| Preparing named bindings | 67.19 ms | 77.31 ms |
| Preparing other bindings | 99.40 ms | 111.86 ms |
| Outside measured binding | 215.40 ms | 260.63 ms |
| Other binding on draws with both acquired CPU texture and snapshot uniform, included above | 89.44 ms | 102.64 ms |

Six original graphics submissions per save carry all sampled draws. Their command scans and declared uniform data hashes are complete. Thirty auxiliary submissions per save have partial uniform evidence. Input observation is included in elapsed time. These windows describe selected work and do not measure route FPS or the savings from a replacement.

GPU access marks identified one contributing draw in 30 Field and 26 Kokiri generations. All 336 logged retained image identities were CPU-visible. The GPU-only diagnostic tried to project GPU addresses through the CPU address map, so its negative results cannot establish whether an earlier GPU write was usable. WIP27 already checks the ordered native image version and retains the view on eligible direct reads.

The live mixed binding path already has a compiled pipeline layout but falls back to interpreting its fixed descriptor shape whenever one input requires exact resolution. Testing the compiled shape on this real path can preserve the original per-draw resource checks. [Captures and reviews](../runs/diagnostic-replay-prebuild-submission-next-31388e85ea-probe-01/)
