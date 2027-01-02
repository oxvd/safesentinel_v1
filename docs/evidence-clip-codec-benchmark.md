# Evidence Clip Codec — OpenH264 Tuning and Benchmark (2027-01-02)

This note records the measured OpenH264 tuning for the primary evidence clip
encoder (`libopenh264`, H.264 in MP4 with `+faststart`). It replaces the old
libx264 fallback: `libx264` is no longer built, linked, or referenced by the
clip encoder chain.

> **Pin refresh (2027-01-02):** BtbN pruned the original `autobuild-2026-12-20`
> archives (404 in CI configure), so both URLs were refreshed to
> `autobuild-2027-01-02-12-40` (`ffmpeg-n8.1.4-55-g7a270aa3e4`) with new
> SHA-256 pins. The installed Linux archive was verified to contain
> `libopenh264`, `--disable-libx264`, and no `libx264` encoder; the OpenH264
> unit/integration gates run against the refreshed pin. Benchmark numbers below
> were originally recorded on the 8.1.4-43 build of the same 8.1.4 LGPL/OpenH264
> configuration. BtbN keeps only ~10 days of autobuilds, so a durable mirror or
> from-source FFmpeg build remains an open CI supply-chain task.

## What changed in the build

- **Linux and Windows x64** now both link the pinned BtbN **LGPL-only** FFmpeg
  shared build (`ffmpeg-n8.1.4-55-g7a270aa3e4`, autobuild
  `2026-12-20-12-53`), which embeds OpenH264 (`libopenh264` encoder) inside
  `libavcodec` and does **not** contain `libx264`.
  - Windows archive SHA-256:
    `80c973bb7d33245da672c99f60f80366551954d6782b59f427e2ab4ab0778a9d`
  - Linux x64 archive SHA-256:
    `77a9e54d35db50035f36b9e2ba3a12f7256148331c50c7600a2e20576251e627`
- Linux previously used Ubuntu's system `libavcodec-dev`/`libavformat-dev`.
  Ubuntu's FFmpeg package is built with `--enable-gpl --enable-libx264` and
  **without** `--enable-libopenh264`; that is why the runtime silently fell
  back to libx264. Release builds now fetch and bundle the five shared
  `libavformat`, `libavcodec`, `libavutil`, `libswscale`, `libswresample`
  libraries under `/opt/safe-sentinel/lib` (same approach as Windows DLLs) and
  no longer install distro `ffmpeg` in the runtime image/package.
- `ClipCodec` is now strictly `openh264 -> mpeg4 -> mjpeg`. Tests assert
  `clip_encoder_available(openh264)` and that the chain order starts with
  `libopenh264` (no skip marker), so CI fails if OpenH264 is missing.
- OpenH264 source version pin embedded by BtbN:
  commit `d6f1960cdd746f6dc2702d90a4162d483b932782` (2026-12-16). License:
  BSD-2-Clause (`licenses/openh264.txt`).

## Tuned defaults (`OpenH264Tuning`)

| Parameter | Default | Why |
|---|---|---|
| Profile / entropy | `main` / `cabac` | Main and High produced byte-identical size/quality on the corpus (OpenH264 uses CABAC for both here); Main has the widest legacy decoder compatibility (old WMP/hardware decoders). Baseline/CAVLC was 7–14% larger with no quality gain. |
| Rate control | `quality` | `quality` and `bitrate` produced nearly identical size/quality; `quality` was marginally smaller on the corpus. |
| Target bitrate | `bits_per_pixel = 0.25` of `width*height*fps`, clamped to `400 kbps..4 Mbps` | 768×432×12 × 0.25 ≈ **1.0 Mbps** target. This is headroom for busier/high-noise scenes; on the corpus OpenH264 quality mode actually used ~0.31 Mbps. Earlier `1/6` (~650 kbps) saved ~32 KB but had slightly lower SSIM; `0.5` added only ~9 KB over `0.25` with no measurable gain. |
| GOP | `2 s` (24 frames at 12 FPS) | Keyframe every 2 s helps browser seeking/preview; 5 s only saved ~12% size with no measurable quality gain. |
| `allow_skip_frames` | `false` | Evidence clips must keep every sampled frame; dropping frames would break time alignment with event dwell/overlay timestamps. |
| Loop filter | enabled | Standard H.264 deblocking; no reason to disable. |
| B-frames / threads | `0` / `1` | OpenH264 wrapper uses I/P only; single-threaded clip assembly keeps CPU bounded and deterministic on the target mini-PC. |
| Pixel format / color | `yuv420p`, limited range (`tv`), BT.470BG metadata | Matches swscale BGR24→YUV420P conversion; players no longer guess color range/matrix. |

## Benchmark methodology

- **Corpus:** 120 frames = 10.0 s at 12 FPS, 768×432 (the demo/analysis evidence
  size), extracted from `demo/media/people-detection.mp4` (5–15 s segment) with
  a burned-in green evidence box and `CAM-04` timestamp banner, stored as
  `frame_0001.jpg…frame_0120.jpg`. The benchmark encoder consumes the exact
  production JPEG-frame input path (`FfmpegClipEncoder` + libswscale BGR24→
  YUV420P + libavformat MP4 `+faststart`).
- **Harness:** `sentinel-clip-bench` (built with the test tree; manual tool,
  not shipped) reports output bytes, wall time, process CPU time
  (`std::clock`), and quality against the same OpenCV-decoded source frames:
  - `PSNR BGR` over all BGR samples (includes a fixed BGR↔YUV conversion floor;
    use for relative tuning comparisons, not as an absolute codec score).
  - `SSIM luma` using uniform 8×8 windows on BT.601 luma, stride 4.
