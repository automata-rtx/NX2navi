# Matched settings for 2NX2Navi and Triforce

These are proposed launch settings. Runtime observations belong in the corresponding run record.

| Axis | 2NX2Navi | Triforce |
|---|---|---|
| Monitor and adapter | Primary, RTX 5090 by name | Screen 1, device 1 and exact RTX 5090 name |
| Resolution | Borderless fullscreen, game_aspect=window, game_res=1440 | Fullscreen, output_res=9 (custom), 3440×1440. The custom size controls the aspect. |
| Upscaling | dlaa=1, taa=dlss, dlss=quality, dlss_preset=k | dlss=1, resolution=3 (8/12 per axis), dlss_model=0 (K) |
| Presentation | vk_present=immediate, fps_limit=unlimited, rtss=0, realtime=1 | vsync=0, frame_rate_cap=7, game_speed=1, frame_pacing=0 and steady_frame_rate=0 |
| Generation/latency | framegen=off, fsr4_fg=0, reflex=0, replay_async=0, replay_pipe=0 | frame_generation=0 and dlss_frame_generation=0, nvidia_reflex=0 and threaded_rendering=0 |
| Sampling | aniso=16, texture_detail=full, sharpness=0, jitter mip bias = log2(render/output) - 1 | texture_filtering=4, texture_detail=1, sharpness=0, nvidia_mip_bias=1 |
| Image | dlss_before_bloom=1, hdr=0, fov=100, game sun shadows, contact shadows and PCSS off | upscale_before_bloom=1, hdr=0, renodx_hdr=0, field_of_view=100, stock shadows/grass, ReShade/auto_pc/evil_hd off |
| HUD | Centered HUD and full-width captured backgrounds, perf_overlay=off | ultrawide_hud=0, ultrawide_menus=0, fps_counter=0 |

2NX2Navi uses a 240 FPS safety ceiling. Triforce represents Uncapped internally as 1,000 FPS. Treat samples at either ceiling as limited. Each renderer keeps its native anti-aliasing integration, motion vectors, shadow and texture handling and replay scheduling. 2NX2Navi uses three replay workers. Triforce's replay_helper_threads=8 means automatic. Allow independent warm-up in private caches.

Both staged DLSS files have SHA256 d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e and version 310.9.16.0. Check the actual model loaded and any driver/profile override. The published 2NX2Navi executable has SHA256 43768105e587c3eaab57a121fe4bc30ed71d1e97b6a5b184d839f0e37b4abc31.

For Triforce, set HOS_MODS to the private 2nx2navi/mods directory. This supplies the same three replacement textures and excludes both installed gameplay mods. 2NX2Navi's exefs, base romfs and controller asset directories reference installed data. Shader caches, pipeline caches and mods are real private copies. Supply disposable personal profiles on both sides.

For each scored launch, check the selected device, final fullscreen 3440×1440 immediate swapchain, 67% fixed render scale and gameplay DLSS feature dimensions with preset K. Record both engines' actual pixel rounding. Check 2NX2Navi's anisotropic filtering message and Triforce's sampled 16x line, uncapped pacing message and successful application presents. Check frame-generation settings plus actual generated-frame/Streamline status. Review NX2NAVI_* and HOS_*/RX_VK_* launch overrides, DLSS and RTSS/driver profiles. The existing 2NX2Navi suite supplies DLSS Performance from the environment. A successful initialization or a config hash alone does not prove the graphics mode. In an older Triforce launch the game logged 3440×1440 output while the only host swapchain before exit was 1720×720.
