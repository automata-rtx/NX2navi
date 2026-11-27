# Finite material handles in Hyrule Field

The installed shader cache contains 117 exact-hash fragment modules with texture or sampler pool accesses that also appear in the in-world graphics binding capture. The extractor recovers a finite expression for every pool access in 83 of them. Their handle words come from a reflected storage buffer. The evaluated storage addresses depend on material values read from fixed offset constant-buffer words.

| In-world graphics stage classification | Shader cache keys | Direct sampled descriptor observations | Static pool access sites |
|---|---:|---:|---:|
| Finite expressions for every use | 83 | 2,235,534 | 1,078 |
| Unproved pool use | 34 | 101,990 | 1,904 |
| Joined shader has no pool use | 281 | 2,279,318 | 0 |
| Cache join unavailable | 2 | 3,836 | Unknown |

The finite group represents 95.6% of the 2,337,524 direct sampled descriptor observations associated with joined pool-using stages. The capture emitted 4,620,678 of 4,625,674 direct sampled descriptor observations. Its separate issued-command counters show 184,475 indexed-pool graphics commands out of 853,087. The capture groups descriptors by shader and binding and has no per-draw key for all stages, so it cannot assign the 95.6% to indexed commands, named plan calls, or replay time. The binding-cost capture uses process-local program serials and lacks the same-run serial-to-shader join.

All 117 joined pool shader records have a structurally valid stored shader input and an exact 32-byte match in the installed pipeline key file's fragment field. The extractor checks the recorded SHA-256 of each translated SPIR-V module against the installed packed bytes. Each record includes the runtime input ID, cache key, and translated SPIR-V and reflection digests. Match the translation as well as the input ID before interpreting a recipe.

The highest-weight shader input ID begins with `694759de01d11940` and matches 11 installed graphics pipeline key records. It has seven texture and seven sampler pool access chains. The translator numbers its material storage resource 0. The base pointer at constant buffer 0, word 336, selects guest fragment storage slot 3 through `vk_exec_draw.c ssbo_slot`. Its address expressions also use constant buffer 4 at bytes `0x84` and `0x88` and constant buffer 5 at byte `0x2ec`. The controlled-snapshot test exercises the actual extracted recipe with different handles for two material members, including a texture index that clamps to 32767.

## Recipe and runtime dependency

`field-census.json` records each access chain's original pool binding and the index expression root. Texture accesses also include the original image type. The node list is topologically ordered. The evaluator follows SPIR-V 32-bit integer semantics and computes pointer byte offsets separately with overflow checks. It follows all reachable `OpPhi` inputs and all reaching assignments to a non-aliased local variable. Where several values can reach an instruction, it retains their union. Combining those alternatives can overestimate the textures a draw needs. This remains safe only while the shader continues selecting its original index. The evaluator refuses unavailable words, undefined shifts, or more than 64 possible results at any node.

The evaluator takes a callback `read_word(kind, original_binding, byte_offset)`. Each read is one little-endian 32-bit word at an offset into the original SPIR-V descriptor. All accepted buffer descriptors are from original set 0. The runtime's pipeline can remap the stage into a different set. The callback must use the actual bound source selected for the same ordered draw, including mirrored or inline bytes, storage alignment, bound range, and reflection's logical constant buffer or storage-buffer address. It must certify the source's lifetime, contents, visibility, and absence of overlapping writes for the draw. Reflection alone establishes none of those facts.

The first runtime observation should evaluate and count the recipes alongside the existing path. Join each draw's complete stage input IDs to its same-run named plan sample and record its source result. Useful refusal counts include unavailable byte range, newer or GPU-owned writer, unsupported binding, and stale identity. Only a successful result for every pool use across the selected stages could enable a compact descriptor path. That path would resolve typed texture and sampler entries from the same pool cut, preserve original index selection through an index remap, and keep the current path for any unresolved or unproved case. The offline report enables no runtime change.

## Reproduce

Run from the repository root with Python 3.12 or newer.

```powershell
$lane = 'build/triforce-match/finite-handles'
$install = 'build/triforce-match/2nx2navi'
$corpus = "$env:LOCALAPPDATA/Temp/nx2-gameplay-audit/sampled-corpus/diagnostic-runs/field-sync-stock-visuals-archive-sdk/sampled-corpus.bin"
python -B "$lane/extract.py" $corpus "$install/shader-cache/shader-cache.pack" --pipeline-keys "$install/pipeline-cache/pipeline-keys.bin" --output "$lane/field-census.json"
python -B "$lane/test_extract.py"
```

The input files and generated census are local build artifacts. The extractor uses Python's standard library and reads the capture and caches directly.

## Runtime shadow capture

Set `NX2NAVI_FINITE_HANDLES_SHADOW` to a writable CSV file path in the diagnostic build. The recorder samples approximately one in 128 in-world pool-binding attempts across replay threads before testing the shader, layout, or source. A row retains the separate timing and call counts for the named planning function, including a retry, along with the planning-cut count and shadow work time. The summary includes the refusal rows in the same denominator as the resolved rows. A failed or replayed draw can still have incurred planning work. Use its recorded scene and ordinal to identify repeated attempts at the same command.

The draw hook uses the selected graphics pipeline's shader objects and the buffers already packed for that binding attempt. It observes after the planning and pool locks have been released and checks that the command buffer, program, ordered position, and pipeline remain current. The stage field records the stage number, whether it reflects pool accesses, and its input ID, cache key, and SPIR-V SHA-256. The hook examines every reflected pool-using stage for a successful outcome. A changed pipeline, unresolved expression, missing recipe, or unavailable source leaves the draw on its existing route.

The recorder holds at most 8,192 rows and writes at the existing performance flush. The exit log reports whether the file and sample window are complete. The diagnostic does not bind any descriptors, change a draw, or affect renderer control flow. Its timing columns account separately for the observer's own work.
