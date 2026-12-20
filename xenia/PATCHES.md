# Changes to the vendored Xenia

`xenia/src/xenia` is Xenia's D3D12 GPU, UI/presenter and base code from
[xenia-canary](https://github.com/xenia-canary/xenia-canary) at commit
`1c81b867473806b2845a1946b2d185c9d888a319` (the one `installer/deps.py` pins;
Xenia is BSD-licensed, see `xenia/LICENSE`), edited in place to run inside the
DAO runtime. Changes in upstream files are marked `DAO` where they are
not obvious.

To see a file's changes against that commit:

```bash
git -C tools/xenia-canary show 1c81b867:src/xenia/gpu/texture_cache.cc | diff -u - xenia/src/xenia/gpu/texture_cache.cc
```

(The installer's checkout of xenia-canary is sparse; `git show` reads the file
from its history either way.)

## Added files

These are this project's (MIT, the repository's `LICENSE`), not Xenia's.

- `dao_host.h`: the runtime services Xenia's code calls instead of its kernel and
  CPU modules (interrupts, guest threads, the window).
- `dao_live_settings.h`: the settings the in-game Graphics menu changes while the
  game runs (vsync, low latency, temporal sharpness, anisotropic filtering, motion
  blur, SMAA, depth of field, frame generation, HDR paper white and peak; and, for depth of
  field, whether its camera is in a conversation's or cutscene's shots, and its field of
  view), as atomics the GPU, presenter and render threads read instead of their cvars
  (also in the upstream files `d3d12_texture_cache.cc` and `d3d12_presenter.cc`).
- `gpu/d3d12/dao_upscale.*`: temporal upscaling (FidelityFX, XeSS or DLSS), motion vectors,
  motion blur: `dao_upscale.h` is its interface, `dao_upscale_impl.h` the class its
  files share and the backends' interface (`UpscalerBackend`); `dao_upscale.cc` the
  frame (draws, resolves, the swap, the composite), the backends
  `dao_upscale_fsr.cc` (FidelityFX), `dao_upscale_xess.cc` (XeSS) and
  `dao_upscale_dlss.cc` (DLSS, through `ui/d3d12/dao_streamline.*`; XeSS and DLSS fall
  back to FSR), `dao_upscale_motion.cc` the motion vectors,
  `dao_upscale_hdr.cc` true HDR, `dao_motion_blur.cc` motion blur,
  `dao_upscale_dof.cc` depth of field,
  `dao_upscale_fg.cc` frame generation (FSR 3.1), and `dao_smaa.cc` SMAA without
  temporal upscaling (its shader and lookup textures in `thirdparty/smaa`).
- `ui/dao_frame_pacer.cc`: frame generation's presentation: the presenter's
  thread that paints each generated frame and, half a frame later, the real one.
- `ui/d3d12/dao_low_latency.*`: low latency (AMD Radeon Anti-Lag 2, the header in
  `thirdparty/antilag2`, or NVIDIA Reflex): set up with the device (provider), its
  once-a-frame wait, which DAORecomp calls as the game reads the controller, and Reflex's
  markers of each frame's stages (the swap, the command processor's issue and submission
  of it, the presenter's present).
- `ui/d3d12/dao_streamline.*`: NVIDIA Streamline (headers in `tools/Streamline-SDK`, its
  DLLs loaded at run time) for Reflex and DLSS, with manual hooking: the provider starts
  it before the device on an NVIDIA GPU (any GPU with `DAO_STREAMLINE_ANY_GPU=1`, Reflex
  only) when low latency is on or DLSS chosen, and stops it if neither is supported, and
  creates the
  direct queue through its device proxy (keeping the native queue), and the presenter
  creates the swap chain through its factory and queue proxies.
