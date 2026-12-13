#pragma once

#include <QImage>
#include <QList>
#include <QObject>
#include <QString>

#include <orbis-core/audio/AudioMixer.h>      // orbiscore::MixClip (Request::mix)
#include <InsetCompositor.h>                  // exportpipe::InsetClipJob (Request::insets)
#include <orbis-core/metadata/Imu.h>          // orbiscore::ImuTrack (ClipJob::stabTrack)
#include <orbis-core/stab/GyroStabilizer.h>   // orbiscore::GyroStabilizer (ClipJob::stab)
#include <IStitchSource.h>                    // stitch::CaptureTiming
#include <orbis-core/stitch/LensColour.h>     // orbiscore::LensColour (ClipJob::lensColour)
#include <orbis-core/stitch/SeamCorrection.h> // orbiscore::SeamCorrection (ClipJob::seamCorrection)
#include <PaneLayout.h>                       // pane::Split (ClipJob::split)

#include <ReframeRenderer.h> // exportpipe::PaneView

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <cstdint>
#include <vector>

namespace stitch {
class NativeStitchSource;
}

// Runs a whole-timeline flat reframe export off the GUI thread. MainWindow
// creates one, moves it onto a worker QThread, connects the signals to a
// QProgressDialog, and invokes run() queued onto that thread.
//
// For each clip on the timeline it opens a stitch::NativeStitchSource, seeks to
// the clip's in-point and reads its trimmed range frame by frame (full-res
// equirect, in-process, no intermediate file), feeding each frame + its baked
// pose straight into exportpipe::FlattenWriter (CPU reproject + NVENC). Every
// clip goes through one open encoder so the output is a single continuous file.
// A 10-bit export (Request::tenBit) gets P010 from the fused GPU pass; clips
// without it are 8-bit content in the 10-bit file, and the finished message
// names them.
//
// Audio: if anything is on the audio tracks (Request::mix -- the video clips'
// own streams are linked clips there too), the output gets one AAC track.
// An orbiscore::AudioMixer sums them at the output timeline's frames, fed after
// every video frame up to that frame's end -- so the audio spans exactly the
// exported video and rounding never accumulates across clips -- and the
// whole mix is limited: the same code playback runs (AudioPlayer).
//
// Overlays (Request::insets): an exportpipe::InsetCompositor blends the
// insets showing at each output frame's timeline time into that frame, on
// the NV12 picture just before encoding (FlattenWriter's frame hook), so the
// GPU and CPU reprojection paths get the same overlay.
//
// The per-clip pose arrays are baked on the GUI side from each clip's
// ReframeTrack (that state lives on the GUI thread, in the Timeline) and handed
// in via Request, so this class never touches the edit model.
class ReframeExportController : public QObject {
    Q_OBJECT

public:
    explicit ReframeExportController(QObject *parent = nullptr);

    // The stitch's capture-time correction for a clip stabilized by `stab`:
    // every sensor row of both lenses brought to the instant the stab matrix
    // is computed for (the X5's rolling shutter, `stab->readoutSec()`).
    // Inactive when `stab` is null / not ready. Shared by playback
    // (MainWindow) and export.
    static stitch::CaptureTiming
    captureTimingFor(std::shared_ptr<const orbiscore::GyroStabilizer> stab);
    // A stabilizer from a clip's IMU track `imu` under `config`, with the
    // source's sync fine-tune `syncMs`. Null when it can't be built.
    static std::shared_ptr<const orbiscore::GyroStabilizer>
    buildStabilizer(const orbiscore::ImuTrack &imu, const orbiscore::StabConfig &config,
                    double syncMs);

    // How far waiting for a track has come, 0..1; returning false stops the
    // wait (camera::ReadProgress).
    using WaitProgress = std::function<bool(double fraction)>;
    // A clip file's IMU track, waited for on the calling thread: the
    // window's background read (TelemetryCache::trackWait), or the file read
    // there and then. Null when it has none, or `progress` stopped the wait.
    using TrackWait =
        std::function<std::shared_ptr<const orbiscore::ImuTrack>(const WaitProgress &progress)>;

