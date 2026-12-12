# RSX Graphics Translation

How ps3recomp translates PS3 RSX GPU commands to host graphics APIs.

---

## Architecture Overview

The RSX graphics pipeline has three layers, each in its own source file:

```
Game code (recompiled C)
    │
    ▼
cellGcmSys HLE                    ← libs/video/cellGcmSys.c (33+ functions)
  │ State management: display buffers, IO mapping, flip/VBlank,
  │ tile/zcull config, command buffer control (put/get/ref),
  │ local memory allocator, offset tables, timestamps
  │
  ▼
RSX Command Processor             ← libs/video/rsx_commands.c
  │ Parses NV47xx FIFO command buffer
  │ Tracks all GPU state with dirty flags
  │ Dispatches to registered backend via callbacks
  │
  ├──▶ Null Backend               ← libs/video/rsx_null_backend.c
  │    Win32 window + GDI clear color (debugging)
  │
  ├──▶ D3D12 Backend              ← libs/video/rsx_d3d12_backend.c
  │    Real GPU rendering (Windows) with compiled shaders
  │
  └──▶ Vulkan Backend             ← opt-in (Linux; PS3RECOMP_RSX_VULKAN)
       Guest shaders on the shared draw engine

Supporting files:
  libs/video/rsx_primitives.h      ← RSX → D3D12 topology mapping + index conversion
  libs/video/rsx_vertex_formats.h  ← RSX → DXGI format mapping
  libs/video/rsx_d3d12_shaders.h   ← Built-in HLSL shaders
  libs/video/cellResc.c            ← Resolution scaling (16 functions)
  libs/video/cellVideoOut.c        ← Video output configuration
```

---

## Layer 1: cellGcmSys (HLE Module)

**File:** `libs/video/cellGcmSys.c` (~800 lines, 33+ functions)

The game interacts with the GPU through `cellGcmSys` — the PS3 SDK's RSX interface. Our HLE implementation provides:

### Initialization
- `cellGcmInit(cmdSize, ioSize, ioAddress)` — Sets up the RSX configuration struct (local memory address/size, IO region, clock frequencies), initializes the offset translation tables, and creates the command buffer control registers.
- `cellGcmGetConfiguration(config)` — Returns the `CellGcmConfig` struct with local/IO memory addresses and sizes. Games read this to know where GPU memory starts.
- `cellGcmGetControlRegister()` — Returns a pointer to the `CellGcmControl` struct (`put`, `get`, `ref` registers). The game writes the `put` pointer to advance the command buffer. **Important:** This must return a guest-accessible address (allocated in guest VM), not a host pointer.

### Display Buffers
- `cellGcmSetDisplayBuffer(id, offset, pitch, width, height)` — Registers a framebuffer region. Games typically register 2 buffers for double-buffering.
- `cellGcmSetFlipMode(mode)` — VSYNC or HSYNC.
- `cellGcmSetFlipHandler(handler)` / `cellGcmSetVBlankHandler(handler)` — Callback registration. In recomp, these store guest function pointers but don't fire automatically (no real VBlank interrupt).
- `cellGcmResetFlipStatus()` / `cellGcmGetFlipStatus()` — Flip state tracking.
- `cellGcmGetLastFlipTime()` — Returns host timestamp via `QueryPerformanceCounter` (Windows) or `clock_gettime` (POSIX).

### Memory Management
- `cellGcmMapMainMemory(ea, size, offset)` — Maps main memory for GPU access. Uses a bump allocator with 1MB alignment and tracks mappings in an offset table.
- `cellGcmMapEaIoAddress(ea, io, size)` — Explicit EA→IO mapping with overlap detection.
- `cellGcmAddressToOffset(address, offset)` — Translates effective address to RSX-relative offset using the populated offset tables.
- `cellGcmGetOffsetTable(table)` — Returns pointers to the ioAddress/eaAddress translation arrays.