- `gpu/d3d12/dao_frame_trace.h`, `gpu/d3d12/dao_gpu_timing.h`: diagnostics.
- `gpu/d3d12/dao_command_processor.cc`, `dao_render_target_cache.cc`,
  `dao_texture_cache.cc`, `ui/d3d12/dao_presenter.cc`, `dao_provider.cc`:
  this project's member functions of the upstream classes next to them, which
  their upstream files call through short `DAO` hooks: the HDR copy and the
  upscaler's image at the swap, waits and GPU-written memory reads (command
  processor, which also applies the gamma ramp to the generated frame);
  resolves straight from render targets into textures (render
  target and texture caches); the game's bloom drawn at the console's
  resolution with resolution scaling (render target cache, `dao_native_bloom`:
  its blur's taps are a console pixel apart and would leave gaps, showing as
  copies of bright edges), and its depth of field's half-resolution passes the
  same way (`dao_native_depth_of_field`: streaks in the blurred background),
  both only at their half-resolution pitch (their blur material serves the
  Fade at full resolution too); the frame latency wait, HDR output and scRGB
  captures (presenter); device removed logging and `DAO_DRED` (provider). The
  depth of field's blend also reads its blur bilinear rather than point
  sampled (the sampler set in `d3d12_command_processor.cc`'s `UpdateBindings`,
  and the texel center snap of point sampling turned off in
  `UpdateSystemConstantValues_Impl`).
  With `dao_console_depth_of_field` off, the game's depth of field's passes
  are skipped (`IssueDraw` returns before drawing them) and its blend draws
  the scene alone (its MaxBlur constant zeroed in `UpdateBindings`).
- `gpu/shaders/dao_*`, `ui/shaders/dao_*`: the upscaler's, SMAA's, resolves' and HDR
  output's shaders (compiled by `scripts/build_xenia_shaders.py`).

## Changed upstream files

- `memory.h`: replaced; Xenia's `xe::Memory` cut to the subset the GPU uses,
  backed by DAORecomp's guest memory (`DAORecomp/gpu/xenia_memory.cpp`).
- `base/mapped_memory_win.cc`,
  `base/platform_win.h`.
- `base/filesystem.h`, `base/filesystem_win.cc`, `base/filesystem_posix.cc`:
  `TruncateStdioFile` always seeks, so a file can be written after being read: the
  pipeline and shader storage files are (the installer's CRT failed every pipeline
  storage write without it). `gpu/shader_storage.h` resets a pipeline storage file too
  large to be a real one instead of allocating for it, and seeks both storage files to
  their start before reading their headers (BSD stdio, as on Android, starts an "a+"
  stream at the end; contributed by udarmolota for the Android port).
- `gpu/shader_translator.cc`: the exec instruction loops stop at the end of the ucode,
  and the memexport successor walk takes a target past the control flow as the end
  instead of indexing with it. Shaders loaded from the storage file are not trusted,
  and a crafted one read past its ucode buffer.
- `gpu/dxbc_shader_translator_fetch.cc`: in a draw made native (the bloom's and the
  depth of field's half-resolution passes), the texel center snap of a point-sampled
  fetch first moves the coordinate right and down by the epsilon, in host texels. Its
  pixel centers are on the edges between a resolution-scaled texture's host texels, and
  float error put them on either side, drawing a fixed seam in the depth of field
  (issue #13); the guest's truncation takes the texel to the right or below.
- GPU: `gpu/command_processor.*`, `gpu/pm4_command_processor_implement.h`,
  `gpu/graphics_system.*`, `gpu/gpu_flags.cc`, `gpu/draw_util.*`, `gpu/primitive_processor.cc`,
  `gpu/render_target_cache.*` (a draw the DAO hook makes native, whatever its pitch),
  `gpu/shader_storage.h`, `gpu/shared_memory.*`, `gpu/texture_cache.*`.
- D3D12: `gpu/d3d12/d3d12_command_processor.*` (also low latency's markers at the
  swap), `d3d12_graphics_system.*`,
  `d3d12_render_target_cache.*`, `d3d12_texture_cache.*`,
  `deferred_command_list.*`, `pipeline_cache.*`.
- UI: `ui/presenter.*`, `ui/d3d12/d3d12_presenter.*` (HDR output and its quality High, scRGB throughout where the window shows scRGB,
  else SDR-encoded, as under Proton in an X11 window; vsync;
  frame generation: a second image per mailbox slot, handed to the pacer; the swap
  chain through Streamline's proxies, low latency's markers around Present),
  `ui/d3d12/d3d12_provider.*` (Streamline and low latency set up with the device, the
  direct queue through Streamline), `ui/imgui_drawer.*`, `ui/window_win.*`,
  `ui/windowed_app_context_win.h`.

The first port was made by a patch script; the tree has been edited directly
since, so this file, not a script, is the record.