    // One timeline clip's contribution to the export.
    struct ClipJob {
        // A flat video (ClipItem::flat): nothing is stitched; its span is
        // black frames that the insets (Request::insets, which carry the
        // clip itself as a full-frame layer) are drawn over.
        bool flat = false;
        QString clipPath;
        qint64 trimInMs = 0;
        qint64 trimOutMs = 0;
        // Playback speed (ClipItem::speed): the clip fills (trimOut - trimIn) /
        // speed of the output. Audio is time-stretched to match (pitch kept).
        double speed = 1.0;
        // The view at a source time (ms), sampled per
        // decoded frame at that frame's own timestamp; empty => static forward
        // view. Must be safe to call from the export thread (capture copies).
        std::function<void(qint64 sourceMs, view::Pose &pose)> poseAt;
        // The gyro de-rotation, evaluated per decoded frame at its own
        // timestamp (never at trimIn + i/fps: the first decoded frame is the
        // one at-or-after trimIn, and a frame of phase error undoes most of
        // the stick shake correction) and applied after the pose in the sphere
        // frame, like the viewport does. Null => no stabilization.
        std::shared_ptr<const orbiscore::GyroStabilizer> stab;
        // The stabilizer still to be built, when `stab` is null: from the
        // track `stabTrack` waits for, under `stabConfig` and the source's
        // sync fine-tune `stabSyncMs`. Reading a long take on a memory card
        // takes seconds, so it's built by the thread that renders
        // (buildStab()), never the GUI thread. Empty => `stab` as it is.
        TrackWait stabTrack;
        orbiscore::StabConfig stabConfig;
        double stabSyncMs = 0.0;
        // Build `stab` from `stabTrack`, if it's still to be built; `progress`
        // follows the wait for the track. False when it stopped the wait.
        bool buildStab(const WaitProgress &progress = {});
        // The Colour panel grade (its LUT and four adjustments), static for
        // the whole clip (no colour keyframing). Default => neutral.
        color::Grade colorGrade;
        // The clip's stitch settings (SourceStitch::lensGuard / stitchMethod /
        // lensCalibration) -- same geometry as the preview.
        stitch::PreviewStitchConfig::LensGuard lensGuard =
            stitch::PreviewStitchConfig::LensGuard::Premium;
        stitch::PreviewStitchConfig::Method stitchMethod = stitch::PreviewStitchConfig::Method::New;
        bool seamColourBlend = true;
        bool seamFlow = true;
        std::optional<stitch::LensCalibration> lensCalibration;
        // Measured seam fine-tune (lens-1 yaw/pitch/roll, deg) and lens colour.
        orbiscore::SeamCorrection seamCorrection;
        orbiscore::LensColour lensColour;
        // Privacy blur: the plate regions per source time, blurred in the
        // stitch (IStitchSource::SetBlurQuads); empty => none. Safe to call
        // from the export thread (captures its scan).
        stitch::BlurQuadsFn blur;
        // Split screen (ClipItem::split): the picture in panes,
        // pane::rects(split, the output size). Pane 0's view is poseAt's,
        // the others' panePoseAt(sourceMs, pane, pose) (prefilled with a
        // forward view; empty => forward). Single => one picture. Safe to
        // call from the export thread (captures copies).
        pane::Split split;
        std::function<void(qint64 sourceMs, int pane, view::Pose &pose)> panePoseAt;
    };