### Tile and Zcull
- `cellGcmSetTile(index, ...)` — Configures one of 15 tile regions with compression parameters.
- `cellGcmSetZcull(index, ...)` — Configures one of 8 zcull (hierarchical depth) regions.
- `cellGcmBindTile(index)` / `cellGcmUnbindTile(index)` — Activate/deactivate tile regions.
- `cellGcmSetTileInfo(...)` — Alternative tile configuration (same as SetTile, needed by Tokyo Jungle).

### Labels and Reports
- `cellGcmGetLabelAddress(index)` — Returns a guest pointer to one of 256 label slots (4 bytes each). **Must be in guest VM memory** for the game to read/write via vm_read/vm_write.
- `cellGcmGetReportDataAddress(index)` — Returns pointer to report data (16 bytes: timestamp + value).
- `cellGcmGetNotifyDataAddress(index)` — Notify data area (256 slots, used by Tokyo Jungle).

### Reference
- Based on RPCS3's `rpcs3/Emu/RSX/rsx_methods.cpp` and `cellGcmSys.cpp`
- PS3 SDK documentation: `cell/target/ppu/include/cell/gcm/` headers

---

## Layer 2: RSX Command Processor

**File:** `libs/video/rsx_commands.c` (~400 lines) + `rsx_commands.h` (~300 lines)

### How It Works

On the real PS3, the game writes NV47xx GPU method commands to a FIFO ring buffer. The RSX hardware reads these commands and executes them. In ps3recomp, we intercept the command buffer after the game writes to it and process the methods ourselves.

### Command Buffer Format (NV47xx FIFO)

Each command is a 32-bit header followed by N data words:

```
Header: [31:29] type | [28:18] count | [17:13] subchannel | [12:2] method | [1:0] flags
```

| Type | Name | Behavior |
|------|------|----------|
| 0 | Increasing | Writes data to method, method+4, method+8... |
| 2 | Non-increasing | Writes all data to the same method address |
| 1 | Jump | Changes command buffer read position |
| 3 | Call/Return | Subroutine call/return |

### State Tracking

The `rsx_state` struct tracks ALL GPU state that methods modify:

| Category | Fields | Method Range |
|----------|--------|--------------|
| **Surfaces** | color/depth offsets, pitches, format, clip rect, color target | 0x200-0x23C |
| **Viewport** | x, y, width, height, depth range (clip_min/max) | 0x300-0x398 |
| **Scissor** | x, y, width, height | 0x8C0-0x8C4 |
| **Clear** | color value (ARGB), zstencil value | 0x1D0, 0x1D8, 0x1D94 |
| **Blend** | enable, src/dst factors, equation, color | 0x310-0x350 |
| **Depth** | test enable, function, write mask | 0x304-0x30C |
| **Stencil** | enable, func, ref, mask, fail/zfail/zpass ops | 0x360-0x378 |
| **Cull** | enable, face (front/back), winding (CW/CCW) | 0x2BC-0x2C4 |
| **Color mask** | ARGB channel write enables | 0x028 |
| **Alpha test** | enable, function, reference value | 0x104-0x10C |
| **Textures** | 16 units × 8 registers (offset, format, address, control, filter, rect, border) | 0x1A00-0x1BFF |
| **Vertices** | 16 attribs × format + offset (type, size, stride, enabled) | 0x1680-0x177F |
| **Shaders** | fragment program addr, vertex load slot, constants, output mask | 0x8E4, 0x1E9C, 0x1EFC |
| **Draw** | primitive type, draw_arrays (first+count), draw_indexed | 0x1808, 0x1814, 0x1820 |

Each category has a **dirty flag**. When a method modifies state, the dirty flag is set. Before a draw call (`SET_BEGIN_END`), all dirty state is flushed to the backend via callbacks. This ensures the backend only processes actual changes, not redundant updates.

### Processing Flow

