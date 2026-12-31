# osvtool: GPUs, encoding and speed

What `osvtool render` does with your
graphics card, and how to change it. The recipes and everyday options are in
the [original's README](https://github.com/Kemerd/OpenOSV/blob/v0.6.5/README.md#the-command-line-tool); `osvtool render --help` lists every option. This page covers what
the OpenOSV Remix fork added: AMD HIP, choosing a GPU, encoding straight from
video memory, and encoder tuning. [OpenOSV Studio](STUDIO.md) sets all of it
from its window.

## Choosing the GPU

`osvtool --version` lists the backends in the build and the GPUs each one
sees. Left alone, `osvtool` uses the first backend that works, in this order:
**CUDA, AMD HIP, OpenCL, CPU**. Within a backend it prefers a discrete card to
an integrated one.

| Option | What it chooses |
|---|---|
| `--device auto \| cuda \| hip \| opencl \| cpu` | The renderer. `cuda` and `hip` stop with an error when they can't run; they never fall back to another GPU |
| `--gpu <index or name>` | Which GPU renders: `0`, `1`, or part of its name (`6700`, `rtx`, `gfx1032`) |
| `--device cuda:<gpu>`, `hip:<gpu>`, `opencl:<gpu>` | Both of the above in one option |
| `--cl-device <index or name>` | The OpenCL device; wins over `--gpu` |
| `--hw auto \| cuda \| d3d11va \| none` | The video decoder: NVDEC, Windows' own (AMD, Intel) or the CPU. Left out, a GPU decoder is used when there is one |
| `--encoder-gpu <index>` | Which GPU encodes: the DXGI adapter for AMF and Quick Sync, the NVENC GPU for NVENC. Left out, the discrete GPU. A GPU that isn't there, or can't run the encoder, is an error |
| `--codec <encoder>` | The encoder: `hevc_nvenc` (default), `hevc_amf`, `hevc_qsv`, `libx265`. If this PC can't use it the render stops; it never switches to another one |

```powershell
# NVIDIA
osvtool render CAM_0001.OSV --all --mode equirect --size 7680x3840 --device cuda --codec hevc_nvenc --out CAM_0001_360.mp4

# AMD
osvtool render CAM_0001.OSV --all --mode equirect --size 7680x3840 --device hip --codec hevc_amf --out CAM_0001_360.mp4
```

Two environment variables pick the DXGI adapter where no option does:
`OPENOSV_D3D11_ADAPTER` for D3D11VA decoding and `OPENOSV_AMF_ADAPTER` for AMF
(and for decoding, when the first isn't set). `OSV_CUDA_DEVICE`,
`OSV_HIP_DEVICE` and `OSV_CL_DEVICE` set a default for `--gpu`.

## How a video frame reaches the encoder

`osvtool` takes the shortest path the machine allows:

1. **Direct NVENC.** With the CUDA renderer and `hevc_nvenc` on the same GPU,
   the finished frame goes from video memory straight into the encoder. It is
   never copied to system memory, and `ffmpeg.exe` isn't used for the video.
2. **10-bit through FFmpeg.** CUDA and HIP pack the frame as 10-bit YCbCr
   (`p010le`) on the GPU, read it back once and pipe it to `ffmpeg.exe`.
3. **16-bit RGB through FFmpeg.** Every other renderer.

It falls back down that list by itself, and the log says why. Direct NVENC
needs even dimensions, encoder flags it knows, and `--encoder-gpu` unset or the
same as the rendering GPU.

An equirect `.mp4` gets its 360 tags and its fast-start index in one rewrite of
the file at the end, which shows its own progress.

## Lookahead and video memory

NVENC's lookahead holds future frames in video memory. At 8K that can overflow
the card into shared system memory, and the render slows to a crawl. Before the
encoder opens, `osvtool` checks how much is free and lowers `-rc-lookahead`,
or turns it off, to fit. The log shows it: `capped rc-lookahead 32 -> 19`.

* **Tune HQ** (the default) suits 8K on every card. Expect about 16 frames of
  lookahead on 8 GB.
* **Tune UHQ** (RTX 40 and 50) needs far more memory: about 18 frames of
  lookahead on 12 GB, none on 8 GB, where HQ is the better choice. UHQ only
  works with 4 B-frames, so `osvtool` sets that for you.

`OPENOSV_NVENC_NO_VRAM_CAP=1` turns the check off.

## Tuning the encoder

`--crf` sets the quality for every encoder. For anything else, put FFmpeg's own
flags in the variable for your encoder; they're added after the defaults, so
they win:

| Encoder | Variable | Built-in settings |
|---|---|---|
| `hevc_nvenc` | `OPENOSV_NVENC_EXTRA` | `-preset p7 -tune hq -rc vbr -cq <crf> -multipass fullres -rc-lookahead 32 -spatial-aq 1 -bf 2 -g 100` |
| `hevc_amf` | `OPENOSV_AMF_EXTRA` | `-rc cqp` at `<crf>` |
| `hevc_qsv` | `OPENOSV_QSV_EXTRA` | `-preset slow -global_quality <crf>` |
| `libx265` | `OPENOSV_X265_EXTRA` | `-preset medium -crf <crf>`; your `-x265-params` are merged with the HDR ones |

For example, a faster NVENC encode on a card with two encoders (RTX 4070 Ti and
up):

```powershell
$env:OPENOSV_NVENC_EXTRA = "-preset p5 -multipass qres -split_encode_mode forced"
```

Studio's tuning drawer builds these for you, and its **Command** box shows the
result.

## Looking ahead

The seam and parallax correction are measured once for every 8 frames. Doing
that on the spot stalls the render, so `osvtool` measures the next group while
the current one renders:

| Renderer and decoder | Looks ahead |
|---|---|
| CUDA with NVDEC | Yes, from the frames already in video memory |
| HIP with hardware decoding | Yes, decoding up to 6 frames ahead (about 0.35-0.5 GB more RAM) |
| Everything else, `--hw none` included | One frame of decoding only: measuring ahead gained nothing there |

It never changes the picture. Frames are bit-identical with and without it.

## Speed

8K (7680 x 3840) equirect, 10-bit, from 8K clips:

| GPU | Settings | Result |
|---|---|---|
| RTX 4070 Ti | defaults (p7, two-pass) | about 100 ms per frame; the encoder is the limit |
| RTX 4070 Ti | p7, split-frame encode forced | 16.9 fps |
| RTX 4070 Ti | p5, quarter-res two-pass, split-frame forced | 26.8 fps |
| RX 6700S | HIP, D3D11VA, `hevc_amf` | 75-81 ms per frame (93-97 before the look-ahead) |

Each was measured on one machine, on short clips; yours will differ.

## Switches for troubleshooting

| Variable | Effect |
|---|---|
| `OPENOSV_DIRECT_NVENC=0` | Encode through `ffmpeg.exe` instead of directly |
| `OPENOSV_P010=0` | Send 16-bit RGB instead of 10-bit YCbCr |
| `OPENOSV_NVENC_NO_VRAM_CAP=1` | Leave the lookahead as asked, whatever memory is free |
| `OSV_HIP_PROFILE=1` | Log where HIP's time goes |

**If a render misbehaves,** run `osvtool selfcheck` first. It compares each GPU
renderer in the build, and its optical flow, with the CPU's result. A backend
whose hardware isn't there is reported as `[SKIP]`, which is normal.
