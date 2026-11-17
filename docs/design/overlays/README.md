# Approved overlay designs

These two mockups are the approved visual references for the F1 **Screen** tab and the **Full** performance overlay. The values illustrate a configuration and a performance sample. The version text illustrates its placement.

## F1 Screen tab

![Approved Screen tab with all 18 controls visible and Upscaler mode focused](f1-screen.png)

Keep the existing F1 window size. At 1080 lines the design uses a 1400 × 820 window. The tabs stay across the top and all 18 Screen controls fit on one page. Use the space previously occupied by descriptions for a second settings column. Place General above HDR on the left and Image quality above Frame generation on the right.

- **General** contains Fullscreen, VSync, Graphics card, Performance overlay and Aspect ratio. Show both aspect choices together, with **Automatic** selected and **Force Original (16:9)** beside it.
- **Image quality** starts with Output resolution set to **Automatic (Native)**, followed by Upscaler **NVIDIA DLSS**, Upscaler mode **Quality**, Simple Anti Aliasing **None** and Anisotropic filtering **16x**. Texture detail and FSR sharpness complete the group. The mockup shows Simple Anti Aliasing and FSR sharpness disabled with DLSS selected.
- **HDR** retains its brightness controls in place when HDR output is off. **Frame generation** keeps the method and multiplier together. Continue, Restart and Quit game stay along the bottom.
- Use walnut surfaces, parchment text and antique-gold headings. A pale blue outline spans the focused row so the label and value read together. The image shows focus on Upscaler mode. Disabled controls use muted text and a lock in place of the selection arrow.

## Full performance overlay

![Approved compact Full performance overlay with frame rates, frame-time trace, hardware, diagnostics and picture settings](full-performance.png)

Anchor the panel at the upper right. Its reference size at 1080 lines is 352 × 412. At 2560 × 1440 it occupies **469 × 549 pixels**, inset 16 pixels from the top and right. The PNG is a 2× detail view for inspecting typography.

1. Lead with rendered FPS, display FPS, 1% low and 0.1% low. Place the 120-frame timing trace directly below, with average and maximum frame times on one line.
2. Group GPU and VRAM together, then CPU and RAM. Keep the compact device names, utilization, temperatures, GPU power, memory totals and game shares.
3. Keep GPU prep, GPU busy, pipeline wait, shader wait and texture uploads visible in **Per-frame diagnostics**.
4. Keep **Picture** in the panel. Combine matching window and game-image dimensions on one line. Retain upscaling, frame generation, aspect, frame limit, anti-aliasing, VSync and HDR. Put the build and game versions in the footer for screenshots.

This panel is read-only. Carry over the walnut background, brass edge and parchment values. Gold identifies rendered FPS and the section headings. Pale blue picks out the frame-time trace.