```c
// Game writes methods to command buffer via put pointer
// We process them when the game calls flip or when we detect put > get

int rsx_process_command_buffer(rsx_state* state, const u32* buf, u32 size);
// Parses headers, extracts method+data, calls rsx_process_method for each

int rsx_process_method(rsx_state* state, u32 method, u32 data);
// Updates rsx_state and sets dirty flags
// For draw commands, dispatches to backend
```

### Reference
- NV47xx method register documentation: [envytools rnndb](https://envytools.readthedocs.io/)
- RPCS3's method handling: `rpcs3/Emu/RSX/rsx_methods.cpp`

---

## Layer 3: Graphics Backends

### Backend Interface

**File:** `rsx_commands.h` (the `rsx_backend` struct)

Every backend implements these callbacks:

```c
typedef struct rsx_backend {
    void* userdata;              // backend-specific state pointer

    // Lifecycle
    int  (*init)(void*, u32 w, u32 h);
    void (*shutdown)(void*);
    void (*begin_frame)(void*);
    void (*end_frame)(void*);
    void (*present)(void*, u32 buffer_id);

    // State changes (called when dirty flags set, before draw)
    void (*set_render_target)(void*, const rsx_state*);
    void (*set_viewport)(void*, const rsx_state*);
    void (*set_blend)(void*, const rsx_state*);
    void (*set_depth_stencil)(void*, const rsx_state*);
    void (*set_color_mask)(void*, const rsx_state*);
    void (*set_alpha_test)(void*, const rsx_state*);
    void (*set_shader)(void*, const rsx_state*);
    void (*set_vertex_attribs)(void*, const rsx_state*);

    // Rendering
    void (*clear)(void*, u32 flags, u32 color, float depth, u8 stencil);
    void (*draw_arrays)(void*, u32 primitive, u32 first, u32 count);
    void (*draw_indexed)(void*, u32 primitive, u32 offset, u32 count);
    void (*bind_texture)(void*, u32 unit, const rsx_texture_state*);
} rsx_backend;
```

Register a backend with `rsx_set_backend(&my_backend)`. Only one backend can be active at a time.

### Null Backend

**File:** `libs/video/rsx_null_backend.c`

Debug backend that creates a Win32 window and displays the RSX clear color via GDI. Shows an FPS counter and debug overlay text. Use this to verify the command pipeline works before switching to D3D12.

```c
rsx_null_backend_init(1280, 720, "My Game");  // creates window
// ... game runs ...
rsx_null_backend_pump_messages();              // call each frame
```

### D3D12 Backend

**File:** `libs/video/rsx_d3d12_backend.c` (~990 lines)

Real GPU rendering via Direct3D 12. Current capabilities:

| Feature | Status | Details |
|---------|--------|---------|
| Device creation | **Done** | Feature level 11.0, any D3D12-capable GPU |
| Swap chain | **Done** | Double-buffered, flip-discard, VSync present |
| Clear | **Done** | Clears to RSX clear color (ARGB → float4 RGBA) |
| Root signature | **Done** | Input assembler enabled |
| Pipeline state | **Done** | Vertex-colored shader (position + color) compiled at init |
| Vertex buffer | **Done** | 4MB upload heap, persistently mapped, DrawInstanced |
| Vertex upload | **Done** | Reads position (float3) + color (ubyte4/float4) from guest memory with BE byte-swap |
| Shader compilation | **Done** | Runtime D3DCompile (vs_5_0 / ps_5_0) |
| Frame sync | **Done** | Fence-based, per-frame command allocators |
| Draw calls | **Done** | DrawInstanced with accumulated per-frame vertices |
| Vertex attribs | **Done** | Logs all enabled attribs (type, size, stride, offset) |
| Shader logging | **Done** | Logs fragment/vertex program addresses and output mask |
| Blend state | Logging | Logs blend enable/factors (PSO recreation needed) |
| Depth/stencil | Logging | Logs depth test/stencil state |
| Texture binding | Logging | Logs format, dimensions, guest address. Format decode ready. |
| Texture upload | Scaffold | 25 RSX→DXGI format mappings, upload process documented |
| RSX shaders | Not started | Need NV40 ISA → HLSL translation |
| Depth buffer | Not started | Need depth/stencil texture creation |

**How the D3D12 backend renders a frame:**

```
1. Reset command allocator + command list for current frame
2. Transition render target: PRESENT → RENDER_TARGET
3. Set render target, viewport, scissor
4. ClearRenderTargetView with RSX clear color
5. Bind root signature + PSO + vertex buffer + topology
6. DrawInstanced with accumulated vertex data
7. Transition render target: RENDER_TARGET → PRESENT
8. Present with VSync
9. Signal fence, advance to next frame
```

**Shaders** are compiled at init time from inline HLSL strings using `D3DCompile`. The basic vertex-colored shader is:

```hlsl
// Vertex shader
struct VSInput { float3 pos : POSITION; float4 col : COLOR; };
struct VSOutput { float4 pos : SV_POSITION; float4 col : COLOR; };
VSOutput main(VSInput i) { VSOutput o; o.pos = float4(i.pos, 1.0); o.col = i.col; return o; }

// Pixel shader
float4 main(PSInput i) : SV_TARGET { return i.col; }
```

Additional shader definitions in `rsx_d3d12_shaders.h`: solid color fill, textured quad.

---

## Host additions in the draw engine

Things a port can turn on that the console never had. All three backends
(D3D12, Vulkan, Metal) share them unless noted.

- **A title's own version of a fragment program** (`RSX_FP_OVERRIDE_DIR=<dir>`,
  `rsx_draw_engine.c` `eng_fp_override`): a program whose structure id
  (`fp-struct`, logged by `RSX_PIPE_LOG=1`) has a file `<dir>/<fp-struct>.hlsl`
  is built from that file instead of its translation. The file is written
  against the translation's bindings (its `PSInput`, `rsx_tex`/`rsx_samp`
  and `PSConstants`), so it is best made by editing a dump of the
  translation. `RSX_FP_OVERRIDE_DEFINES=NAME[,NAME]` prepends `#define NAME
  1`, for one file with several versions.
