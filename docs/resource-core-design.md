# Resource-core checkpoint

The desktop shortcut is pinned to **43768105**. Both full foreground movement routes passed. Application 1% lows were 7.65 FPS in Kokiri and 7.79 FPS in Field. The worst one-second Field window improved from 1.23 to 5.10 FPS. The target is 60 FPS on both routes. See the [benchmark and source receipts](../build/resource-core-hybrid-player-partial-prefix/ACCEPTANCE.md). The [base source handoff](../resource-path-source/README.md) is pinned to **f570764f**.

Named texture tables accounted for 55% of Kokiri movement wall time, including 40% spent planning. The checked segment hint cut backing-map validation from 11.08% to 0.10% of replay-thread samples. With profiling off, the full route averaged 308 ms/frame on ba4fed1a, 266 ms on 8afd53c0 and 271 ms on f570764f.

Program 4070 declares a four-byte mesh write at offset 32 in its 6,208-byte descriptor. The analysis also supports shaders with provable addresses from immutable driver uniforms. A suspended texture-table lookup can retain its original view across slot reuse.

## Active ownership

- Ordinary sampled textures, named and unnamed descriptor sets, writable images, upload and readback buffers, indirect arguments, replay parts and the selected presentation source retain their concrete owners through issue and retirement. Kokiri issued and read the original Vk83 storage volumes. Field retained both original images in two read-only D32 overlap witnesses.
- Shared capacity admission governs released textures and reclaimable compute pipelines, graphics pipelines and stage libraries. A leased descriptor set stays immutable until its recording users release it. Vulkan probe **3c63d0d1** changed one unnamed cell between two dispatches in one recording part and verified 64 RGBA outputs, including 32 unchanged-cell controls.

## Conservative paths

Opaque D32 transfers and storage outputs retain the exact physical image. The observed whole D32 reads followed a new clear of the larger image. Unknown shader effects, including unresolved indirect mesh writes, keep the shared conservative exclusion. Unsupported historical cuts retain the compatibility rules for original selection. See [adapter contracts](resource-core-hooks.md).
