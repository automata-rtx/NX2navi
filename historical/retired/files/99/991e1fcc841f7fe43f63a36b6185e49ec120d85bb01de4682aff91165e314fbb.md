# Resource path source

This handoff pins the application source for the verified resource-path checkpoint. The manifest records the build fingerprint, Git base and application file hashes. The source package contains editable code, shader sources, build scripts and application assets.

## Reconstruct the source

Run this from the worktree root with Git on `PATH` and `$python` set to your Python 3.14 executable. Git must have the base object named in `source-kit.json`. Use a fresh directory under the worktree's ignored `build` folder.

```powershell
& $python -B resource-path-source/materialize.py hydrate build/resource-path-source-editable
```

Edit the hydrated sources directly. `verification.json` records the source content checks and the independent hydration of this checkpoint.

## Build from the hydrated sources on Windows

- Use a Python 3.14 environment with `numpy`, `lz4`, `zstandard` and `zbic`. The pinned versions used by the launcher are `numpy==2.5.4`, `lz4==4.4.5`, `zstandard==0.25.0` and `zbic==1.0.1.post1`.
- Use MSYS2 UCRT64 with Clang, LLD, GCC runtime libraries, SDL3, Opus, libvpx, dav1d, zstd, Vulkan headers and loader, and Vulkan Memory Allocator. For runtime shader generation, use `glslc` from `mingw-w64-ucrt-x86_64-shaderc` and `spirv-as` and `spirv-val` from `mingw-w64-ucrt-x86_64-spirv-tools`. Put the shader tools on `PATH` if they are outside `C:\msys64\ucrt64\bin`.
- Build the shader translator with the .NET 10 SDK, Visual Studio C++ Build Tools, the Windows SDK and `vswhere.exe`. `tools/build_xlate.py` uses the vendored source and patches in the hydrated tree and writes `build/xlate/nx2navi_xlate.exe` and `build/xlate/nx2navi_xlate.id`. A privately retained translator binary may be reused with its matching ID if it was built from the same translator sources and patches.

From the worktree root, set `$ucrt64` and `$dump` to the paths for your UCRT64 toolchain and private 1.1.1 input. The example uses a `.nup` file. To use private extracted directories, pass `--exefs` and `--romfs` in place of `--nup`.

```powershell
$output = Join-Path (Get-Location) 'build/resource-path-source-play'
Set-Location build/resource-path-source-editable
& $python -B -I tools/build_shaders.py
& $python -B -I tools/build_xlate.py
& $python -B -I tools/make_game.py --nup $dump --msys $ucrt64 --out $output
```

Use a fresh output directory for an initial build. It receives the generated guest code, game files, shader caches and `ocarina.exe`. Subsequent local builds can use `--rebuild --msys $ucrt64 --out $output` against that same private output. The full build prepares shaders with the local Vulkan driver. `--until compile` stops after linking for a compile-only check.

## Runtime shader verification

`tools/build_shaders.py` compiles GLSL, assembles SPIR-V and validates both. It also generates the Python-assembled shaders and embedded asset headers. `tools/make_game.py` runs shader generation for missing or stale runtime headers before compilation. The earlier compile audit reused verified private headers. Independent clean generation rebuilt all 28 headers from source and matched every recorded header hash.

Clean generation used the UCRT64 packages Shaderc `2026.4-1`, glslang `16.6.0-1` and SPIRV-Tools `3~1.4.363.0-1`. These can be used from a private directory with the UCRT64 runtime DLLs on `PATH`. [MSYS2 Shaderc](https://packages.msys2.org/packages/mingw-w64-ucrt-x86_64-shaderc) · [MSYS2 glslang](https://packages.msys2.org/packages/mingw-w64-ucrt-x86_64-glslang) · [MSYS2 SPIRV-Tools](https://packages.msys2.org/packages/mingw-w64-ucrt-x86_64-spirv-tools)

Keep private inputs and build results in ignored storage.