- **HDR output** (`RSX_HDR=1`; `RSX_HDR_WHITE=<nits>|windows`, `RSX_HDR_PEAK=<nits>`,
  `RSX_HDR_HUE=0..1`, `RSX_HDR_GAMMA=srgb`, `RSX_HDR_HIGHLIGHTS=0`, `RSX_HDR_DEBUG=1`): where
  the display has HDR on (`rsx_hdr_display.c` asks DXGI on Windows; Vulkan
  elsewhere decides from the surface's formats; Metal from the screen's EDR
  headroom), the swap chain is scRGB FP16 (Vulkan: HDR10 where scRGB is not
  offered; Metal: extended linear sRGB) and the present pass
  (`rsx_present_passes.h`, `kPresentHdrHLSL`) decodes the SDR frame (a 2.2
  power, or the sRGB curve) and scales it to the paper white (1.0 = 80 nits
  in scRGB; D3D12 and Vulkan: 203 nits unless set, `windows` for the
  system's SDR white level). The settings are read again on
  `g_rsx_display_reload`, and the display is polled as the title runs.
- **The HDR plane**: a fragment program whose text names `rsx_hdr_plane`
  (an override, above) may write a second output, `SV_TARGET1`. While HDR
  is on, a pass of such a pipeline into one target (no MSAA) gets a build
  with a host-only target there, the frame's size; the guest never sees it.
  On D3D12 and Vulkan (`rsx_draw_backend.hdr_plane_packed`) the engine puts
  `#define RSX_HDR_PLANE_PACKED 1` above the program's text and the plane is
  R32G32 uint: x the pixel's HDR colour as RGB9E5 (linear light, 1 at SDR
  white), y the 8-bit colour it wrote to the frame with bit 24 set. The HDR
  present shows the HDR colour where the frame still shows that colour
  (within 3/255 a channel; something drawn over it later, such as a HUD,
  does not), mixed with the frame pixel's own colour at the HDR luminance by
  `RSX_HDR_HUE` (0.5 unless set), pixel by pixel before any scaling, and
  rolls the brightest channel off on the PQ curve above a shoulder (a third
  of the peak, at least the paper white) toward the peak. Metal's plane is
  RGBA16F: rgb what went to the frame, a how many times brighter the pixel's
  HDR version is, and its present multiplies by it. Without HDR the second
  output is simply dropped.
