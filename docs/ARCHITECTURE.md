# Architecture

OpenOSV is a set of static libraries with a strict one-way dependency chain,
with a command line tool, a batch app (OpenOSV Studio) and the Premiere Pro,
DaVinci Resolve and VEGAS Pro plug-ins on top, all reusing the same libraries.

```
osv_core -> osv_container -> osv_meta -> osv_color -> osv_video -> osv_geom
         -> osv_render_cpu -> { osv_render_cuda, osv_render_hip, osv_render_opencl } -> osv_io -> osvtool
```

| Library | Responsibility |
|---|---|
| `osv_core` | `Result`/`Status` error model (no exceptions cross the API), bounds-checked `ByteSpan`/`ByteReader`, `MappedFile`, double-precision `Vec3d`/`Mat3d`/`Quatd`, `ThreadPool`, logging facade |
| `osv_container` | ISO BMFF box walker, sample tables, HEVC configuration, DJI index table and the nested `camd` movie. Everything aliases the file mapping; nothing is copied |
| `osv_meta` | Hand-rolled protobuf wire decoder for the `djmd` tracks, typed `ClipMeta`/`StreamMeta`/`DewarpParams`/`FrameMeta`, format detection, calibration set selection, JSON export |
| `osv_color` | Device-agnostic colour math (`ColorMath.h`, plain C style so the GPU kernels can include it): D-Log M decoding, BT.2100 HLG/PQ, Rec.709 tone mapping, `.cube` export, colour-mode auto-detection |
| `osv_video` | FFmpeg (LGPL, dynamic) HEVC decoding with frame-accurate seeking, optional D3D11VA/CUDA hardware acceleration, dual-stream pairing, LRF proxy splitting |
| `osv_geom` | Kannala-Brandt fisheye model, extrinsic conventions, stream scaling, virtual cameras and equirect layouts, IMU attitude timeline, stabilisation, blend weights, seam search and gain compensation |
| `osv_render` | One per-pixel shader (`osv_kernel.h`) executed by the CPU reference renderer and by the CUDA, HIP, OpenCL and Metal backends; tests and `osvtool selfcheck` compare them with the CPU |
| `osv_io` | PNG/TIFF/EXR writers, MP4 output through an external `ffmpeg.exe`, 360 video tags, IMU CSV, audio extraction |

## Render data flow

1. `OsvFile` maps the clip and builds the track table.
2. `MetadataTrack` decodes the calibration and per-frame metadata;
   `FormatDetector` names the mode; `CalibrationSelector` picks the lens pair.
3. `StreamScaling` + `LensRig` turn the 3840-px calibration into stream-pixel
   lens models with body-to-lens rotations.
4. `AttitudeTrack` (optional) supplies a world-from-body rotation per frame;
   `Stabilization` turns it into a correction rotation.
5. `DualStreamReader` decodes the two fisheye frames (CPU planes or CUDA
   device memory).
6. `RenderParamsBuilder` packs everything into a plain-old-data
   `OsvRenderParams` block (a few KB) that the kernels take by value.
7. The renderer runs `osvShadePixel` for every output pixel: view ray ->
   body ray -> per-lens projection -> validity + feather + occlusion weight ->
   bilinear YCbCr sample -> D-Log M to linear -> blend in linear light ->
   working-space matrix -> output transfer (PQ / HLG / 709 / linear).
8. `osv_io` writes stills or streams frames to `ffmpeg.exe`. For video, CUDA and
   HIP pack the frame as 10-bit YCbCr first; with `hevc_nvenc` on the same card,
   `DirectNvencWriter` in `osvtool` encodes it from video memory instead
   ([`OSVTOOL.md`](OSVTOOL.md#how-a-video-frame-reaches-the-encoder)).

Nothing before step 7 or after it depends on a GPU, so the CPU-only
configuration builds the entire tool.

## Choosing a backend

`RendererFactory` tries CUDA, HIP, OpenCL and the CPU in that order and takes
the first that works. A backend asked for by name fails when it can't run; it
never turns into another one. The plug-ins do the same through `HostContext`.

Which backends exist is decided at build time (`OSV_ENABLE_CUDA`,
`OSV_ENABLE_HIP`, `OSV_ENABLE_OPENCL`). On Windows, `nvcuda.dll` and
`amdhip64_6.dll` are delay-loaded, so one build starts on any machine. AMD's
kernels register themselves before `main()`, so
`tools/osvtool/HipDelayLoad.cpp` answers for the missing DLL. **Every executable
that links `osv_render_hip` needs that file and the `/DELAYLOAD` option.**

## Measuring ahead

The clip engine measures the seam and the parallax mesh once per *bucket* of 8
frames. In a sequential render it measures the next bucket on a worker while
this one renders (`ImporterInstance`): from NVDEC's cached frames on CUDA, or by
decoding up to 6 frames ahead on HIP with hardware decoding. Other
combinations gained nothing and decode one frame ahead. The result is
bit-identical either way.

## Conventions

Every convention that had to be inferred from footage (quaternion order,
rotation sense, crop scale, focal source, colour anchors) is a parameter with a
verified default and a test that fails if the default drifts. See
`docs/GEOMETRY.md` and `docs/COLOR.md`.

## The plug-ins

* **Importer (.prm)**: decodes + stitches to an equirect tagged BT.2100 PQ/HLG
  and hands CPU frames to Premiere (the SDK does not accept GPU frames from
  importers).
* **Effect (.aex)**: AE-style effect with a `PrGPUFilter` CUDA/OpenCL path that
  runs `osv_kernel.h` in reframe mode on the equirect, with host-keyframed
  pan/tilt/roll/FOV/correction parameters.
* **OpenFX bundle (.ofx.bundle)**: the importer's clip engine as a generator and
  the reframe effect as a filter, for Resolve and VEGAS. The viewer controls
  share `plugins/reframe/ReframeUi.*` with the Premiere effect
  ([`RESOLVE.md`](RESOLVE.md#where-the-code-is)).