- **Host:** Intel Core i9-9980HK @ 2.40 GHz, 16 vCPUs (Docker builder
  container). This is **not** the target mini-PC; CPU numbers must be
  re-measured on the N100/N150/i3 target before capacity claims.

### Tuning sweep (same 120-frame corpus)

| Profile | RC mode | bpp factor | GOP | Bytes (10 s) | CPU ms | PSNR BGR dB | SSIM luma |
|---|---|---:|---:|---:|---:|---:|---:|
| main | quality | 0.125 | 2 s | 313,383 | 555.7 | 37.91 | 0.9796 |
| main | quality | 0.125 | 5 s | 280,682 | 513.2 | 37.99 | 0.9797 |
| main | quality | **0.25** | **2 s** | **388,414** | **497.6–629.0** | **38.12** | **0.9812** |
| main | quality | 0.25 | 5 s | 340,033 | 491.6 | 38.15 | 0.9814 |
| main | quality | 0.50 | 2 s | 397,880 | 716.7 | 38.11 | 0.9813 |
| main | quality | 0.50 | 5 s | 351,970 | 559.5 | 38.14 | 0.9815 |
| main | bitrate | 0.167 | 2 s | 355,158 | 472.0 | 38.10 | 0.9808 |
| main | bitrate | 0.333 | 2 s | 395,906 | 487.9 | 38.11 | 0.9812 |
| constrained_baseline | quality | 0.167 | 2 s | 382,225 | 483.7 | 38.10 | 0.9807 |
| constrained_baseline | quality | 0.333 | 2 s | 440,438 | 480.2 | 38.12 | 0.9813 |
| main | quality | 0.333 | 1 s | 474,883 | 515.9 | 38.23 | 0.9822 |

Final default repeated three times: **388,414 bytes** each run (same frame
content; deterministic size), CPU **497.6 / 509.6 / 629.0 ms**, wall
**510.3 / 527.7 / 640.7 ms** — roughly 0.5 s of single-thread CPU per 10 s
clip (~20× real time).

For context, older demo clips produced by libx264 at the same 768×432 / 12 FPS
settings in the pre-change workspace were about **667 KB–1.0 MB** per 10 s
clip. Different clips/content make that a contextual comparison rather than a
controlled A/B; the controlled conclusion is that OpenH264 at the tuned
settings stayed under 400 KB on the corpus with faster-than-real-time encode.

After deployment, the first real demo-service event clip
(`evt_01MBB9MH7EGM9E4BQX8BA083HN`) measured **733,196 bytes / 119 frames /
9.92 s**, H.264 Main 768×432 `yuv420p` `tv/bt470bg`, full libav decode OK — in
the same size class as the old libx264 clips, now produced by OpenH264 with
`codec_chain: ["libopenh264","mpeg4","mjpeg"]`.

### Output validation

`ffprobe` and full decode of the final default output:

- Container: MP4, duration 10.000 s, 120 frames, 12/1 FPS, `moov` at byte 36
  before `mdat` at byte 1321 (`+faststart`).
- Stream: `h264`, profile **Main**, level 2.2, 768×432, `yuv420p`,
  `color_range=tv`, `color_space=bt470bg`.
- Full libav decode: all 120 frames decoded without error (`ClipEncoderTest`
  also asserts H.264 ID + Main profile + 10 decoded frames on its fixture).
- **Chrome HTML5 playback:** headless Google Chrome on macOS loaded the clip in
  a `<video>` element and reached `loadeddata` + `play()` with
  `videoWidth=768`, `videoHeight=432`, `duration=10`, `readyState=4`.
- Still manual / external before GA: Safari, Edge, Firefox, VLC, Windows Media
  Player matrix on target machines. The file is standard H.264 Main/MP4 with
  `yuv420p` and faststart, matching what the previous libx264 path emitted
  (libx264 default High profile; Main is at least as widely supported).

## Reproduce

```bash
# after configuring/building linux-release (fetches pinned BtbN FFmpeg)
cmake --build --preset linux-release --target sentinel-clip-bench
# extract the 120-frame benchmark corpus (requires ffmpeg with drawtext font)
mkdir -p /tmp/h264bench && cd /tmp/h264bench
ffmpeg -hide_banner -loglevel error -ss 5 -i people-detection.mp4 -t 10 \
  -vf "drawbox=x=100:y=80:w=160:h=220:color=green@0.8:t=3,drawtext=text=CAM-04 2027-01-02 12.34.56:fontsize=18:fontcolor=white:x=10:y=10:box=1:boxcolor=black@0.6" \
  -frames:v 120 -c:v mjpeg -q:v 3 frame_%04d.jpg
/src/build/linux-release/bin/sentinel-clip-bench \
  --frames-dir /tmp/h264bench --output /tmp/h264bench/clip.mp4 \
  --profile main --rc-mode quality --bits-per-pixel 0.25 --gop-seconds 2
```

## Licensing caveat (unchanged, legal review required)

OpenH264 **source** is BSD-2-Clause and the text ships in
`licenses/openh264.txt`. H.264 patent licensing and Cisco binary-distribution
terms (for self-built binaries versus Cisco-provided binaries) still require
legal confirmation before GA. This is a legal decision, not a tuning result.
If OpenH264 is not cleared, the already-implemented `mpeg4` (MP4) / `mjpeg`
(AVI) fallbacks remain the shipping default without interface changes.