- **Upscaling** (`RSX_UPSCALE=fsr|taa|fsr3|xess|dlss`, `RSX_UPSCALE_QUALITY`;
  D3D12, `rsx_d3d12_engine.c` "two sizes"): the scene is drawn smaller than
  the frame (`RSX_SCALE` stays the frame's size; the fraction is `native`,
  `quality` 1/1.5, `balanced` 1/1.7, `performance` 1/2, `ultra` 1/3, or a
  number from 0.25 to 1) and the upscaler makes the frame from the title's
  composite; what the title draws after it, its interface, is drawn at the
  frame's size. `fsr` is FSR 1.0 on one frame (`third_party/fsr1`). The
  others are temporal: the draws of the title's view get a sub-pixel offset
  that changes every frame, and the upscaler is given the scene's depth and
  each pixel's motion, which the engine makes from the depth and the view's
  matrices (`rsx_temporal_passes.h`) and, for a surface that moves, by
  running its vertex program on the last frame's constants too. For that the
  port says where the title's vertex programs keep the view-projection
  matrix (`rsx_view_constants_set`, or `RSX_VIEW_CONSTANTS`); without it the
  temporal upscalers are not used. `taa` is the engine's own accumulation;
  `fsr3`, `xess` and `dlss` are the vendors' libraries behind
  `rsx_upscalers.h`, loaded from beside the executable when they are there
  (DLSS only in a build configured with `PS3RECOMP_DLSS_SDK`,
  [BUILDING.md](BUILDING.md)). With an HDR back buffer they work on the HDR
  picture; FSR 1.0 is not used there.
  The Vulkan engine (`rsx_vulkan_upscale.inc`) does the same "two sizes",
  decided as the records are made so its encoder thread stays on: `taa` is
  the same accumulation (the same shaders through glslang), and `fsr3` is
  AMD's FSR 3.1 compiled in from the FidelityFX SDK 1.1.4
  (`rsx_vulkan_fsr3.cpp`, `third_party/fidelityfx_vk`, MIT; CMake option
  `PS3RECOMP_VK_FSR3`, on), with no DLL and its shaders made ahead of time;
  `xess` and `dlss` mean `fsr3` there and `fsr` means off. Not with HDR or
  MSAA. A surface's own motion is drawn there too (`RSX_OBJECT_MOTION`, on
  but on a games console; `RSX_OBJECT_MOTION_MAX` builds, 256, 64 on a
  console). FSR's two pyramid passes use subgroup quad operations only where
  compute has them and never on a console (`RSX_FSR3_WAVE=0|1`), and its
  16-bit shaders only where the device has 16-bit floats and ints.
- **Frame generation** (`RSX_FRAMEGEN=fsr`; D3D12): the window's swap chain
  is made by the FidelityFX library (`amd_fidelityfx_framegeneration_dx12.dll`
  beside the loader), which shows a frame of its own making between each two
  presented. It is given the frame's depth, motion and view before each
  present, so a temporal upscaler runs while it is on (FSR at the frame's
  own size when none is chosen). Not in exclusive full screen, nor headless.