    struct Request {
        QString outPath;
        double fps = 30.0; // one output rate for the whole timeline
        int outWidth = 1920;
        int outHeight = 1080;
        bool h265 = true;
        // HEVC Main 10 (OutputSettings::tenBit); H.265 only.
        bool tenBit = false;
        // 360 equirectangular output (2:1) with Spherical Video V1 + V2
        // metadata: skips the virtual camera, split screen, overlays and
        // screen-space effects while preserving stitch, stabilization, colour
        // grading / LUTs, privacy blur, timeline edits and audio.
        bool equirect = false;
        qint64 bitrateKbps = 40000;
        // Equirect intermediate resolution (2:1). 0 => auto, per clip:
        // stitch::ExportStitchWidth (the full source sphere, >= 2*outWidth).
        int stitchWidth = 0;
        int stitchHeight = 0;
        QList<ClipJob> clips;
        // The extra audio tracks' clips, timeline frames at 48 kHz.
        std::vector<orbiscore::MixClip> mix;
        // The overlay tracks' clips, bottom-most first: composited into every
        // output frame at its timeline time.
        std::vector<exportpipe::InsetClipJob> insets;
        // The part of the timeline exported, ms on it: [fromMs, toMs), on
        // the output's frame grid; toMs <= 0 = to the end. The clips, mix and
        // insets stay the whole timeline's -- the window is cut from them, so
        // a part comes out frame for frame as in the whole export.
        qint64 fromMs = 0;
        qint64 toMs = 0;
    };

    // One still frame of `clip` at `sourceMs` (the first source frame at or
    // after it, same as playback's GetFrame), rendered the way run() renders
    // it: the fused GPU pass straight from the fisheyes (else a full-sphere
    // equirect + CPU reproject), the clip's stabilization / seam / grade, to
    // outW x outH through `pose` (clip.poseAt is ignored; a split clip's other panes as
    // clip.panePoseAt). RGB, no chroma subsampling -- for the
    // player bar's screenshot button. Blocks (opens its own stitch source);
    // run it off the GUI thread. Null image + `error` on failure.
    static QImage renderStill(const ClipJob &clip, qint64 sourceMs, const view::Pose &pose,
                              int outW, int outH, QString &error);

    // The depth-aware seam's analysis of [inMs, outMs] of `clip`
    // (stitch::AnalyseClipSeam), for the frames not analysed yet, so the
    // export and a still stitch them as playback does. False when `cancel`
    // stopped it; a failure is logged and the stitch measures as it goes.
    static bool analyseSeam(const ClipJob &clip, qint64 inMs, qint64 outMs,
                            const std::atomic<bool> *cancel,
                            const std::function<void(double)> &progress);

    // A split clip's panes on its stitch source for outW x outH reads
    // (NativeStitchSource::SetViewPanes); a no-op for one picture.
    static void applyPanes(stitch::NativeStitchSource &src, const ClipJob &clip, int outW,
                           int outH);
    // A split's gap colour as the renderers fill with it: R in the low
    // byte, opaque.
    static uint32_t fillRgba(const pane::Split &split);
    // The same for the CPU reproject: each pane's rectangle and view at
    // source time `ptsMs`, pane 0's `pose0`. Empty for one picture.
    static std::vector<exportpipe::PaneView> paneViews(const ClipJob &clip, int outW, int outH,
                                                       int64_t ptsMs, const view::Pose &pose0);

    // Blocks the calling thread for the whole export (invoke it queued onto the
    // worker thread). Emits progress along the way and finished() at the end.
    void run(const Request &request);

    // Ask a running export to stop at the next frame boundary. Safe to call
    // from any thread -- it just sets an atomic flag. run() then deletes the
    // partial output file and emits finished(false, QString(), outPath): an
    // empty error string on !ok means "cancelled by the user", not a failure.
    void cancel() { m_cancel.store(true, std::memory_order_relaxed); }

signals:
    // overallPct: 0..100 across the whole timeline. label: what's happening now
    // (e.g. "Stitching clip 2 of 3…"), ready to drop straight into the dialog.
    void progress(int overallPct, const QString &label);
    // `message`: on failure the error; on success a note for the user
    // (a 10-bit export that came out 8-bit), usually empty. `details`: on a
    // failure told in words (the video encoder stopped), the error itself.
    void finished(bool ok, const QString &message, const QString &outPath,
                  const QString &details = QString());

private:
    std::atomic<bool> m_cancel{false};
};
