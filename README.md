# orbis-reframe

A native Linux video editor for **360° camera footage**: stitching,
gyro stabilization and, above all, **reframing**. Reframing means steering a
virtual camera through the sphere over time to get a normal flat video out of a
360° recording.

[![The orbis-reframe editor: a reframed ride on a country road with a picture-in-picture inset, the Media sidebar on the left, the Picture in picture tab on the right, a player bar under the video and a timeline with video, camera mic, music and overlay tracks below](site/screenshot-1400.jpg)](site/screenshot-full.jpg)

**Website:** <https://schabo.github.io/orbis-reframe/>

▶ **Demo video:** [plate blur and stabilization on a motorcycle ride](https://youtu.be/BER8GgtOpjQ)
(YouTube, 3:41)

> **AI disclaimer:** most of the code in this project was written with AI,
> using [Claude Code](https://claude.com/claude-code) with Claude Opus 5.5.
> The design, direction and testing on real footage are human.

## Status: "Works on my computer"

A work in progress: expect bugs (please
[report them](https://github.com/Schabo/orbis-reframe/issues)) and missing
features. It's tested on NVIDIA graphics; AMD and Intel are supported
best-effort. Setups users have confirmed are under
[Confirmed working](#confirmed-working).

[Download](https://github.com/Schabo/orbis-reframe/releases/latest) a
`.deb` for Debian or Ubuntu, or an AppImage for other distributions. The
[user manual](https://schabo.github.io/orbis-reframe/manual/) starts with
what your computer needs and how to install. Questions? Join the
[Discord server](https://discord.gg/zDXUDd5Te).

## Supported cameras

The **X5**, the camera orbis-reframe is built and tested on, and the
**Antigravity A1** are supported. The others are
[experimental](docs/formats/README.md#when-a-camera-is-supported): their
clips open, stitch, stabilize and export, tried on a contributor's or a few
test clips, but some of the checks a supported camera passes are still open.

| Camera | Support | Modes | Notes |
|---|---|---|---|
| Insta360 X6 | Experimental | 8K, 6K, 4K | 10-bit, I-Log and Dolby Vision (HLG) through LUTs. Lens guards unchecked. |
| Insta360 X5 | **Supported** | 8K, 5.7K, 4K 120 | Every capture mode tried so far, I-Log through the camera maker's LUT, lens guards, GPS from a connected GPS remote. |
| Insta360 X4 Air | Experimental | 8K, 6K, 4K | Plays from the camera's preview file. |
| Insta360 X4 | Experimental | 8K, 5.7K, 4K 100 | Every 360 mode, plays from the camera's preview file. Standard and premium lens guards, read from the file when set in the camera's menu. |
| Insta360 ONE X2 | Experimental | 5.7K | One file per lens, opened from either. The stitch isn't checked against Insta360 Studio's yet. |
| Insta360 ONE R (Dual-Lens 360 Mod) | Experimental | 5.7K | One file per lens, as the ONE X2. The stitch isn't checked against Insta360 Studio's yet. |
| Antigravity A1 (drone) | **Supported** | 8K, 5.2K, 4K 100 | Leveled by the drone's own flight controller; GPS for titles and gauges. Photos don't open yet. |
| DJI Avata 360 (drone) | Experimental | 8K, 6K, 4K 100 | `.OSV` clips, D-Log M through DJI's LUT, stabilized from the drone's own attitude record; GPS for titles and gauges. Chart lens calibration doesn't work on its clips. |
| GoPro MAX | Experimental | 5.6K | `.360` clips, stitched by the camera; chapters open as one clip. GPS and photos not read yet. |
| Insta360 X3, DJI Osmo 360, GoPro MAX2 | Planned | | Needs sample clips to build on. |

What to know about each camera's files is in the user manual's
[Supported cameras](docs/manual/cameras.md). Have another 360 camera?
Support for it needs real footage to build on:
[sample clips wanted](docs/formats/README.md#sample-clips-wanted).

## Confirmed working

Setups other people have run orbis-reframe on and told us about, until
there are enough that a list stops being useful. Each row says what was
confirmed, not more. 

Run it somewhere else? Tell us in
[Discussions](https://github.com/Schabo/orbis-reframe/discussions) or on
[Discord](https://discord.gg/zDXUDd5Te) -- what
works is as useful to know as what doesn't.

| System | Graphics | orbis-reframe | Confirmed |
|---|---|---|---|
| Fedora 44 | NVIDIA | 0.6.1 AppImage | NVIDIA hardware acceleration, sound, stitching |
| Manjaro | AMD Radeon 8060S (Strix Halo), Mesa RADV 26.2.4 | built from source, before 0.5.0 | Vulkan video decode, stitch, the view; export with VA-API and Vulkan video encoders; Insta360 X6 clips (8K30, 6K, 4K; firmware 1.2.36) open and stitch |

## Why

Insta360's own editor, **Insta360 Studio**, runs on Windows and macOS only.
Linux has no way to edit 360° camera footage properly:

- Cameras like the X5 record **dual-fisheye `.insv` files**. They need lens-calibrated
  stitching into a sphere before you can do anything with them. General
  players and editors can't read the calibration or the telemetry.
- The camera's **gyro/accelerometer data** sits in a proprietary trailer at
  the end of each file. Without it there is no stabilization or horizon
  leveling, and 360° footage from a moving vehicle is hard to watch without
  that.
- The most useful part, **interactive reframing**, doesn't exist in Linux
  editors. Kdenlive and Shotcut are built on MLT, which has no concept of
  spherical video or of keyframing a viewing direction. A plugin wouldn't be
  enough, so this is a standalone application.

My use case is **motorcycle footage** from an X5 on a selfie stick. That
footage needs lean-preserving stabilization that removes the shake but keeps
the bike's roll in corners, a level horizon when you want one, and a quick way
to pick where the camera looks at each moment.

Orbis Reframe doesn't use Insta360's Media SDK. An early prototype was built
on it, but its Linux support (an Ubuntu 22.04 / CUDA build and a file-to-file
stitch API) didn't fit an interactive editor on current Linux. So the
container and trailer parser, lens calibration, fisheye→equirect stitch and
gyro stabilization were **reimplemented independently** (`lib/orbis-core/`), from
public documentation and from studying camera-produced files. The editor has
no closed-source dependencies.

## Features so far

**Import and playback**
- Opens the camera's own files directly: Insta360 and Antigravity `.insv`,
  DJI `.OSV` and GoPro `.360` (see [Supported cameras](#supported-cameras)).
- A recording the camera split over several files opens as one clip, its
  sound playing across the joins; if a file of it is missing, the rest
  plays.
- Real-time playback: Vulkan video decode, then a Vulkan compute
  fisheye→view pass on the GPU, with CPU fallbacks.
- Interactive 360° viewport: drag to look around during playback and while
  scrubbing.
- `.orp` projects and `.insv` clips open from the file manager.
- The viewport renders straight from the fisheyes at full source detail.
- Preview a file from the Media tab, with its sound, before putting it on
  the timeline.

**Reframing**
- Keyframed virtual camera: yaw, pitch, roll, field of view and distortion,
  interpolated between keyframes. Set keyframes by dragging the viewport or
  by typing values into the sidebar. Click a keyframe's diamond on the
  timeline to go to it.
- Wide views drawn like a fisheye lens so the edges don't stretch, set
  automatically from the field of view, all the way to **tiny planets**
  (a keyframe move zooms smoothly from a normal view into one).
- **View presets**: Normal, Natural (a Panini view: wide, with a bent
  horizon), Fisheye, Mirror ball, Tiny planet, Globe, Tunnel and Crystal
  ball, each in one click, and keyframed like any other view.
- Easing per keyframe (Linear, Fast to slow, Slow to fast), and moves that
  start and stop gently instead of abruptly.
- **Track subject**: draw a box around a rider, car or anything else in the
  view, and the camera follows it through the sphere. Tracking plays back live
  in the viewport, with the box green while the subject is found and red when
  it's lost, and you stop it when you've seen enough. The result is ordinary
  keyframes you can edit. It works in a gyro-stabilized flat view around the
  subject, so the camera shake and the 360° seam don't get in the way.
- **Split screen**: a clip in two or four panes, each looking its own way
  with its own keyframes, e.g. the road ahead and behind at once.

**Timeline**
- Multiple clips with trim in/out, split, duplicate and reorder, from the
  keyboard or the edit toolbar above the timeline.
- Flat videos (from a phone or an action camera) on the video track too,
  mixed with 360° clips, shown whole with bars or filling the frame.
- Transitions at cuts: crossfade or dip to black.
- Per-clip playback speed (0.25–2×, or fast forward at 4×, 8× or 16×) with
  pitch-preserving audio time-stretch.
- Select several clips with a rectangle, `Ctrl`+click or `Shift`+click, and
  remove them, if you like with their files from the disk.
- Multiple tracks: any number of audio and video (overlay) tracks, which can
  be renamed, reordered, muted, zoomed and scrolled. Tracks keep to fixed
  groups, and a video track folds its sound tracks away under it.
- Music clips with trim, level and fades. Add them from the menu or drag and
  drop them onto the timeline, where their waveforms are drawn.
- Every audio stream in a clip gets its own track, linked to the video: the
  camera's mic and an external mic such as the Insta360 Mic Air.
- **Highlight marks**: the ones set on the camera while recording, read from
  the file, and your own (`M`); jump between them with `Ctrl+↑` / `Ctrl+↓`.
- Keyboard shortcuts for frame stepping, jumping between cuts, split and
  delete (Help ▸ Keyboard shortcuts, F1).

**Picture-in-picture, titles and gauges**
- Flat video files on overlay tracks, drawn as insets over the reframed view:
  position, size, opacity, rounded corners and a border, set in the Picture in
  picture tab or by dragging the inset in the viewport.
- Keyframe an inset's position, size and opacity, and bring an overlay forward
  or send it back. A PiP's own sound comes along on its own track, linked
  like a video clip's.
- Text titles on overlay tracks, started from ready-made tiles in the
  Overlays tab: font (from a list of the installed fonts, the last three
  used on top), colour, alignment, outline, shadow, box and spacing,
  keyframed and faded like an inset, and sliding, popping or typing in and
  out.
- Titles show the recording time as a running clock and the date, and,
  from the camera's GPS, the speed, altitude and heading; from its motion
  sensor, the lean angle and G-force. On the X5 the GPS is lined up with
  the video by the motion sensor.
- **Gauges** draw those values as a dial, a bar, a heading tape, a lean
  dial or a G circle, and a **route** map: the road around you, turning as
  you ride, or the whole trip seen from above.

**Stabilization** (native, from the camera's own IMU data)
- Modes: **Off / Lean follow / Horizon lock / Direction lock / Custom**
  (per-axis strength), à la Gyroflow. Direction lock keeps the horizon
  level and the view pointing one way through bends.
- Accelerometer-fused horizon reference, gyro↔video time sync and optional
  rolling-shutter correction. Antigravity A1 clips are leveled by the
  drone's own flight controller; DJI Avata 360 clips are stabilized from
  the drone's recorded attitude.

**Stitching**
- Stitch based on the MEI fisheye model, using the per-camera calibration
  stored in each file, or your camera's own: **Calibrate lenses** measures
  it from a clip of a chart shown on your monitor.
- The **new stitcher** (experimental, the default for new clips) joins the
  lenses from their lens model and works the rest out from each frame and
  the ones just before it, with no analysis of the clip: a **seam colour
  blend** evens out the lenses' colours where they meet, and **seam flow**
  lines up close things crossing the seam.
- The **depth-aware seam** (what older projects keep): the stitch
  distance is measured along the seam every frame, so near objects (the
  bike, handlebars, hands) aren't doubled, and the seam is cut where the
  lenses agree. The two lenses' colours are measured and matched per clip,
  and the haze a low sun lays over one lens is taken out along the seam.
- Lens-guard profiles per clip, so clips filmed with and without lens
  guards mix in one project.
- Stitch settings and measurements belong to the file: the same in its
  Media tab preview and in every clip made from it.

**Look and sound**
- Per-clip colour grading: exposure, contrast, saturation, temperature. The
  same formula runs in the viewport and in export.
- A 3D LUT (`.cube`) per clip, with a strength: the camera maker's LUT for
  log footage (Insta360 I-Log; load the downloaded zip as it is) or a look.
  Log clips are recognised and ask for their LUT; HDR (HLG) clips are
  converted to normal video with the LUT that comes with the app.
- **Effects** per clip, dragged on from the Effects tab: sharpen, a
  vignette, film grain and a colour look (Black & White, Deep sky, Teal &
  orange, Faded film, or a LUT of your own), in the viewport and the export
  alike.
- Audio playback: level, mute and fades for every audio clip, a level and
  mute per track, and a mixer used in both playback and export.
- Per-clip noise reduction: wind (a generic mode, and a motorcycle mode that
  tracks the engine's harmonics and turns down the wind between them), hiss
  and mains hum for quiet scenes, and voice isolation ("Voice only", or
  "Voice + ambience" that turns the rest down instead) with DeepFilterNet 3.

**Privacy blur**
- Blur number plates per clip: "Scan clip" in the Privacy tab finds them
  faster than real time on the GPU, and the blur shows in the viewport, export
  and screenshots. "Show regions" outlines what the scan found.
- Right-click a blur to remove a false hit, or use "Blur a plate…" to box a
  plate the scan missed; it's followed forwards and backwards from the box.

**Output**
- Flat reframed export of the whole timeline, or a part of it picked on the
  timeline (**Export range**), to H.264/H.265 on the GPU's hardware encoder
  (NVENC on NVIDIA, VA-API or Vulkan video on AMD and Intel), with the
  overlays, titles and gauges composited in and the audio mixed.
- **360° equirectangular export** (2:1 at 3840 × 1920, 5760 × 2880 or
  7680 × 3840, 8-bit or 10-bit H.265) of the full stitched sphere with
  per-clip stabilization, colour grading / LUTs, privacy blur, timeline cuts
  and mixed audio, tagged with Spherical Video V1 and V2 metadata for
  YouTube 360 and VR players.
- Project settings: aspect ratio (16:9, 9:16, 1:1, 4:3), resolution, frame
  rate and bit depth (8-bit, or 10-bit as H.265 Main 10). The viewport is
  letterboxed to the chosen aspect.
- Screenshot of the current view at project resolution (PNG), from the
  player bar.

**Editor**
- A project library to start from: one folder per project, with its exports
  and caches; rename and duplicate projects there.
- Save/load (`.orp`, JSON), undo/redo, and autosave to a recovery file.
- A Media tab with the project's files, which notices files going missing
  and helps find moved ones, and a Media information section with what a
  clip's file says: its mode, lenses, frame rate, bitrate, recording time,
  camera and more.
- A media sidebar in tabs (Media, Overlays, Transitions), settings in tabs
  (Video, Audio, Picture in picture, Overlay, Transition, Privacy) with
  collapsible sections, a player bar under the video, and the timeline
  across the full window.
- Three themes: Ember, Light and Neutral dark.
- A **clip report** (File ▸ Clip report…, or `--clip-report` on the command
  line) describes a recording for a problem report: its files, metadata,
  what the app made of it and its telemetry, with optional measurements and
  pictures.
- Open a clip from the command line trimmed to an in and out point
  (`--in` / `--out`, in seconds), so another app can hand its trim over.

Planned: [more 360° cameras](#supported-cameras) as sample clips come in, a
second 360° clip as an inset, more effects, HDR
export and video noise removal. Further out: face and object blur. The
[roadmap](docs/roadmap.md) has the details.

## Building

Linux only, Wayland only, a GPU with Vulkan: NVIDIA (tested), AMD or Intel
on Mesa (best-effort). Playback uses Vulkan video decode where the GPU has it
and falls back to (slower) CPU decoding where it doesn't; export needs a
hardware encoder: NVENC on NVIDIA, VA-API or Vulkan video on AMD and Intel.
The app tells you at startup what's missing instead of failing. Dependencies are the Debian Testing (or Debian 13, Ubuntu 26.04) packages for Qt 6,
Vulkan, glslang, nlohmann-json, zlib and FFmpeg; sound goes through miniaudio,
which is in the repository (`external/miniaudio/`). OpenCV (analysis tools;
with the contrib modules also subject tracking), ONNX Runtime (voice noise
modes) and ncnn (the plate scan; `scripts/fetch_ncnn.sh`) are optional. [`docs/dev-environment.md`](docs/dev-environment.md) has the full
list and the pinned versions.

```sh
./scripts/build.sh          # configure + build
./scripts/build.sh -r       # build and run
./scripts/package.sh        # release tarball + .deb into dist/debian-testing/ (all features)
./scripts/package.sh --target debian-13      # the same for Debian 13 (or ubuntu-26.04), in a container
./scripts/package.sh --target appimage       # the AppImage into dist/appimage/, built in a Debian 13 container
./scripts/fetch_release.sh vX.Y.Z               # or fetch a draft release's packages into dist/
./scripts/release_test.sh [--target debian-13]  # test them in GPU containers (podman, docs/RELEASE.md; --target appimage too)
```

## Documentation

| Doc | Contents |
|---|---|
| [`docs/manual/`](docs/manual/README.md) | User manual: [getting started](docs/manual/getting-started.md), [supported cameras](docs/manual/cameras.md), [the main window](docs/manual/main-window.md), [timeline](docs/manual/timeline.md), [reframing](docs/manual/reframing.md), [stabilization](docs/manual/stabilization.md), [stitching](docs/manual/stitching.md), [audio](docs/manual/audio.md), [colour](docs/manual/colour.md), [picture in picture](docs/manual/picture-in-picture.md), [titles and gauges](docs/manual/titles.md), [transitions](docs/manual/transitions.md), [privacy blur](docs/manual/privacy.md), [projects and export](docs/manual/projects-and-export.md), [media information](docs/manual/media-information.md), [keyboard shortcuts](docs/manual/keyboard-shortcuts.md) |
| [`docs/architecture.md`](docs/architecture.md) | How the pieces fit, the standing decisions and the rules every change keeps |
| [`docs/roadmap.md`](docs/roadmap.md) | What's planned and how each piece is meant to work |
| [`CONTRIBUTING.md`](CONTRIBUTING.md) | Reporting bugs, building, commit messages, licensing of contributions |
| [`AGENTS.md`](AGENTS.md) | Instructions for AI coding agents (and people) working on the code |
| [`docs/dev-environment.md`](docs/dev-environment.md) | Build dependencies, toolchain, environment switches for diagnosing problems |
| [`docs/formats/`](docs/formats/README.md) | Camera file formats: everything known about the X5 `.insv`/`.lrv` format, and what's known about other cameras |
| [`docs/RELEASE.md`](docs/RELEASE.md) | How to make a release, step by step |
| [`tools/README.md`](tools/README.md) | The developer tools: what each is for, when to use it |

## Sources and thanks

Everything about the cameras' file formats was learned from
**interoperability documentation, published research and camera-produced
files**. No vendor's SDK or software
was ever disassembled. [`docs/formats/`](docs/formats/README.md) marks
every fact with where it came from and how well it's verified. We're grateful
to these projects and people:

- **[Gyroflow](https://gyroflow.xyz/) and
  [telemetry-parser](https://github.com/AdrianEddy/telemetry-parser)** by
  Adrian Eddy and contributors. telemetry-parser's Insta360 reader
  (`src/insta360/`) gave us the trailer record framing and type names, the
  protobuf schema of the metadata record, the raw-gyro scaling, the timestamp
  alignment, the X5 IMU orientation and the lens-profile construction.
  Gyroflow's approach to gyro stabilization (smoothing, per-axis strength,
  horizon lock, rolling-shutter readout time) is the model for our
  stabilization modes. Its DJI reader (`src/dji/`) ships the protobuf
  schemas of the metadata DJI's 360 cameras write.
- **[ExifTool](https://exiftool.org/)** by Phil Harvey. `QuickTimeStream.pl`
  (`ProcessInsta360`) gave an independent decode of the `inst` trailer, which
  we checked our parser against byte for byte. The
  [ExifTool forum thread on the "Parameters" field](https://exiftool.org/forum/index.php?msg=78942)
  covers the short calibration string.
- **[insv-stitch](https://github.com/BenjaminHenriksson/insv-stitch)** by
  Benjamin Henriksson: the 56-token MEI calibration layout, sensor→video
  scaling, the `.insv.pb` sidecar and the IMU→camera matrix for the X5.
- **Insta360**:
  the [X5 online manual](https://onlinemanual.insta360.com/x5/en-us/operating-tutorials/storage/fileformat)
  (file naming, segmented recording) and Insta360 Studio, which we used as a
  visual reference for stitching and horizon leveling.
- **GoPro**: the
  [GPMF documentation](https://github.com/gopro/gpmf-parser/blob/main/README.md)
  (the telemetry's framing, types and tags, and the MAX's orientation and
  stabilization tags) and the MAX's published specifications.
- **[FFmpeg](https://ffmpeg.org/)'s `v360` filter** (`input=gopromax`): its
  stitch of a MAX clip was the reference picture the cube layout and the
  cross-fade were measured against, its output used, not its code.
- **TDK InvenSense**: the
  [ICM-40609-D datasheet](https://invensense.tdk.com/products/motion-tracking/6-axis/icm-40609-d/)
  for the IMU's full-scale ranges.
- **Published methods**: the unified omnidirectional (MEI) camera model
  (C. Mei & P. Rives, "Single View Point Omnidirectional Camera Calibration
  from Planar Grids", ICRA 2007) for the fisheye lens model, and the Mahony
  complementary filter (R. Mahony, T. Hamel & J.-M. Pflimlin, "Nonlinear
  Complementary Filters on the Special Orthogonal Group", IEEE TAC 2008) for
  fusing the accelerometer into the horizon reference.
- **[DeepFilterNet](https://github.com/Rikorose/DeepFilterNet)** by Hendrik
  Schröter and contributors (MIT / Apache-2.0; H. Schröter et al.,
  "DeepFilterNet: Perceptually Motivated Real-Time Speech Enhancement",
  Interspeech 2023): its DeepFilterNet 3 model runs the voice noise modes
  (`resources/models/deepfilternet3`, with ONNX Runtime). FFmpeg's `afftdn`
  filter was a comparison reference in `tools/audio_filter_bench`, not built in.
- **Subject tracking** combines OpenCV's CSRT tracker (A. Lukežič, T. Vojíř,
  L. Čehovin Zajc, J. Matas & M. Kristan, "Discriminative Correlation Filter
  with Channel and Spatial Reliability", CVPR 2017), which follows the subject,
  with the **VitTrack** model from [OpenCV Zoo](https://github.com/opencv/opencv_zoo)
  (Apache-2.0, `resources/models/vittrack`), which checks each frame that it's
  still the same subject.
- **Number-plate detection** uses the YOLOv9-s plate model from
  [open-image-models](https://github.com/ankandrew/open-image-models) by
  ankandrew (MIT, `resources/models/plates`; C.-Y. Wang, I.-H. Yeh &
  H.-Y. M. Liao, "YOLOv9: Learning What You Want to Learn Using Programmable
  Gradient Information", ECCV 2024), run on the GPU by ncnn.

Built with [Qt 6](https://www.qt.io/), [Vulkan](https://www.vulkan.org/),
[FFmpeg](https://ffmpeg.org/) (demux, decode, hardware encode, audio, time-stretch),
[glslang](https://github.com/KhronosGroup/glslang) (shader compiler),
[nlohmann/json](https://github.com/nlohmann/json),
[miniaudio](https://miniaud.io/) (David Reid, Unlicense OR MIT-0; sound
output), optionally
[OpenCV](https://opencv.org/) (analysis tools, subject tracking) and
[ONNX Runtime](https://onnxruntime.ai/) (the voice noise modes) and
[ncnn](https://github.com/Tencent/ncnn) (Tencent, BSD-3-Clause; the plate
scan), and [Lucide](https://lucide.dev/) icons (ISC license; the parts
derived from [Feather](https://feathericons.com/) MIT).

Insta360, Insta360 Studio, X3, X4, X4 Air, X5, X6, ONE X2 and ONE R are trademarks
of Arashi Vision Inc.; Antigravity and A1 are trademarks of their owner;
DJI, Osmo and Avata are trademarks of SZ DJI Technology Co., Ltd.; GoPro,
MAX and MAX2 are trademarks of GoPro, Inc. This project is not affiliated with or endorsed by
Insta360, Antigravity, DJI or GoPro.

## License

Copyright (C) 2026 Markku Kokko

The editor is licensed under the **GNU General Public License v3.0 or later**
([`LICENSE`](LICENSE)).

The orbis-core library in [`lib/orbis-core/`](lib/orbis-core/) (container and trailer parsing,
lens calibration, stitching, gyro stabilization, audio processing) is licensed
more permissively, under **MIT OR Apache-2.0** at your option
([`lib/orbis-core/LICENSE-MIT`](lib/orbis-core/LICENSE-MIT),
[`lib/orbis-core/LICENSE-APACHE`](lib/orbis-core/LICENSE-APACHE)). Every file there carries
an SPDX header saying so. That way other projects can use it, and it can move to
its own repository later. Contributions to `lib/orbis-core/` are accepted under the
same dual license.

Third-party components, their licenses and where the license texts are (in the
source tree and in the packages): [`THIRD_PARTY.md`](THIRD_PARTY.md).
