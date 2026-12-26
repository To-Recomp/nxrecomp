# NVN: the Switch's graphics API in the run-time

`runtime/nvn/` (library `nxrt_nvn`, public header `include/nxrt/nvn.hpp`) replaces the NVN driver that a title links into its `sdk` module. The game's own driver
would talk to the GPU through nvdrv and Maxwell push buffers; instead `nvnBootstrapLoader` is overridden (`Process::override_function`) by a host function that
returns host implementations of every NVN entry point, rendered with OpenGL 4.5 core. Guest code, `nvdrv` and the hosbinder relay below it never run NVN code.

Reference material: the public NVN API as reconstructed in h1k421's MIT-licensed `nvn.h` (enumerant values, object sizes, signatures) and the Maxwell instruction
tables of Ryujinx (MIT). Nothing from the game is stored in the repository: the shader translator reads the shaders the game hands to `nvnProgramSetShaders`
at run time.

## Entry points

`nvnBootstrapLoader(name)` and `nvnDeviceGetProcAddress(device, name)` return the address of a host function registered with `Process::register_host_function`;
`runtime/nvn/names.cpp` lists the 535 names the game's loader requests. 493 are implemented; the others abort with `NVN: nvn... is not implemented` the first
time they are *called*. Names outside the list return 0 (as the driver does). `nvn_table_test` keeps the table and the list consistent.

Not implemented (abort naming themselves): compute (`DispatchCompute*`), transform feedback, tessellation levels/patch size, `DrawTexture`, multi-draw-indirect-count, image
bindings (`BindImage*`), storage buffers (`BindStorageBuffer*` record fine, a draw aborts), the `*Deferred` bind variants, viewport swizzles, conditional render, tiled
downsample, sample locations, virtual memory pools (`MemoryPoolMapVirtual`, `VIRTUAL`/`PHYSICAL` pools), sparse textures, GL interop, `ProgramSetShadersExt`,
subroutines, `ResolveDepthBuffer`, stencil cull criteria, coverage modulation tables, `SyncCreateGLSync`. The primitive types QUAD_STRIP and POLYGON abort when drawn; QUADS are converted to triangles.

## Object model

* Builders and state objects (`NVNblendState`, `NVNtextureBuilder`, ...) are plain data in guest memory; `guest_layout.hpp` defines one layout per type inside the size
  fixed by the NVN header. Setters/getters are generated from small field tables (`api_state.cpp`). State objects are copied *by value* into recorded commands.
* Every object with host state (device, queue, window, command buffer, pools, textures, buffers, samplers, programs, syncs, events) stores `{id, tag}` in its first 8 bytes;
  `id` indexes the per-process object table, `tag` catches calls with an uninitialised or foreign object (fatal, naming the function). Pool/offset/size of storage-backed
  objects are mirrored after the handle so the `Get*MemoryPool/Offset` queries work.
* GPU virtual addresses are **guest addresses** (identity): a memory pool's address is the address of its storage, a buffer's address is pool + offset. Draws read vertex, index,
  uniform and copy data straight from guest memory, so there is nothing to synchronise except for the rule below.

## Execution

One worker thread per process (`Gpu`) owns the OpenGL context (EGL surfaceless/pbuffer through `dlopen` on Linux, a hidden window with WGL on Windows; GL is loaded at
run time, nothing links against a GL library). Command buffers record host-side command lists (`cmd.hpp`); `nvnCommandBufferEndRecording` registers the list under a
handle, `nvnQueueSubmitCommands` posts it to the worker. Fences (`QueueFenceSync`, `SyncWait`), events and `QueueFinish` are ordered through the same worker. Command and
control memory are bookkeeping only (the host-side list never runs out; the memory callback is never invoked). State persists between submitted lists (the NVN rule is that
every list sets what it needs).

Update/dirty rules (what the host reads from guest memory, and when):