- **ReShade** (`RSX_RESHADE=auto|1|0`; D3D12, `rsx_d3d12_engine.c`
  "ReShade"): auto, the default, is on when a loaded module exports
  `ReShadeRegisterAddon` (ReShade as `dxgi.dll` beside the executable). While
  on, a frame's work never reaches the queue while the present before it is
  still held by the pacing thread (ReShade works in Present); frame
  generation and the encoder thread are off; and the scene's depth (the
  target the title's view draws write, kept before the title clears it, as
  for the temporal upscalers) is drawn just before the present into a
  host-only `D32_FLOAT` target the size of the back buffer, placed where
  `rsx_present_layout` puts the picture and far in the bars, reversed (1
  near, 0 far: ReShade.fxh's default), by a strip of four vertices and two
  draws of instanced points that bring its vertex count above everything
  else the frame drew, so that ReShade's Generic Depth add-on, which takes
  the depth target with the most vertices among those near the back
  buffer's size and shape (by draw count for one drawn fewer than three
  times), picks it.
  `RSX_RESHADE_DEPTH_REVERSED=0` writes the title's direction instead,
  `RSX_RESHADE_DEPTH_WEIGHT=0` draws the strip once, `RSX_RESHADE_DUMP=<prefix>`
  writes the target and the back buffer once while `<prefix>.req` exists,
  and `RSX_PRESENT_ORDER_LOG=1` counts the submits that waited for a present
  (or, off, went to the queue before it). Needs `rsx_view_constants_set`,
  as the temporal upscalers do; off, nothing of it runs.
- **An encoder thread** (D3D12: on by default, `RSX_ENCODE_THREAD=0` turns it
  off, and not used while an upscaler, frame generation or ReShade is on; Vulkan: on by default
  except with MSAA or HDR, `RSX_VK_ENCODER=0` turns it off): the records the
  FIFO walker makes are
  turned into command lists and submitted on a thread of their own while
  the walker goes on. The records, their order and the picture are the same.
- **BC textures on a GPU without them** (Vulkan): a device without
  `textureCompressionBC` (Arm's Mali, most Android GPUs but Adreno) gets a
  BC1-3 texture as RGBA8, each upload decoded on the CPU
  (`rsx_bc_decode.h`, the Vulkan specification's decoding): four to eight
  times the memory for those textures, the same picture but for rounding.
  `RSX_VK_NO_BC=1` decodes on any GPU, to test it.
- **Depth targets a driver's hierarchical depth may keep** (Vulkan,
  `RSX_DEPTH_CLEAR_PASS`, on by default on the Switch, `1` elsewhere): the
  depth targets are made without `TRANSFER_DST` and cleared by passes of
  their own (a load that clears, or a clear inside the pass) instead of
  `vkCmdClearDepthStencilImage`; nothing is ever copied into one. NVK gives
  only such a depth image a ZCULL plane (`docs/SWITCH.md`). The picture is
  the same.
- **A host overlay** (`rsx_overlay_set(fn, user)`, `rsx_draw_engine.h`): the
  port's callback records into the frame's command list after the frame is
  in the window and before the present, with the window's target bound (a
  port's pop-ups or menu). D3D12 so far; with an HDR back buffer the
  callback draws into an RGBA8 target that `kOverlayHdrHLSL` lays over the
  frame at the paper white. `RSX_OVERLAY=0` leaves it out.
- **A warm-up's progress** (`rsx_warmup.h`): a backend that builds ahead at
  start-up registers how far it has got and a way to stop it, and a port
  reads them for a "preparing shaders" bar (`rsx_warmup_progress`,
  `rsx_warmup_skip`); with nothing registered there is no warm-up. The
  D3D12 engine's is its pipeline list (`pipelines.bin`, built on
  low-priority threads): the entries, those done and those given up,
  running until the last is done; a skip stops the builders where they
  are, and the rest are built when first drawn, as without a list. The
  builders also find the cache's programs, reading the files' headers
  among them, not on the thread that starts the engine: a first start's
  opens are slow (an antivirus reads each new file), and the shipped
  1,717 read one by one there had held the first frame back 6 to 8 s.

