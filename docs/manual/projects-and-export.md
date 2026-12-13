# Projects and export

This page covers saving your work as a project, the project's output
settings, exporting the finished video, and saving single frames as
pictures.

<img src="images/file-menu.jpg" width="320" alt="The File menu">

## Projects

A project holds your whole edit: the clips and their order, trims and
speeds, reframe keyframes and split screens, the stabilization, stitching,
colour, audio and privacy settings, the audio and overlay tracks, the project's media (the
**Media** tab, see [The main window](main-window.md#the-media-sidebar)),
and the output settings.

### The project library

When orbis-reframe starts without a file to open, it shows the **project
library**: every project as a card with a picture from its first clip, its
name, when it was last opened, and how many clips it has and how long it
is. A card says so in red when the project's file is gone, can't be read,
or some of its media files are missing.

![The project library with three projects](images/project-library.jpg)

| To | Do |
|---|---|
| Open a project | Double-click its card, or select it and press `Enter`. |
| Start a new project | **New project…** (`Ctrl+N`). |
| Open a project file that isn't listed | **Open other…** (`Ctrl+O`). |
| Rename a project | Right-click its card ▸ **Rename…**, or select it and press `F2`. Both the project's folder and its project file get the new name. Not while the project is open in another orbis-reframe window. |
| Copy a project | Right-click its card ▸ **Duplicate…** and give the copy a name (`<name> copy` is suggested). The copy gets its own folder beside the original, with the project file, its `cache/` (privacy-blur scans and waveforms), its `luts/` and its `looks/`, but not its exports or screenshots. The media files aren't copied: both projects use the same clips. |
| See a project's files | Right-click its card ▸ **Show in file manager**. |
| Take a project off the list | Right-click its card ▸ **Remove from list**, or select it and press `Delete`. Its files are not deleted. |
| Come back to the library | **File ▸ Project library…**. It closes the open project, asking first if there are unsaved changes. |

The library lists the projects you've opened or saved, and every project
folder in the **projects folder**, `~/Videos/orbis-reframe` unless you pick
another with **Change…** at the bottom of the library. New projects go
there by default.

### One folder per project

**File ▸ New project…** (`Ctrl+N`) asks for the project's **name**, its
**location** (the projects folder unless you browse to another) and the
**output**: aspect ratio, resolution, frame rate and bit depth (see
[Project settings](#project-settings); you can change them later in
**File ▸ Project settings…**). It
then makes a folder for the project and saves the new, empty project in it:

```
Summer trip/
  Summer trip.orp   the project file
  cache/            privacy-blur scans, audio waveforms, media thumbnails
  exports/          where exports are saved by default
  screenshots/      where screenshots are saved by default
  luts/             the clips' colour LUTs, copied in when loaded (see Colour)
  looks/            the clips' colour look LUTs, copied in when loaded (see Effects)
```

Deleting the folder deletes the whole project, scans included. The video
and audio files you add stay where they are (see
[Where the clips are](#where-the-clips-are)).

| To | Do |
|---|---|
| Save the project | **File ▸ Save project** (`Ctrl+S`). |
| Save a copy in a new project folder | **File ▸ Save project as…** (`Ctrl+Shift+S`): give the copy a name and location. From then on, `Ctrl+S` saves to the copy. Its privacy-blur scans and the clips' LUTs are copied along. |
| Open a project file from anywhere | **File ▸ Open project…** (`Ctrl+O`), or give the `.orp` file on the command line: `orbis-reframe my-ride.orp`. |

The window's title shows the project's file name, with a `*` while there
are unsaved changes. When you close orbis-reframe, start a new project, open
another project or go back to the library with unsaved changes, it asks
whether to save them. Files still being imported can finish while the
**New project** dialog or the **Open project** file picker is open; then it
asks again before the project closes, so they aren't lost without a
question.

**One window per project.** A project can be open in one orbis-reframe
window at a time: two windows would overwrite each other's changes. While
it's open, a lock file (`<name>.orp.lock`) sits next to the project file.
Opening the project in a second window says it's already open there and
leaves it closed; close it in the first window, then open it again. If
orbis-reframe stopped without closing properly, the lock file it left
behind is ignored and the project opens as usual. That works only on the
computer that left it: for a project in a shared folder that another
computer had open when it stopped, the message names that computer, and
the project stays locked until you delete `<name>.orp.lock` yourself (make
sure orbis-reframe isn't running there first). Where the project's
folder can't be written to, the project opens without a lock file.

**Autosave.** While there are unsaved changes, orbis-reframe writes them
every two minutes to a recovery file next to the project file
(`<name>.orp.autosave`). Your project file only changes when you save. The
recovery file is deleted again when you save, or when you choose
**Discard** on closing. If orbis-reframe stops without closing properly (a
crash, a power cut), the next time you open the project it offers the
changes: **Recover** opens the project as it was at the last autosave, with
the changes unsaved (save them to keep them); **Discard changes** opens it
as it was last saved and deletes the recovery file. A recovery file made
before the project was last saved has nothing the project doesn't: it's
deleted without asking. Measurements written into the project file after
the last autosave are kept when you recover. An untitled project (below)
isn't autosaved until it's saved once.

**Projects from before project folders** (a `.orp` file on its own, made
with version 0.2.0 or older) still open with **Open project…** and save
where they are. Their scans, waveforms and thumbnails stay in `~/.cache/orbis-reframe/`.
**Save project as…** puts such a project into a folder of its own.

**A clip opened on the command line** (`orbis-reframe clip.insv`) starts an
*untitled* project. **Save project** asks for a name and location and makes
its folder.

Another app can hand over the part of the clip to work on:
`orbis-reframe --in 12.345 --out 40.5 clip.insv` opens the clip trimmed to
start 12.345 s and end 40.5 s after the first frame of the file named. The
times are seconds with `.` as the decimal point, and either can be given
alone. They count from that file even when it's a later part of a split
recording, which opens as the whole recording. The clip starts with the
frame at the in time, or the first one after it, and ends just before the
frame at the out time: a frame's time is when it starts, to the
millisecond, so the in point is the time of the first frame to keep and the
out point the time of the first frame not to keep. The trim is an ordinary one:
it's saved with the project, and the clip's edges can be dragged out to the
whole recording. A time past either end of the clip is moved to that end,
and an out point that isn't after the in point opens the whole clip; a
notice in the toolbar says which. Older versions don't know these options
and read `--in` as the file to open.

### Where the clips are

A project doesn't contain the video and audio files: it remembers where they
are. Your original files are never changed.

- **Keep the files where they are.** If a file is moved or renamed after you
  added it, the project can't find it. When you open the project, it says
  *Missing media* and lists each missing file with where the timeline uses
  it (*clip 2*, *inset on “Overlay 1”*, *sound on “Music”*) and its full
  path. The clip can't play: it shows black for its length, with *Can't
  play …: the file is missing* beside the edit buttons, and playback goes
  on to the next clip. Sound from it is silent, and an export refuses to
  start until the file is found
  ([When the export won't start](#when-the-export-wont-start)). The
  project's card in the library says how many files are missing. Either put the file back
  where it was (with its old name), or show the project where it is now:
  in the **Media** tab the file is red, *File not found*; double-click it (or
  right-click it ▸ **Locate file…**) and pick the file. It has to be the same
  file, the same kind and length; another file is refused. Every clip cut
  from it plays again, and other missing files with their names in the same
  folder are found with it, so a folder that moved as a whole takes one pick.
  **Edit ▸ Undo** takes it back. A clip's number-plate scan
  ([Privacy blur](privacy.md)) comes along when the file was moved; after a
  copy it may not, and then the clip needs **Scan clip** again before it can
  be exported with the blur.
- **Files that go away while the project is open** -- a USB drive or memory
  card unplugged, a file moved or renamed in the file manager -- are noticed
  within a couple of seconds, and as soon as you come back to orbis-reframe
  from another window. Their clips turn red with a ⚠ on the timeline, the
  Media tab says *File not found*, overlays and sound from them stop, and
  the line above the timeline names the files. Put them back (plug the drive
  in again) and they're found again by themselves, the same way: the line
  says *Found again*, and the clips play again. Nothing in the project
  changes, so this is nothing to save or undo.
- **A file that can't be read** (a broken or half-finished copy) plays
  black. Copy the good file over it, under the same name, and it's picked
  up the same way, within a couple of seconds: the clip plays again, its
  Media card gets its picture and recording mode, its waveform and
  highlight marks are the new file's, and a picture-in-picture whose new
  file has sound can have it, without reopening the project.
- **A file that breaks off partway** (a damaged copy, or a memory card or
  drive that fails to read): playback holds the last frame that read,
  tries again for about five seconds, then goes on to the next clip. An
  export stops with the file's name and how far into it the reading
  failed, instead of finishing with that clip cut short. Copy a good file
  over it, or trim the clip to end a little before that point.
- **A file shorter than its clip** (replaced by a shorter copy after the
  clip was trimmed): an export stops with the clip's name and how many
  frames the file came short, instead of moving everything after it on
  the timeline earlier against its sound and overlays. Trim the clip's end
  to where the file ends. A clip that ends within its last frame's time
  (a 29.97 fps recording exported at 30 fps can come a frame short) holds
  its last picture to its end.
- **A clip in two files** (the Insta360 ONE X2 and ONE R write each lens of a 5.7K
  clip to its own file, `VID_…_00_…` and `VID_…_10_…`) needs both, in the
  same folder. The project remembers both; if either is gone, the clip is
  missing, and the messages name the file that is. Moved together, one
  **Locate file…** on the clip finds both.
- **A recording split over several files** (the X5 starts a new file every
  29 min 59 s; see [Timeline](timeline.md#adding-clips)) is one clip, and the
  project remembers every file of it. If one of the later files is gone,
  the rest of the clip still plays: the part that's gone is black and
  silent, and red on the timeline with a ⚠ on the clip (hover over it for
  the file's name); the messages and the
  [Media information](media-information.md#recording) section name its
  file, and an export refuses to start while the clip uses that part. There
  is no **Locate file…** for such a file: put it back in the folder with
  the others, under its own name, and it's found again by itself. A file that was
  already missing when you added the recording (a middle one: the files
  around it show the gap) plays black the same way, named as *a file of
  its recording that isn't there*. Opened from a later file when the first
  isn't in the folder, the clip starts at the file you opened; Media
  information names the first file.
- **To move a project with its clips**, put the clips inside the project's
  folder, for example in a `media` folder next to the `.orp` file. orbis-reframe
  then stores their places relative to the project, so you can move or copy
  the whole folder, for example to another disk or computer, and the project
  still finds everything.

Measurements orbis-reframe makes for each clip (gyro sync and seam
alignment) are saved in the project file, and privacy-blur scans in the
project's `cache/` folder. A measurement is written into the project file as
soon as it's done, without saving anything else: it doesn't count as an
unsaved change, and your unsaved edits stay unsaved. **Edit ▸ Undo**
doesn't take a measurement back either. Undoing a change of **Lens guards**
or **Lens calibration** brings back the seam alignment and lens colour
measured with the setting before.

## Project settings

<img src="images/project-settings.jpg" width="444" alt="The Project settings dialog">

**File ▸ Project settings…** sets the shape, size, frame rate and bit depth
of the video you make. A new project gets them from **File ▸ New project…**; this
is where you change them later. Click **OK** to apply your changes, or
**Cancel** to leave them as they were. **Edit ▸ Undo** takes a change back.

| Setting | What it does |
|---|---|
| **Aspect ratio** | The shape of the picture: **16:9 Landscape** (YouTube, TV), **9:16 Vertical** (phone, Shorts, Reels, TikTok), **1:1 Square**, or **4:3**. The viewport takes this shape at once, so you see exactly what will be exported. |
| **Resolution** | The export's size. Each aspect ratio has four sizes, from 720p to 4K (2160p): for 16:9, 1280 × 720, 1920 × 1080, 2560 × 1440 and 3840 × 2160. The export can still pick another size. |
| **Frame rate** | The export's frames per second. **Match first clip** uses the frame rate of the first clip on the video track. Or pick 23.976, 24, 25, 29.97, 30, 50, 59.94 or 60. |
| **Bit depth** | **8-bit** (the default) plays everywhere. **10-bit** keeps finer steps between shades; it needs H.265 (see below). |

Changing the aspect ratio keeps your reframe keyframes: the camera still
looks in the same directions, only the picture is cut to another shape.
Check your framing afterwards, especially when changing between landscape
and vertical.

**8-bit or 10-bit.** A 10-bit export stores four times as many shades per
colour as an 8-bit one, as H.265 "Main 10". It's worth it for clips
recorded in 10-bit (the X6's I-Log and Dolby Vision modes), above all for
log footage you export without a LUT to grade in another program: there,
8 bits show as bands in skies and smooth walls. For a video you upload or
watch as it is, 8-bit looks the same and plays on more devices; older
phones, TVs and some editing programs can't play 10-bit. It's still a
normal (SDR, Rec.709) video, not HDR.

**Frame rate and clips.** Each clip is played at the project's frame rate.
A clip filmed at a higher rate has frames left out, and one filmed at a
lower rate has frames shown twice; frames aren't blended. Slow motion uses
this: a 120 fps clip at 0.25× speed in a 30 fps project shows every frame it
recorded (see [The timeline](timeline.md)).

## Exporting the video

**File ▸ Export flat video…** (`Ctrl+E`) turns the timeline (all of it, or
a part you pick on it) into a normal, flat MP4 video that plays anywhere.

<img src="images/export-dialog.jpg" width="489" alt="The Export Flat Video dialog">

1. Choose **File ▸ Export flat video…**.
2. The dialog sums up what will be exported: the whole timeline or the part
   picked on it (see [What goes into the export](#what-goes-into-the-export)),
   how many clips, how long, how many reframe keyframes, and the frame rate.
3. Pick the **Format**: **Flat video (reframed)** (default for
   **File ▸ Export flat video…**) or **360° equirectangular (2:1)** (default
   for **File ▸ Export 360° equirectangular…**; see
   [Exporting 360° equirectangular video](#exporting-360-equirectangular-video)).
4. Pick the **Resolution**: for flat video the project's size is selected and
   the others keep the project's aspect ratio; for 360° equirectangular the
   2:1 presets are offered (3840 × 1920, 5760 × 2880 and 7680 × 3840),
   defaulting to the one closest to the source clips' sphere resolution.
5. Pick the **Codec**:
   - **H.265 (HEVC)**: smaller files at the same quality. Plays on current
     phones, computers and TVs, and YouTube accepts it. Required above
     4096 px wide (5760 × 2880 and 7680 × 3840).
   - **H.264**: plays on almost everything, including older devices and
     some editing programs that don't take H.265. Files are larger, and
     hardware H.264 encoding is limited to 4096 px wide.
6. Pick the **Bit depth**: the project's is selected (see
   [8-bit or 10-bit](#project-settings)). **10-bit** needs H.265; with
   H.264 the export is 8-bit.
7. Pick the **Quality**:
   - **Standard**: enough for uploading and further editing.
   - **Smaller file**: half Standard's bitrate, for sharing when size
     matters. Busy scenes, like trees and gravel rushing by, can look soft.
   - **High**: twice Standard's bitrate, for footage you'll edit or
     re-encode again.
   - **Custom**: type the bitrate in Mbit/s (1 to 300).

   The box next to it shows the bitrate in Mbit/s, and **File size** the
   approximate size of the finished file. Your choice is remembered for the
   next export.
8. Click **Export…** and choose where to save the file. It's suggested in
   the project's `exports/` folder, named after the project. A file of the
   project's own -- one of its clips, overlays or sound files, or the
   project file -- can't be chosen: saving over it would destroy it, so
   orbis-reframe says so and asks for another name.
9. A progress window shows how far the export has come. **Cancel** stops it
   and deletes the unfinished file. An export that fails part-way deletes
   its unfinished file too.

When it's done, orbis-reframe says where it wrote the file. For a 10-bit
export it also says if something kept it from being fully 10-bit: when the
graphics card's encoder can't write 10-bit H.265, the file is 8-bit
instead; and a clip that can't use the GPU stitch (when the graphics card
can't decode it, for example) is exported with 8-bit precision inside the
10-bit file, named in the message. It also names the clips the graphics card
couldn't decode or stitch, most often because its memory was full: they were
done on the processor, which gives the same picture but takes much longer
(see [If it doesn't start](getting-started.md#if-it-doesnt-start)).

### Exporting 360° equirectangular video

**File ▸ Export 360° equirectangular…** (or picking **360° equirectangular (2:1)**
in the **Format** row of the export dialog) exports the full stitched 360°
sphere instead of a reframed flat view -- ready for YouTube 360, VR players,
or compositing in another editor.

- **Stitch and colour**: uses the exact same lens calibration, lens-guard
  profile, seam handling, rolling-shutter correction, privacy blur, colour
  grading, conversion LUTs and creative colour looks as the flat preview and
  export.
- **Stabilization**: with **Off**, the sphere keeps the camera's own
  orientation frame by frame (useful when compositing multiple takes filmed
  from one locked position). With **Lean follow**, **Horizon lock**,
  **Direction lock** or **Custom**, the stabilizing rotation is applied to
  the whole sphere.
- **Timeline and audio**: trims, cuts, multiple 360° clips, speed changes,
  export ranges and all audio tracks work as in a flat export.
- **What is skipped**: reframe keyframes, view presets, tracking, split
  screen, overlays, picture-in-picture, titles, gauges, transitions and
  screen-space effects (sharpen, vignette, grain) don't apply to a sphere and
  are left out (the dialog notes what is skipped when present). Flat video
  clips on the main track cannot be exported as 360° equirectangular.
- **Resolution and codec**: offers 2:1 presets (3840 × 1920, 5760 × 2880 and
  7680 × 3840), defaulting to the one closest to the source clips. Widths
  above 4096 px require **H.265 (HEVC)** because hardware H.264 encoders cap
  at 4096 px wide; 10-bit HEVC Main 10 works on the GPU path as in flat
  export.
- **360° metadata**: writes both **Spherical Video V1** (the `uuid`
  GSpherical XML box read by YouTube 360 and Google's spatial-media tools)
  and **Spherical Video V2** (`st3d` monoscopic and `sv3d`/`proj`/`equi`
  boxes) directly into the MP4 video track.

### What goes into the export

Everything you see and hear in playback: every clip on the video track with
its trims, speed, reframe keyframes, split screen, stabilization, colour and
privacy blur;
the overlays; and the sound of the clips and the audio tracks, with their
levels, fades and noise reduction. Muted tracks and clips stay silent, and
hidden overlay tracks are left out.

The export runs from the start of the first clip on the video track to the
end of the last one, unless you pick a part of the timeline to export first.
To pick one:

1. Click **Export range** (the brackets) on the toolbar above the timeline.
   The timeline's tracks get a coloured frame with a banner saying what to
   do.
2. Drag over the timeline's tracks from where the part should start to
   where it should end, or click a clip on the video track to take all of
   it. The ends snap to the playhead and the cuts; the ruler still moves the
   playhead, so you can put it where an end should go first. `Esc`, a
   right-click or **Export range** again stops without picking anything.
3. The part shows tinted over the timeline, with a handle at each end in
   the ruler. Drag a handle to move that end; hold `Shift` while dragging to
   stop it snapping. While an end moves, the picture shows the frame it's
   on: for the start, the first frame exported; for the end, the last.

**Export** at the top of the export dialog then says what will be exported:
**Whole timeline**, or **Part of the timeline** and how long it is. **From**
and **to** under it are where it starts and ends; type a time into either
to set the part exactly. `Tab` or a click into another field sets it, and
the picture shows that frame; `Enter` sets it and starts the export. The
arrows beside a time, or `Up` and `Down`, step it a second at a time and
set the part with each step; click into the minutes or the milliseconds
first to step those instead. The
**Exporting** summary and the file size follow. The **×** beside the part
goes back to the whole timeline, as does right-clicking a handle on the
timeline and choosing **Clear export range**.

The part stays on the timeline after the export, ready for the next one,
until you clear it or open another project. It's a stretch of the
timeline's time, like the playhead's position: editing clips before it
(deleting, trimming or moving one) doesn't move it along, so it then
covers whatever comes to lie there. When the timeline gets shorter than the
part, the part is cut back to the end, and dropped when nothing of it is
left.

The part comes out exactly as it does in the whole export: its frames,
the sound and the audio tracks under it, the overlays over it, and any
transition inside it or reaching into it.

The quality levels' bitrates depend on the resolution, frame rate and
codec. **Standard** is 40 Mbit/s for 1080p at 30 fps in H.264, about
120 Mbit/s at 4K; 60 fps gets about one and a half times as much, and
H.265 30 % less, because it needs fewer bits for the same picture. The
sound is AAC, stereo, at 48 kHz and 192 kbit/s; when nothing on the
timeline has sound, the file has no sound track at all.

Some graphics drivers can't keep an encoder to a bitrate: Intel's, when
the card's HuC firmware isn't loaded (see
[Getting started](getting-started.md#amd-and-intel)). orbis-reframe then
exports at a constant quality picked to match the chosen level: busy
footage comes out at about the bitrate shown, calmer footage smaller. The
finished message says so, with the quality value (QP) used, and the
diagnostics in **Help ▸ About orbis-reframe** list the encoder as
*constant QP only*.

### When the export won't start

| Message | What to do |
|---|---|
| *Exporting needs a hardware video encoder (NVIDIA NVENC, Vulkan video or VAAPI)* | Export uses the graphics card to encode. On NVIDIA, install `libnvidia-encode1` ([Getting started](getting-started.md), step 2). On AMD and Intel, install the VA-API driver ([Getting started](getting-started.md#amd-and-intel)) and check with `vainfo` that it lists encoding (`VAEntrypointEncSlice` or `VAEntrypointEncSliceLP`). **Show Details…** says why each encoder couldn't be used; if you report the problem, include it. |
| *The timeline can't be exported: these source files are missing.* | A clip's file isn't where the project expects it -- on the video track, an overlay or an audio track (the list says which). Put it back, find it with **Locate file…** in the **Media** tab (see [Where the clips are](#where-the-clips-are)), or remove its clips from the timeline, then export again. A missing file of a recording the camera split over several files goes back in the folder with the others instead, or trim or split the clip so the timeline leaves that part out. Clips on hidden or muted tracks, and muted audio clips, don't count: they aren't exported anyway. |
| *"…" has the privacy blur on, but it hasn't been scanned for plates yet* (or *only part of it has been scanned*) | Scan that clip in the **Privacy** tab, or turn its blur off. See [Privacy blur](privacy.md). |
| *The privacy blur may be out of date and needs checking or redoing.* | The stabilization was changed after the plates were found. **Continue anyway**, or check the blurs first. See [Privacy blur](privacy.md). |
| *The timeline is too short to export.* | The timeline is shorter than a tenth of a second. |

> **Look at the summary.** If it says *no keyframes — static forward view*,
> none of your clips has a reframe keyframe, and the whole video looks
> straight ahead from the camera. If only some clips have keyframes, the
> dialog lists the others under **Not reframed**, by number, name and
> where they start on the timeline. See [Reframing](reframing.md).

## Screenshots

The camera button in the player bar under the viewport, or
`Ctrl+Shift+P`, saves the frame at the playhead as a PNG picture, at the
project's resolution, with the same quality as the export: the viewport's
current view, with stabilization, colour, privacy blur and overlays.

The suggested file name is the project's name and the playhead's time, in
the project's `screenshots/` folder (in the project file's folder for a
project from before project folders, and in your Pictures folder for an
untitled one). As with the export, a file of the project's own can't be
chosen. The edit toolbar above the timeline says when the picture is saved.