| data | rule |
|---|---|
| vertex/index buffers, uniform buffers, `UpdateUniformBuffer`, copies | read from guest memory when the command executes; one streaming upload per `(address, size)` and submitted list |
| textures | GL objects. The game streams block-linear texels straight into the pool memory a texture lives in (or gives packaged data), so on every use of a texture that was never rendered to or written through the API, a sampled signature of its guest storage (256 x 64 bytes) is compared; when it changed and is not all zero, the storage is de-swizzled and uploaded. Texels written through the API, clears, copies and rendering make the host copy authoritative and stop the guest sync |
| `ReadTexels`, `CopyTextureToBuffer` | GL read-back into guest memory when executed |
| events | the 32-bit value in pool memory is written/polled by the worker |

Window textures are ordinary render-target textures. `nvnWindowAcquireTexture` hands them out round-robin (blocking when all active textures are in flight),
`nvnQueuePresentTexture` posts a present task: `glFinish`, read-back as RGBA8, pacing to `interval` x 16.67 ms, then `Presenter::present(Frame)`. The front end implements
`nxrt::nvn::Presenter` (the run-time's `--screenshot SEC FILE` presenter writes a PNG).

Window origin: window y = 0 is always memory row 0 (`glClipControl` follows `nvnDeviceSetWindowOriginMode`, the depth mode follows `SetDepthMode`). With the default lower-left
origin the rows are reversed at presentation. Tales of Eternia (upper-left, Unity) shows its title screen, EULA dialog and auto-save notice upright without a reversal (an earlier "reverse in both modes" change only compensated a stale uniform upload that made its final blit skip its own flip).

Device info (`nvnDeviceGetInteger`) answers a Tegra X1 with API 55.15 (values measured on hardware; the SDK 14.3 NVN requires 55.x).

## Textures

Formats: R/RG/RGB/RGBA 8/16/32 (UNORM, SNORM, UINT, SINT, float), depth/stencil, RGBA8 sRGB, RGB565/5A1/4444, RGB10A2, R11G11B10F, RGB9E5, BGRA8, BC1-7 and RGTC, ASTC (needs
`GL_KHR_texture_compression_astc_ldr`; there is no software decoder, an ASTC texture on a driver without it aborts naming the format). The `*_UI2F/I2F` formats abort.
Targets: 1D, 2D, 3D, 1D array, 2D array, cube, cube array, rectangle, 2D multisample. Texture views map to `glTextureView` (levels, layers, format, swizzle, target).
`compute_layout` computes the block-linear layout (64x8-byte gobs, block height from the level height, per-level and per-layer alignment) used for storage sizes and for
packaged data; the gob address swizzle is covered by a hand-computed test. The block height is the one that fits the game's own data: 1.5 x the rows of the level must fill half a block (10 rows -> 1, 11..21 -> 2, 22..42 -> 4, 43..85 -> 8, more -> 16), checked by de-swizzling dumped BC3 textures with every block height (`NXRT_NVN_TEXTURE_DUMP`); mip levels use the same rule on their own height, which is **inferred**, so storage sizes may differ from the real driver's.

## Shaders

The game feeds `nvnProgramSetShaders` with GLSLC output: `NVNshaderData.data` points to *GPU code* (32 prefix bytes, a 0x50-byte shader program header (SPH) at offset
`ctl[0x708]`, then Maxwell SASS; shader constants follow at `ctl[0x700]`) and `.control` to the 0x878-byte *control section* (magic `0x98761234`). Layout facts used (reverse
engineered from the shipped shaders, see `runtime/nvn/shader/translate.cpp`):

* SPH: word 0 bits 0-4 type (1 = vertex/tess/geometry, 2 = pixel), 10-13 stage (1 vertex, 5 fragment); words 6-13 input interpolation (2 bits per component: 1 flat,
  2 perspective, 3 no-perspective); words 18-19 output map (colour target components, depth, sample mask).
* Constant banks: `c[0]` driver (not used by the shipped shaders, abort if read), `c[1]` shader constants (read from the GPU code at `ctl[0x700]`), `c[2]` the per-stage
  texture-handle table (texture binding *i* at byte `0x20 + 8*i`, separate-sampler binding *j* at `0x420 + 8*j`; a handle is `Rt | Rs` where `Rt` = word of the texture table,
  `Rs` = word of the sampler table), `c[3+k]` uniform buffer *k* of the stage.
* Translation (`shader/translate.cpp`, one file; encodings in `shader/opcodes.inc`): (1) every instruction reachable from the entry is decoded (the table of Maxwell encodings
  picks the most specific match; unreachable padding after the final `EXIT` is never decoded); (2) the code is split into basic blocks at branch / SSY / PBK / PCNT targets and
  after predicated control transfers; (3) the SSY/PBK/PCNT stacks are resolved *statically*: `SYNC`, `BRK` and `CONT` become plain jumps to the address on top of their stack,
  and arriving at an address that sits on top of a stack pops it (reconvergence by fall-through). The same address reached with different stacks aborts the translation. Each GLSL
  invocation is a scalar thread, so per-thread this is exact; warp-level reconvergence (quad derivatives after divergent code, `SHFL`) is only as good as GLSL's own rules;
  (4) a dataflow over the blocks tracks what must be known at translation time: texture handles assembled from the c[2] table (`MOV R, c[2][..]`, `LOP.OR R, R, c[2][..]`,
  register copies) and small constants (`MOV32I`, `MOV imm`; used for texture offsets). Values that merge to different handles at a join abort at the fetch; (5) GLSL is emitted:
  straight-line code when nothing jumps (predicated `EXIT`/`KIL` stay `if (P) {...}`), otherwise
  `uint pc = <entry>; while (true) { switch (pc) { case 0x..u: ... default: return; } }` with one `case` per block (fall-through between blocks, `pc = T; continue;` for taken
  branches). Registers are `uint` globals, predicates `bool`, the carry flag `CC_C` is a `uint`, spill space `uint lmem[]`. Attributes are `a_n`/`o_n`/`i_n` at the NVN
  locations, uniform blocks at binding `stage*16 + index`, samplers `tex<k>` (the GLSL type follows how the shader samples the handle) at unit `stage*16 + k`. Compute shaders
  (no SPH: `ctl[0x708] == 0`, code from the start of the blob, local size `ctl[0x748..0x750]`, both inferred from one shader) are translated for inspection only (the run-time has no
  dispatch); their image bindings are `c[2]` slot minus 32 (inferred).
  Implemented: ALD/AST (generic attributes, position, point size, layer, viewport), IPA, float ALU (FMUL/FADD/FFMA all forms, FMNMX, FSET, FSETP, FCMP, MUFU, RRO), double precision
  (DADD/DMUL/DFMA/DMNMX/DSET/DSETP and the f64 forms of F2F/F2I/I2F; register pairs as `double`), integer ALU
  (IADD/IADD32I with `.X/.CC` carry, IADD3 without carry chaining, ISCADD(32I), IMAD/IMUL(32I) including the high word, XMAD (all modes: `.PSL .MRG .CLO/.CHI/.CSFU/.CBCC`, `.H1`),
  SHL/SHR, SHF (32/64-bit funnel), LOP/LOP32I/LOP3, BFE, BFI, POPC, FLO, PRMT (default, F4E, B4E, RC8, ECL, ECR), LEA/LEA.HI, IMNMX, ISETP/ISET/ICMP), MOV/MOV32I/SEL/PSETP/PSET/P2R/R2P
  (predicate registers only), conversions F2F (f32/f16/f64, rounding) F2I I2F I2I (8/16/32 bit, saturation, byte/half select), packed fp16 HADD2/HMUL2/HFMA2 and HSET2/HSETP2 in every
  form (register, constant, 9-bit immediates = the top nine bits of a binary16, 32-bit immediates), LDC (static, and indexed on uniform buffers), LDL/STL and LDS/STS (8..128-bit;
  shared memory is compute only), ATOMS (32-bit add/min/max/and/or/xor/exch/cas, unsigned), BAR.SYNC, MEMBAR, S2R, VOTE.ALL/ANY/EQ with the ballot, general SHFL, SHFL.BFLY on quad
  neighbours (derivatives) and FSWZADD, KIL, EXIT, BRA, SSY/SYNC, PBK/BRK, PCNT/CONT, DEPBAR/NOP/CCTL/BPT, texture fetches:
  TEX (1D/2D/3D/cube, array, implicit LOD / bias / level / zero, constant offsets, depth compare), TLD (including multisample and LOD), TLD4 (component, constant offset,
  depth reference), TXQ dimensions (including images), each with a bindless register handle or an immediate `c[2]` word, SUST.P / SULD.P (formatted image access; loads use
  `GL_EXT_shader_image_load_formatted`). The register layout of the texture
  instructions follows the hardware: `Ra` = [array layer,] coordinates; `Rb` = [bindless handle,] [sample index,] [lod / bias,] [packed 4-bit offsets,] [depth reference];
  TXQ.B takes the handle from `Ra` and the mip level from `Ra+1`. Fixed-function alpha test on target 0 and the fragment depth output as before.
  Special registers: `SR_LANEID` (quad lane in fragment shaders, subgroup invocation elsewhere), `SR_Y_DIRECTION` (1.0), `SR_THREAD_KILL`, `SR_WSCALEFACTOR_XY/Z` (1.0: viewport W
  scaling is never enabled), `SR_TID`, `SR_TID.XYZ`, `SR_CTAID.XYZ` (compute), the lane masks `SR_EQMASK..GEMASK`. A texture handle may also be assembled with the sampler word first
  (`MOV R, c[2][sampler]; LOP.OR/IADD R, R, c[2][texture]`) or from two registers. `EXIT.<cc 0x18..0x1d>` (the CSM / FCSM conditions) and `VOTE.VTG`, which the compiler wraps around
  the position write of some vertex shaders, are treated as "condition never true" / no-op. Vote, ballot, lane masks and non-quad shuffles use the `GL_KHR_shader_subgroup_*`
  extensions (a shader that uses them needs a driver with the extension; the subgroup is assumed to be the 32-lane warp).
  `BRX` (switch statements) reads its jump table at translation time: bank 1 is the shader's own constant data, the `IMNMX` before the `SHL`/`LDC` gives the number of entries, every distinct
  entry becomes a state-machine block and the load becomes a constant array lookup. A branch target on a scheduling word means the instruction behind it.
  Not implemented (abort naming the opcode form, the instruction word and address, and the shader hash): JMX, BRX whose table is not the `IMNMX / SHL 2 / LDC c[1][..] / BRX` switch idiom, CAL/RET/PRET (subroutines), the short texture forms
  TEXS/TLDS/TLD4S, TXD (gradients), TMML, TXA (the operand register layouts are not documented in envytools, nouveau or NAK and cannot be verified), TLD4 PTP offsets, TXQ queries other than
  dimensions, SULD/SUST raw (`.D`) forms and surface atomics, global/generic memory (LD/ST/LDG/STG/ATOM/RED: 64-bit GPU addresses cannot be mapped to a GL buffer, storage buffers are
  unsupported), 64-bit ATOMS and ATOMS.INC/DEC, BAR other than SYNC, `IADD3` with carry chaining, `ISETP.X`, `IMAD.X/.SAT`, `LOP/SHL/SHR/SHF.X`, CSET/CSETP/P2R.CC/R2P.CC/CS2R (condition-code
  register and clocks), the video instructions (VADD, VMAD, VSET...), IDP/IMADSP/FCHK, MUFU.RCP64H/RSQ64H, the Maxwell geometry/tessellation instructions (OUT, PIXLD, AL2P, ISBERD),
  clip distances, geometry and tessellation stages, vertex attributes with integer formats. Texture samplers are always float samplers (integer textures would need `isampler*`),
  images are float images. CC flags other than the carry are not modelled. Everything marked *inferred* above comes from reading one or a handful of shaders; the instruction semantics come from the public
  Maxwell tables (envytools, nouveau's gm107 encoder, Ryujinx) and are exercised by `nvn_shader_test` against hand-computed results, not against hardware.
* `nx-shader-run --vs <hash.data> --fs <hash.data> --size WxH [--floats fs:0:f0,f1,...] [--tex 16:file.png] -o out.png` runs a dumped shader pair offscreen with the buffer words (printed by `NXRT_NVN_DRAW_TRACE`) and textures (`NXRT_NVN_DUMP_RT`) of a traced draw; `--fs-glsl` runs a hand-edited copy of the translation, so one can probe an intermediate register or feed an identity input (a gradient scene and an identity LUT through a colour-grading pass must come out unchanged) without replaying the game. It found the half-precision bug below.
* A uniform buffer rewritten inside the command stream (`UpdateUniformBuffer`, a copy or a clear into guest memory) invalidates the per-submit upload cache; without that the second draw of an object read the first draw's bytes (Tales of Eternia's grading pass got another pass's constants and drew one colour everywhere).
* FMUL's scale field runs None, D2, D4, D8, M8, M4, M2.
* Half-precision instructions: a constant-buffer operand of HADD2/HMUL2/HFMA2 is an f32 (the game stores 0.2126 as 0x3e59c000 there), MRG_H1 writes lane 1 of the result into the high half.
* Corpus tooling: `NXRT_NVN_SHADER_DUMP=<dir>` makes the run-time write every shader it translates as `<hash>.data` (the GPU code blob) and `<hash>.ctl` (control section) and
  turns translation failures into warnings. `nx-shader` (CMake target in `runtime/nvn`, source `tools/nx_shader.cpp`) runs the translator on such files or directories:
  `nx-shader [--validate] [-q] [-o outdir] <hash.data | dir>...` prints the GLSL (or the error), `--validate` pipes each result through `glslangValidator`, `--sass` lists the
  decoded instruction forms. The hash is a FNV-1a of the code words up to the last decoded instruction.

`Config::shader_compiler` replaces the translator (tests inject GLSL).

## Performance notes

Per draw: all fixed-function state is re-applied (about 60 GL calls), vertex/uniform ranges are copied from guest memory into a 64 MiB GL ring buffer (deduplicated per
`(address, size)` within a submitted list), textures resolve through the pools. Presentation reads the frame back (`glGetTextureImage`) and hands RGBA8 to the presenter: one
8 MB copy per 1080p frame. `FenceSync` and presentation call `glFinish`. This is simple and correct, not fast; the first optimisation steps would be dirty tracking of the
fixed-function state and persistently mapped upload buffers.

## Tests

`nvn_gl_test` (loader, device info, builders, clear/scissor/blend/indexed draw/texture sampling/present, packaged texture, block-linear layout), `nvn_shader_test`
(hand-assembled SASS through the whole path: interpolated colour, constant buffers and shader constants, alpha test, texture fetch / texel fetch / size query through the handle table,
if/else, loops with break and continue, predicated exit, a 32-bit multiply from XMAD with LOP3/BFE/SHF/POPC and a local-memory spill, all executed with hand-computed results; the translator
is also run without a GPU on one synthetic shader per instruction family and texture kind, validated with `glslangValidator` when it is installed; translator errors) and
`nvn_table_test`. GPU tests print `SKIP` and exit 77 when no OpenGL 4.5 context can be created (`nvn_shader_test` still runs its translator-only part first and then exits 0); CTest sets `LIBGL_ALWAYS_SOFTWARE=1` so Mesa uses llvmpipe.

## Debugging aids (environment variables of the GPU worker)

| variable | effect |
|---|---|
| `NXRT_NVN_DRAW_TRACE=<file>` | per draw: frame, index, primitive, index count, samples passed (occlusion query), shader hashes, bound uniform buffers, bound textures (handle, object, size, format), render target and blend, depth/stencil/cull/front face/alpha-to-coverage, viewport |
| `NXRT_NVN_TRACE_AFTER=<s>` / `NXRT_NVN_TRACE_FRAME=<n>` | trace the first frame after `s` seconds since device creation / presented frame `n` only; with `NXRT_NVN_TRACE_MIN_DRAWS=<n>` the first frame after `s` whose command list has at least `n` draws |
| (texture targets) | a 3D texture of depth 1 is created as a 2D texture: Unity makes every sampled 2D texture that way and samples it with 2D instructions, and GL needs the sampler type to match the target |
| `NXRT_NVN_TRACE_FILE=<path>` | trace trigger for live sessions: while the game runs, create `<path>` once the screen of interest is shown; the file is removed and the next frame (the next one with `TRACE_MIN_DRAWS` draws) is traced as if `TRACE_AFTER` had elapsed, then the trigger re-arms (create the file again for another frame; `trace.txt` and the dumps keep the frame number) (polled four times a second; nothing is traced before, and `TRACE_AFTER`/`TRACE_FRAME` must be unset) |
| `NXRT_NVN_DUMP_RT=<dir>` | with a traced frame: the colour target of every draw (`f<frame>_d<draw>_obj<id>.png`) and every texture it samples (`f<frame>_tex_obj<id>.png`) as PNG, GL row order (bottom row first) |
| `NXRT_NVN_DUMP_RT_FLOAT=1` | with `NXRT_NVN_DUMP_RT`: also the same targets and textures unclamped as raw RGBA32F (`.rgba32f`, row 0 = GL bottom row), which `nx-shader-run --tex UNIT:file.rgba32f@WxH` reads (HDR targets lose their values in the PNG) |
| `NXRT_NVN_GLSL_OVERRIDE=<dir>` | `<dir>/<hash>.glsl` replaces the GLSL of the stage the draw trace prints as `shader <hash>` (hand-edited copy of what `nx-shader` prints: early `return`s that write probe colours, a region-dependent cut point per screen tile). It found the stale uniform upload below |
| `NXRT_NVN_SKIP_DRAW=<i>` / `NXRT_NVN_ONLY_DRAW=<i>` | skip draw `i` / keep only draw `i` of the traced frame |
| `NXRT_NVN_NO_CULL=1`, `NXRT_NVN_FLIP_FRONT=1`, `NXRT_NVN_NO_A2C=1` | disable face culling, invert the front face, ignore alpha-to-coverage |
| `NXRT_NVN_TEXTURE_DUMP=<dir>` (`NXRT_NVN_TEXTURE_DUMP_WIDTH=<w>`) | write the block-linear bytes of every texture taken from guest memory (optionally of one width) as `tex<id>_<w>x<h>_fmt<hex>_lev<n>_bh<gobs>_pk<0/1>_<layout bytes>_<seq>.tiled`: de-swizzle them offline with another block height to check the layout |
| `NXRT_NVN_SHADER_DUMP=<dir>` | write every translated shader as `<hash>.data` + `<hash>.ctl` (inputs of `nx-shader`); translation failures become warnings instead of aborting |
| `NXRT_OBJ_AUDIT=<file>` (process-wide) / `NXRT_GUARD_FRAME=1` | `NXRT_OBJ_AUDIT` logs every distinct (function, object, caller frame) of the `*SetDefaults`/`*Initialize` calls; `tools/nvn_audit.py <file>` compares the spacing of the objects the title keeps in one frame (or the stride of its arrays) with the sizes of `guest_layout.hpp`. `NXRT_GUARD_FRAME=1` aborts naming the host function that wrote over the saved frame record of its caller |
| `--log-nvn` | calls (sync, submit, present, window origin), texture creation, guest-storage texture uploads, per-list and per-draw counts |

Resolved (classroom scene): the "two families need opposite windings" symptom was not winding. The viewport depth range defaulted to {0, 0}, so a game that
never calls `nvnCommandBufferSetDepthRange` got depth 0 everywhere and draw order replaced depth testing; the front face is taken literally. The default is
now [0, 1] (`nvn_gl_test` has a depth-order regression test).