## Utility Headers

### Primitive Type Mapping (`rsx_primitives.h`)

Maps RSX primitive types to D3D12 topologies. D3D12 doesn't support triangle fans, quads, or line loops — these need index buffer conversion:

| RSX Primitive | Value | D3D12 | Conversion |
|--------------|-------|-------|------------|
| Points | 1 | POINTLIST | Direct |
| Lines | 2 | LINELIST | Direct |
| Line Loop | 3 | LINESTRIP | Add closing edge index |
| Line Strip | 4 | LINESTRIP | Direct |
| Triangles | 5 | TRIANGLELIST | Direct |
| Triangle Strip | 6 | TRIANGLESTRIP | Direct |
| Triangle Fan | 7 | TRIANGLELIST | Expand: center + edge pairs |
| Quads | 8 | TRIANGLELIST | Split: 2 triangles per quad |
| Quad Strip | 9 | TRIANGLELIST | Expand |

Conversion functions generate index buffers:
- `rsx_convert_triangle_fan(first, count, indices, max)` — (N-2)×3 indices
- `rsx_convert_quads(first, count, indices, max)` — (N/4)×6 indices
- `rsx_convert_line_loop(first, count, indices, max)` — N+1 indices

### Vertex Format Mapping (`rsx_vertex_formats.h`)

Maps RSX vertex attribute types (from `NV4097_SET_VERTEX_DATA_ARRAY_FORMAT`) to DXGI formats for D3D12 input layout descriptors:

| RSX Type | ID | Component Size | DXGI Formats (1/2/3/4 components) |
|----------|-----|---------------|----------------------------------|
| None | 0 | - | Disabled |
| S1 (snorm16) | 1 | 2 bytes | R16_SNORM / R16G16 / - / R16G16B16A16 |
| F (float32) | 2 | 4 bytes | R32_FLOAT / R32G32 / R32G32B32 / R32G32B32A32 |
| SF (float16) | 3 | 2 bytes | R16_FLOAT / R16G16 / - / R16G16B16A16 |
| UB (unorm8) | 4 | 1 byte | R8_UNORM / R8G8 / - / R8G8B8A8 |
| S32K (s16) | 5 | 2 bytes | (same as S1) |
| CMP (packed) | 6 | 4 bytes | Custom (11-11-10 bit) |
| UB256 (uint8) | 7 | 1 byte | R8_UINT / R8G8 / - / R8G8B8A8 |

---

## RSX Shader Translation (Future Work)

The RSX uses a proprietary shader ISA derived from NVIDIA's NV40/NV47 architecture:

### Vertex Programs
- Stored in "transform program memory" on the RSX, loaded via `NV4097_SET_TRANSFORM_PROGRAM_LOAD` (method 0x1E9C).
- Up to 512 instructions per program.
- 4-component vector operations (float4).
- 16 input attributes, 16 output varyings.

### Fragment Programs
- Stored in VRAM or main memory at the address written to `NV4097_SET_SHADER_PROGRAM` (method 0x08E4). The low 2 bits indicate memory location (0=local, 1=main).
- Variable length (terminated by end instruction).
- Operates on interpolated fragment values + textures.

### Translation Strategy

1. **Parse** RSX shader bytecode (NV40 ISA encoding)
2. **Convert** to an intermediate representation (instruction list with typed operands)
3. **Emit** HLSL (for D3D12) or GLSL/SPIR-V (for Vulkan)
4. **Compile** at runtime using `D3DCompile` or `glslang`
5. **Cache** compiled shaders by content hash to avoid recompilation

