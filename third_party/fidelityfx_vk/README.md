# AMD FidelityFX SDK 1.1.4 (FSR 3.1 upscaling and frame generation), for the Vulkan engine

From <https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v1.1.4> (commit
`c6efa6bf7f2027b3ec94f28578bb5965eabb9e55`), MIT (`LICENSE.txt`, Copyright (C) 2024 Advanced Micro Devices, Inc.),
as TotK Recomp vendors it (<https://github.com/valentderah/totk-pc-recomp> @ `a08476d1d70f9b88148bf60b630d14201d849fcb`,
`runtime/third_party/FidelityFX`, MIT, Copyright (c) 2026 Valiantsin Dzerakh), which has it from Savage Wind
(<https://github.com/Revivedx/SavageWindRecomp> @ `bf6146c14c37fee8781a601e5a544b93dff6d75e`, `third_party/FidelityFX`,
MIT, Copyright (c) 2026 Revivedx and the Savage Wind Recomp contributors, Copyright (c) 2026 Peiikai).
`libs/video/rsx_vulkan_fsr3.cpp` drives the FSR 3.1 upscaler on the SDK's own Vulkan backend directly, without the
ffx-api DLL layer, for the Vulkan engine's `RSX_UPSCALE=fsr3` (`libs/video/rsx_vulkan_upscale.inc`).

What is here (`source.json` lists every file with its hash):

- `sdk/include/FidelityFX/host`: the SDK's public headers, all of them, unchanged but one (below), because they include
  each other; `gpu`: the shader headers of the FSR 3 upscaler, SPD (which the upscaler's pyramids include), FSR 1
  (whose RCAS the upscaler uses) and the common ones. Windows also builds the SDK's optical flow and frame interpolation
  components. Their GLSL sources and compiled SPIR-V table in `spirv/ffx_shaders_vk.h` come from the same
  TotK Recomp revision. Its `tools/ffx_shaders.py` regenerates the table.
- `sdk/src/components/fsr3upscaler`: the upscaler.
- `sdk/src/backends/vk/ffx_vk.cpp` and its `shaders/fsr3upscaler` (GLSL).
- `sdk/src/shared`: the SDK's assert, message, object-management and breadcrumb helpers.
- `sdk/src/backends/shared/ffx_shader_blobs.h`: the declaration of the blob lookup, which
  `libs/video/rsx_vulkan_fsr3.cpp` implements.
- `spirv/ffx_fsr3upscaler_vk.h`: the shaders compiled to SPIR-V with their bindings, by `gen_ffx_shaders.py`
  (glslangValidator of the Vulkan SDK or on PATH) in place of the SDK's Windows-only FidelityFX_SC.exe; the one
  permutation the engine asks for, in 32-bit and 16-bit floats, every pass without wave operations and the two pyramid
  passes also with them (see the script). Generated, not vendored: AMD's shaders, no game data; regenerate after
  changing the GLSL or the script (`python gen_ffx_shaders.py`). Made with glslang 16.2.0 (Vulkan SDK 1.4.341.1).
- `ffx_compat.h`: force-included into the SDK's sources (the root `CMakeLists.txt`, `ps3recomp_vk_fsr3`) so they build
  with clang and gcc as well as MSVC, and without a Vulkan loader.

Changes to the SDK's files, all of them TotK Recomp's copy as it is (line endings LF), each marked in the file:

- Savage Wind: `sdk/src/backends/vk/ffx_vk.cpp`: the arrays the backend lays out in its scratch memory are aligned to
  64 bytes instead of 4, and start 64-byte aligned after its context (clang's aligned SSE stores into them faulted;
  MSVC emits unaligned ones); the global descriptor pool is created with all six of the sizes it lists (it passed
  five, leaving out the storage buffers FSR 3's passes use).
- Savage Wind: `sdk/include/FidelityFX/host/ffx_types.h`: the contexts' default size is doubled outside Windows, where
  `wchar_t` (their resources' debug names) is 4 bytes instead of 2.
- Savage Wind: `sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_reproject.h`: the history reprojected with a
  Catmull-Rom filter from 5 bilinear samples (`FFX_FSR3UPSCALER_OPTION_REPROJECT_CATMULL_ROM_5`), which
  `gen_ffx_shaders.py` turns on.
- TotK Recomp: `sdk/include/FidelityFX/gpu/fsr3upscaler/ffx_fsr3upscaler_callbacks_glsl.h`: the luma history's storage
  image is declared `rgba16f`, the format of its images (it was `rgba8`, a format mismatch with undefined loads and
  stores).
- TotK Recomp: `sdk/src/backends/vk/ffx_vk.cpp` `findMemoryTypeIndex`: memory types with `PROTECTED`,
  `DEVICE_COHERENT_AMD` or `DEVICE_UNCACHED_AMD` are skipped (RADV lists them after the plain device-local ones, and the
  function keeps the last match: FSR 3.1's images were allocated in them and its whole output was noise); a
  host-visible device-local type is taken where no other device-local one exists.

Licences: `LICENSE.txt` is AMD's, for the SDK; `LICENSE-TotK-Recomp.txt` and `LICENSE-SavageWindRecomp.txt` are those
of the two projects the code ported from them comes under (`ffx_compat.h`, `gen_ffx_shaders.py`,
`libs/video/rsx_vulkan_fsr3.cpp`). All three are MIT.

This repository's own changes are outside the SDK's files: `ffx_compat.h` (marked "ps3recomp": the Vulkan prototype
renames and their forwarders' declarations, `<bit>`, `wcstombs_s`) and `gen_ffx_shaders.py` (the permutation and the
wave operations).