**Practical approach for initial ports:** Most PS3 games use only 10-50 unique shader programs. Rather than implementing a full NV40 ISA translator, start by:
1. Dumping the raw shader bytecode when `SET_SHADER_PROGRAM` / `SET_TRANSFORM_PROGRAM_LOAD` are called
2. Manually writing equivalent HLSL for each unique shader
3. Building a per-game shader lookup table

**Reference implementations:**
- RPCS3: `rpcs3/Emu/RSX/Program/RSXVertexProgram.cpp` and `RSXFragmentProgram.cpp`
- Mesa NV40: `src/gallium/drivers/nouveau/nv30/` (open-source NV40 shader compiler)
- envytools: NV40 ISA documentation at [envytools.readthedocs.io](https://envytools.readthedocs.io/)

---

## Memory Architecture

The RSX has two memory regions:

| Region | Size | Guest Address | Purpose |
|--------|------|---------------|---------|
| **Local (VRAM)** | 256 MB | Configured at init | Framebuffers, textures, vertex data |
| **Main (mapped)** | Variable | Game-specified | GPU-accessible system memory |

`cellGcmMapMainMemory()` makes a region of main memory visible to the RSX by mapping it into the IO address space. The mapping creates entries in the offset table that `cellGcmAddressToOffset()` uses for translation.

**In ps3recomp**, both regions are in the same flat guest VM address space. The distinction matters for the RSX command processor (which needs to know whether a texture/buffer address is in local or main memory) but not for the host CPU (which can access both via `vm_base + addr`).

---

## Integration Guide (For Game Porters)

### Step 1: Null Backend (Prove Command Flow)

```c
// In your game's main.cpp, before entering the game loop:
rsx_null_backend_init(1280, 720, "My Game");
```

Verify that:
- `cellGcmInit` succeeds (log shows RSX configuration)
- Display buffers are registered
- The game loop calls flip functions

### Step 2: D3D12 Backend (Real Rendering)

```c
// Replace null backend with D3D12:
rsx_d3d12_backend_init(1280, 720, "My Game (D3D12)");
```

The window should show the RSX clear color. Draw calls are logged to stderr.

### Step 3: Identify Draw Patterns

Look at the `[D3D12] draw_arrays(prim=5, first=0, count=36)` log messages:
- `prim=5` = triangles, `prim=6` = triangle strip
- Check which vertex attributes are enabled and what format they use
- Note the draw count — small counts suggest UI elements, large counts suggest 3D geometry

### Step 4: Wire Vertex Upload

Read RSX vertex attribute state from `rsx_state`, translate vertex data from guest memory to the D3D12 vertex buffer, and issue `DrawInstanced`. Use `rsx_to_dxgi_format()` from `rsx_vertex_formats.h` for input layout creation.

### Step 5: Shader Translation

For each unique shader program the game uses:
1. Dump the bytecode (from the guest address in `SET_SHADER_PROGRAM`)
2. Write an equivalent HLSL shader
3. Create a new PSO with the game-specific shader
4. Map the shader address to the PSO in a lookup table

---

## File Reference

| File | Lines | Purpose |
|------|-------|---------|
| `cellGcmSys.c` | 830 | RSX state management HLE (33+ functions) |
| `cellGcmSys.h` | 310 | GCM struct definitions and constants |
| `cellVideoOut.c` | 100 | Video output resolution/mode config |
| `cellResc.c` | 254 | Resolution scaling (16 functions) |
| `rsx_commands.c` | 400 | NV47xx FIFO parser + state tracker |
| `rsx_commands.h` | 300 | Method defines, rsx_state, rsx_backend |
| `rsx_d3d12_backend.c` | 700 | D3D12 rendering (device, PSO, VB, shaders) |
| `rsx_d3d12_shaders.h` | 100 | Built-in HLSL shader strings |
| `rsx_null_backend.c` | 260 | Win32 window + GDI clear |
| `rsx_primitives.h` | 112 | Topology mapping + index conversion |
| `rsx_vertex_formats.h` | 115 | Vertex type → DXGI format mapping |
