#include "ReframeExportController.h"

#include <QFileInfo>
#include <QStringList>

#include "ReframeFlatten.h"  // exportpipe::FlattenWriter (system FFmpeg)
#include "ReframeRenderer.h" // exportpipe::RenderRectilinear
#include "../core/Log.h"

#include <ClipMetadata.h>     // camera::ReadClipImu
#include <ClipSeamAnalysis.h> // stitch::AnalyseClipSeam
#include <NativeStitchSource.h> // stitch::NativeStitchSource, stitch::Frame, stitch::PreviewStitchConfig
#include <VulkanHwDevice.h> // core::waitForGpuRoom
#include <ProbeClip.h>      // stitch::ProbeClip

#include <QFileInfo>

#include <algorithm>
#include <limits>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr int kAudioRate = 48000; // the X5's own rate -- no resampling in practice
constexpr int kAudioChannels = 2;

} // namespace

stitch::CaptureTiming
ReframeExportController::captureTimingFor(std::shared_ptr<const orbiscore::GyroStabilizer> stab)
{
    stitch::CaptureTiming t;
    if (!stab || !stab->ready())
        return t;
    t.readoutSec[0] = t.readoutSec[1] = stab->readoutSec();
    t.rotationAt = [stab](double tSec, double dtSec, float r[3]) {
        stab->bodyRotation(tSec, dtSec, r);
    };
    return t;
}

std::shared_ptr<const orbiscore::GyroStabilizer>
ReframeExportController::buildStabilizer(const orbiscore::ImuTrack &imu,
                                         const orbiscore::StabConfig &config, double syncMs)
{
    auto stab = std::make_shared<orbiscore::GyroStabilizer>();
    stab->build(imu, config, syncMs / 1000.0);
    return stab->ready() ? stab : nullptr;
}

bool ReframeExportController::ClipJob::buildStab(const WaitProgress &progress)
{
    if (stab || !stabTrack)
        return true;
    bool stopped = false;
    const WaitProgress follow = [&](double f) {
        stopped = progress && !progress(f);
        return !stopped;
    };
    const auto imu = stabTrack(follow);
    if (stopped)
        return false;
    stabTrack = nullptr;
    if (imu)
        stab = buildStabilizer(*imu, stabConfig, stabSyncMs);
    return true;
}

uint32_t ReframeExportController::fillRgba(const pane::Split &split)
{
    const uint32_t rgb = split.gapRgb;
    return ((rgb >> 16) & 0xFFu) | (rgb & 0xFF00u) | ((rgb & 0xFFu) << 16) | 0xFF000000u;
}

void ReframeExportController::applyPanes(stitch::NativeStitchSource &src, const ClipJob &c,
                                         int outW, int outH)
{
    std::vector<stitch::NativeStitchSource::ViewPane> panes;
    if (c.split.isSplit())
        for (const pane::Rect &r : pane::rects(c.split, outW, outH))
            panes.push_back({r.x, r.y, r.w, r.h});
    src.SetViewPanes(
        std::move(panes),
        [fn = c.panePoseAt](int64_t ptsMs, int i, view::Pose &pose) {
            if (fn)
                fn(ptsMs, i, pose);
        },
        fillRgba(c.split));
}

std::vector<exportpipe::PaneView> ReframeExportController::paneViews(const ClipJob &c, int outW,
                                                                     int outH, int64_t ptsMs,
                                                                     const view::Pose &pose0)
{
    std::vector<exportpipe::PaneView> views;
    if (!c.split.isSplit())
        return views;
    for (const pane::Rect &r : pane::rects(c.split, outW, outH)) {
        exportpipe::PaneView v;
        v.x = r.x;
        v.y = r.y;
        v.w = r.w;
        v.h = r.h;
        if (views.empty())
            v.pose = pose0;
        else if (c.panePoseAt)
            c.panePoseAt(ptsMs, static_cast<int>(views.size()), v.pose);
        views.push_back(v);
    }
    return views;
}

bool ReframeExportController::analyseSeam(const ClipJob &c, qint64 inMs, qint64 outMs,
                                          const std::atomic<bool> *cancel,
                                          const std::function<void(double)> &progress)
{
    if (c.stitchMethod != stitch::PreviewStitchConfig::Method::DepthSeam || c.flat)
        return true;
    const stitch::SeamAnalysisResult r = stitch::AnalyseClipSeam(
        {c.clipPath.toStdString(), c.lensGuard, c.seamCorrection, c.lensColour, c.lensCalibration},
        inMs, outMs, cancel, progress);
    if (!r.ok && !r.cancelled) // the stitch measures the seam as it goes instead
        core::log::Info("[seam analysis] %s: %s\n", qPrintable(c.clipPath), r.message.c_str());
    return !r.cancelled;
}

QImage ReframeExportController::renderStill(const ClipJob &c, qint64 sourceMs,
                                            const view::Pose &pose, int outW, int outH,
                                            QString &error)
{
    const core::GpuJobScope gpuJob;
    if (outW <= 0 || outH <= 0) {
        error = tr("Invalid output size.");
        return {};
    }
    if (c.flat) { // the picture is the caller's inset layer
        QImage black(outW, outH, QImage::Format_RGB888);
        black.fill(Qt::black);
        return black;
    }
    stitch::ClipProbe probe;
    std::string perr;
    if (!stitch::ProbeClip(c.clipPath.toStdString(), probe, perr))
        probe = stitch::ClipProbe{};
    stitch::PreviewStitchConfig sc;
    sc.width = stitch::ExportStitchWidth(probe.width, outW) & ~1;
    sc.height = (sc.width / 2) & ~1;
    sc.lensGuard = c.lensGuard;
    sc.lensCalibration = c.lensCalibration;
    sc.method = c.stitchMethod;
    sc.seamColourBlend = c.seamColourBlend;
    sc.seamFlow = c.seamFlow;
    analyseSeam(c, sourceMs, sourceMs, nullptr, {});

    stitch::NativeStitchSource src;
    if (!src.Open(c.clipPath.toStdString(), sc) || !src.SeekTo(sourceMs)) {
        error = QString::fromStdString(src.GetLastError());
        return {};
    }
    src.SetCaptureTiming(captureTimingFor(c.stab));
    src.SetSeamCorrection(c.seamCorrection);
    src.SetLensColour(c.lensColour);
    if (c.blur && !src.SetBlurQuads(c.blur)) {
        error = tr("This stitch can't apply the privacy blur.");
        return {};
    }
    applyPanes(src, c, outW, outH);

    // Stab at the decoded frame's own exact time, as the export does.
    auto stabAt = [&c](int64_t ptsUs, float stab[9]) {
        if (c.stab) {
            float m[3][3];
            c.stab->correctionMatrix(ptsUs * 1e-6, m);
            std::copy(&m[0][0], &m[0][0] + 9, stab);
        }
    };

    // The fused GPU pass (straight from the fisheyes, one resample)
    // when there is one -- needs outW % 4 == 0, as every preset is.
    if (src.GpuViewAvailable() && outW % 4 == 0 && outH % 2 == 0) {
        const stitch::Frame f = src.ReadViewFrame(
            outW, outH,
            [&](const orbiscore::FramePts &pts, view::Pose &p, float stab[9]) {
                p = pose;
                stabAt(pts.us, stab);
            },
            &c.colorGrade);
        if (f.rgba.empty()) {
            error = src.GetLastError().empty() ? tr("No frame at the playhead.")
                                               : QString::fromStdString(src.GetLastError());
            return {};
        }
        const QImage view(f.rgba.data(), outW, outH, outW * 4, QImage::Format_RGBA8888);
        return view.convertToFormat(QImage::Format_RGB888); // deep copy; alpha is 255
    }

    // Else: the equirect, reprojected on the CPU.
    const stitch::Frame eq = src.ReadFrame();
    if (eq.rgba.empty()) {
        error = src.GetLastError().empty() ? tr("No frame at the playhead.")
                                           : QString::fromStdString(src.GetLastError());
        return {};
    }

    exportpipe::ReframeView view;
    view.pose = pose;
    view.aspect = static_cast<float>(outW) / outH;
    stabAt(eq.timestamp_us, view.stab);
    view.colorGrade = c.colorGrade;

    QImage img(outW, outH, QImage::Format_RGBA8888);
    const std::vector<exportpipe::PaneView> panes = paneViews(c, outW, outH, eq.timestamp_ms, pose);
    if (panes.empty())
        exportpipe::RenderRectilinear(eq.rgba.data(), eq.width, eq.height, img.bits(), outW, outH,
                                      view);
    else
        exportpipe::RenderRectilinearPanes(eq.rgba.data(), eq.width, eq.height, img.bits(), outW,
                                           outH, panes, fillRgba(c.split), view);
    return img.convertToFormat(QImage::Format_RGB888); // opaque: alpha is always 255
}

ReframeExportController::ReframeExportController(QObject *parent)
    : QObject(parent)
{
}

void ReframeExportController::run(const Request &req)
{
    const core::GpuJobScope gpuJob;
    m_cancel.store(false, std::memory_order_relaxed);

    if (req.clips.isEmpty()) {
        emit finished(false, tr("The timeline is empty."), req.outPath);
        return;
    }

    // Which output frames each clip fills: those whose timeline time
    // (llround(k * outFrameMs), as the overlays and transitions are drawn
    // at) falls in its span on the timeline. So the cut lands on the same
    // frame for the main track as for a transition's layers over it -- a
    // frame apart, one clip would show at full strength in the middle of a
    // crossfade -- and it doesn't drift by rounding each clip's length on
    // its own. Also each clip's weight for the one progress bar.
    const double outFrameMs = 1000.0 / req.fps;
    const auto frameAtOrAfter = [outFrameMs](int64_t ms) {
        int64_t k = std::max<int64_t>(0, static_cast<int64_t>(std::ceil(ms / outFrameMs)));
        while (k > 0 && std::llround((k - 1) * outFrameMs) >= ms)
            --k;
        while (std::llround(k * outFrameMs) < ms)
            ++k;
        return k;
    };
    const int n = req.clips.size();
    std::vector<int64_t> frames(n), firstFrame(n), clipStartMs(n);
    int64_t totalFrames = 0;
    int64_t startMs = 0;
    for (int i = 0; i < n; ++i) {
        const ClipJob &c = req.clips[i];
        // Its span on the timeline, at its speed (ClipItem::timelineDurationMs).
        const int64_t endMs = startMs + std::llround((c.trimOutMs - c.trimInMs) / c.speed);
        clipStartMs[i] = startMs;
        firstFrame[i] = frameAtOrAfter(startMs);
        frames[i] = std::max<int64_t>(0, frameAtOrAfter(endMs) - firstFrame[i]);
        startMs = endMs;
    }
    // The window (Request::fromMs / toMs) on the timeline's frames: output
    // frame k is timeline frame k0 + k. Each clip writes its frames
    // [skip, limit) of the ones it fills; one outside the window none.
    const int64_t k0 = req.fromMs > 0 ? frameAtOrAfter(req.fromMs) : 0;
    const int64_t kEnd =
        req.toMs > 0 ? frameAtOrAfter(req.toMs) : std::numeric_limits<int64_t>::max();
    std::vector<int64_t> skip(n), limit(n);
    for (int i = 0; i < n; ++i) {
        skip[i] = std::clamp<int64_t>(k0 - firstFrame[i], 0, frames[i]);
        limit[i] = std::clamp<int64_t>(kEnd - firstFrame[i], skip[i], frames[i]);
        totalFrames += limit[i] - skip[i];
    }
    if (req.fromMs > 0 || req.toMs > 0) {
        if (totalFrames <= 0) {
            emit finished(false, tr("Nothing of the timeline is in the part to export."),
                          req.outPath);
            return;
        }
    }
    if (totalFrames <= 0)
        totalFrames = 1;

    auto emitPct = [&](double pct, const QString &label) {
        emit progress(std::clamp(static_cast<int>(std::lround(pct)), 0, 100), label);
    };

    exportpipe::FlattenConfig cfg;
    cfg.out_path = req.outPath.toStdString();
    cfg.out_w = req.outWidth;
    cfg.out_h = req.outHeight;
    cfg.fps = req.fps;
    cfg.h265 = req.h265;
    cfg.ten_bit = req.tenBit;
    cfg.spherical = req.equirect;
    cfg.bitrate_kbps = req.bitrateKbps;
    // An audio track only if there's something on the audio tracks.
    const bool withAudio = !req.mix.empty();
    orbiscore::AudioMixer mixer(kAudioRate, kAudioChannels);
    mixer.setClips(req.mix);
    if (withAudio) {
        cfg.audio_sample_rate = kAudioRate;
        cfg.audio_channels = kAudioChannels;
    }

    std::string err;

    // Held by pointer so a failed or cancelled export can destroy it -- which
    // closes the half-written output file and removes it -- before it says
    // it's finished.
    auto writer = std::make_unique<exportpipe::FlattenWriter>();
    int64_t outFrames = 0; // video frames sent to the encoder (the one being encoded included)
    // The hardware encoder failing is said in words -- its own errors
    // ("Function not implemented") don't point at the usual cause -- with
    // them as the details.
    auto failed = [&](const QString &e) {
        if (m_cancel.load(std::memory_order_relaxed)) {
            // Whatever gave up after Cancel was pressed (an overlay's layer
            // stops waiting for its clip's motion data then) ends the
            // export as cancelled, not failed.
            writer.reset(); // closes the file and removes it
            emit finished(false, QString(), req.outPath);
            return;
        }
        const bool encoderFailed = writer->encoderFailed();
        writer.reset();
        if (!encoderFailed) {
            emit finished(false, e, req.outPath);
            return;
        }
        const QString why =
            outFrames > 0
                ? tr("The graphics card's video encoder stopped at frame %1 of %2, most "
                     "often because the graphics memory is full.")
                      .arg(outFrames)
                      .arg(totalFrames)
                : tr("The graphics card's video encoder couldn't start, most often because the "
                     "graphics memory is full.");
        emit finished(false,
                      why + QLatin1Char(' ') +
                          tr("Close other programs that use the graphics card (another "
                             "orbis-reframe, games, a web browser) and export again."),
                      req.outPath, e);
    };
    // Playback and the background measurements were asked to make room
    // (MainWindow::makeGpuRoomForJob): give them a moment to let go before
    // the encoder and the first clip take it.
    core::waitForGpuRoom(3000, &m_cancel);
    if (!writer->open(cfg, err)) {
        failed(QString::fromStdString(err));
        return;
    }
    // Overlays: output frame k is timeline time k / fps (the audio mix's
    // clock too). Skipped in 360 equirectangular mode where 2D overlays would
    // be distorted on the sphere.
    auto insets = std::make_shared<exportpipe::InsetCompositor>(
        req.equirect ? std::vector<exportpipe::InsetClipJob>{} : req.insets, req.outWidth,
        req.outHeight, req.fps);
    insets->setCancel(&m_cancel);
    if (!insets->empty())
        writer->setFrameHook([insets, fps = req.fps, k0](int64_t k, uint8_t *y, int ys, uint8_t *uv,
                                                         int uvs, bool p010, std::string &e) {
            return insets->composite(exportpipe::TimelineTime::ofFrame(k0 + k, fps), y, ys, uv, uvs,
                                     e, p010);
        });
    // Said in the "Export complete" message: a 10-bit export that is 8-bit
    // after all, or has 360 clips that only got 8 bits (no fused GPU pass).
    QString note;
    if (cfg.ten_bit && !writer->tenBit())
        note = tr("Exported as 8-bit: the video encoder couldn't encode 10-bit HEVC (%1).")
                   .arg(QString::fromStdString(writer->tenBitFallback()));
    QStringList eightBitClips;
    // ...and clips that went through the CPU because the GPU part didn't
    // start: the picture is the same, but the export took much longer.
    QStringList cpuClips;
    QStringList codecClips; // decoded on the CPU: the card can't decode their codec

    bool cancelled = false;
    int64_t framesBefore = 0;
    std::vector<float> pcm;
    std::vector<uint8_t> black; // a flat clip's frames, NV12 (BT.709 limited range)
    // The audio mix's timeline sample at the window's start.
    const int64_t audioFrom = std::llround(k0 * kAudioRate / req.fps);
    // The progress counts the clips rendered (those the window takes
    // something of); an error names the clip by its place on the timeline.
    const auto inWindow = [&](int i) { return frames[i] == 0 || limit[i] > skip[i]; };
    int rendered = 0;
    for (int i = 0; i < n; ++i)
        rendered += inWindow(i);
    int ordinal = 0;
    for (int i = 0; i < n && !cancelled; ++i) {
        if (!inWindow(i))
            continue; // outside the window
        ++ordinal;
        const int64_t count = limit[i] - skip[i];
        const double base = framesBefore * 100.0 / totalFrames;
        const double span = count * 100.0 / totalFrames;
        // A stabilizer still to be built (ClipJob::stabTrack) is built now:
        // waiting for its track is this clip's first progress, the bar held
        // where the clip starts and the label saying how far the read is.
        // Cancelling stops the wait at once.
        ClipJob c = req.clips[i];
        if (c.stabTrack) {
            const QString readLabel =
                tr("Reading motion data, clip %1 of %2…").arg(ordinal).arg(rendered);
            emitPct(base, readLabel);
            long shown = -1;
            const bool built = c.buildStab([&](double f) {
                if (m_cancel.load(std::memory_order_relaxed))
                    return false;
                const long pct = std::lround(f * 100.0);
                if (pct != shown) {
                    shown = pct;
                    emitPct(base, tr("%1 %2 %").arg(readLabel).arg(pct));
                }
                return true;
            });
            if (!built) {
                cancelled = true;
                break;
            }
        }
        const QString label = tr("Rendering clip %1 of %2…").arg(ordinal).arg(rendered);
        // Per-clip failures name the clip so a mid-export error is traceable
        // back to the timeline.
        auto failClip = [&](const QString &e) {
            failed(tr("Clip %1 of %2 (%3): %4")
                       .arg(i + 1)
                       .arg(n)
                       .arg(QFileInfo(c.clipPath).fileName(), e));
        };

        auto feedAudio = [&]() -> bool {
            if (!withAudio)
                return true;
            // Audio up to the end of output frame `outFrames` on the timeline.
            const int64_t target =
                std::llround((k0 + outFrames) * kAudioRate / req.fps) - audioFrom;
            const int64_t need = target - writer->audioFramesWritten();
            if (need <= 0)
                return true;
            pcm.assign(static_cast<size_t>(need) * kAudioChannels, 0.0f);
            mixer.mixInto(pcm.data(), audioFrom + writer->audioFramesWritten(),
                          need); // the audio tracks
            orbiscore::AudioMixer::limit(pcm.data(), need * kAudioChannels);
            return writer->addAudio(pcm.data(), need, err);
        };

        if (c.flat) {
            // Black frames for its span; the frame hook draws the clip (one of
            // the insets) over each at its timeline time.
            black.resize(size_t(req.outWidth) * req.outHeight * 3 / 2);
            std::fill(black.begin(), black.begin() + size_t(req.outWidth) * req.outHeight, 16);
            std::fill(black.begin() + size_t(req.outWidth) * req.outHeight, black.end(), 128);
            for (int64_t k = skip[i]; k < limit[i]; ++k) {
                if (m_cancel.load(std::memory_order_relaxed)) {
                    cancelled = true;
                    break;
                }
                ++outFrames;
                if (!writer->addNv12Frame(black.data(), req.outWidth, req.outHeight, err) ||
                    !feedAudio()) {
                    failClip(QString::fromStdString(err));
                    return;
                }
                emitPct(base + span * static_cast<double>(k + 1 - skip[i]) / count, label);
            }
            framesBefore += count;
            continue;
        }

        // Equirect intermediate size, 2:1: per clip, the full source sphere (and
        // at least 2x the output width), so the export keeps all the detail
        // the camera recorded (stitch::ExportStitchWidth).
        stitch::ClipProbe probe;
        std::string perr;
        if (!stitch::ProbeClip(c.clipPath.toStdString(), probe, perr))
            probe = stitch::ClipProbe{};
        int eqW = req.stitchWidth;
        if (eqW <= 0)
            eqW =
                req.equirect ? req.outWidth : stitch::ExportStitchWidth(probe.width, req.outWidth);
        // Conform: output frame k of this clip shows the source frame whose
        // time window [pts - half, pts + half) holds the source time of its
        // timeline time. A faster source (or speed > 1) drops frames, a
        // slower one (or slow motion) repeats them. Both times exact, not
        // rounded to the ms: where the output frames fall about half a
        // source frame from the source's (a trim between two frames), the
        // rounding would tip each frame to one side or the other, and a
        // source at the output's rate would stutter, repeating and dropping
        // frames, instead of showing each once.
        const double srcHalfMs = 500.0 / probe.fps;
        auto targetSrcUs = [&](int64_t k) {
            const double ms = (firstFrame[i] + k) * outFrameMs;
            return (c.trimInMs + (ms - clipStartMs[i]) * c.speed) * 1000.0;
        };
        eqW &= ~1;
        stitch::PreviewStitchConfig sc;
        sc.width = eqW;
        sc.height = (req.stitchHeight > 0 ? req.stitchHeight : eqW / 2) & ~1;
        sc.lensGuard = c.lensGuard;
        sc.lensCalibration = c.lensCalibration;
        sc.method = c.stitchMethod;
        sc.seamColourBlend = c.seamColourBlend;
        sc.seamFlow = c.seamFlow;

        // Where reading starts: the in-point, or in a window that starts
        // inside the clip, half a source frame before its first frame's
        // source time (the seek lands at or after it; frames before that
        // frame's are dropped, as any the output doesn't take).
        const bool part = skip[i] > 0 || limit[i] < frames[i];
        const qint64 readFromMs =
            skip[i] > 0
                ? std::max<qint64>(c.trimInMs,
                                   qint64(std::floor(targetSrcUs(skip[i]) / 1000.0 - srcHalfMs)))
                : c.trimInMs;
        const qint64 readToMs =
            limit[i] < frames[i]
                ? std::min<qint64>(
                      c.trimOutMs,
                      qint64(std::ceil(targetSrcUs(limit[i] - 1) / 1000.0 + srcHalfMs)))
                : c.trimOutMs;

        // The clip's seam as playback has it: its analysis, made here for the
        // frames that haven't been analysed yet.
        const QString seamLabel =
            tr("Analysing the seam, clip %1 of %2…").arg(ordinal).arg(rendered);
        if (!analyseSeam(c, part ? readFromMs : c.trimInMs, part ? readToMs : c.trimOutMs,
                         &m_cancel, [&](double) { emitPct(base, seamLabel); })) {
            cancelled = true;
            break;
        }

        // The last clip's memory going back takes a moment too. Short of
        // room after that the clip decodes on the processor, and says so.
        core::waitForGpuRoom(3000, &m_cancel);
        auto src = std::make_unique<stitch::NativeStitchSource>();
        if (!src->Open(c.clipPath.toStdString(), sc) || !src->SeekTo(readFromMs)) {
            failClip(QString::fromStdString(src->GetLastError()));
            return;
        }
        src->SetCaptureTiming(captureTimingFor(c.stab));
        src->SetSeamCorrection(c.seamCorrection);
        src->SetLensColour(c.lensColour);
        src->SetFlatTenBit(writer->tenBit());
        if (!req.equirect)
            applyPanes(*src, c, req.outWidth, req.outHeight);
        if (c.blur && !src->SetBlurQuads(c.blur)) {
            failClip(tr("This stitch can't apply the privacy blur."));
            return;
        }
        // Into a 10-bit file, a clip whose frames come as 8-bit (the CPU
        // path, or the GPU equirect) is named in the note; checked on its
        // first frame.
        bool depthChecked = !writer->tenBit();
        auto checkDepth = [&](bool p010) {
            if (depthChecked)
                return;
            depthChecked = true;
            if (!p010)
                eightBitClips << QFileInfo(c.clipPath).fileName();
        };

        // GPU reproject straight to NV12 / P010 -> the encoder when the
        // all-GPU stitch path is active (no CPU equirect->rectilinear pass,
        // no RGBA->YUV swscale).
        // Needs outW % 4 == 0 and outH % 2 == 0.
        const bool gpuDirect =
            (req.equirect ? src->GpuViewAvailable() : src->GpuReframeAvailable()) &&
            (req.outWidth % 4) == 0 && (req.outHeight % 2) == 0;

        // Pose + stab for a decoded frame, at that frame's source time (the
        // stab at the exact time).
        auto stabAt = [&c](const orbiscore::FramePts &pts, float stab[9]) {
            if (c.stab) {
                float m[3][3];
                c.stab->correctionMatrix(pts.sec(), m);
                std::copy(&m[0][0], &m[0][0] + 9, stab);
            }
        };
        auto poseAt = [&c, &stabAt](const orbiscore::FramePts &pts, view::Pose &pose,
                                    float stab[9]) {
            if (c.poseAt)
                c.poseAt(pts.ms, pose);
            stabAt(pts, stab);
        };

        int64_t written = skip[i]; // of the clip's frames, those before the window included
        // The grade with the film grain's frame: the timeline frame the
        // next picture is written at first. A picture repeated (a slower
        // source, slow motion) keeps its grain. In equirect mode keep colour
        // adjustments, conversion LUT and look LUT only (no screen-space
        // vignette / grain / sharpen).
        color::Grade grade = c.colorGrade;
        if (req.equirect) {
            grade.effects = fx::Render{};
            grade.setLook(grade.look, grade.lookMix);
        }
        auto gradeNext = [&]() -> const color::Grade * {
            if (!req.equirect)
                grade.effects.setFrame(uint32_t(firstFrame[i] + written));
            return &grade;
        };
        // How many of this clip's next output frames the source frame at
        // `ptsUs` stands for (0 = dropped).
        auto repeatsFor = [&](int64_t ptsUs) {
            const double untilUs = double(ptsUs) + srcHalfMs * 1000.0;
            int64_t n = 0;
            while (written + n < limit[i] && targetSrcUs(written + n) < untilUs)
                ++n;
            return n;
        };
        // The last picture read, and writing it `reps` times. Kept so that the
        // end of the clip can be held (below).
        stitch::FlatFrame lastFlat;
        stitch::Frame lastEq;
        int64_t lastPtsUs = -1;
        view::Pose lastPose;
        float lastStab[9];
        std::vector<exportpipe::PaneView> lastPanes;
        bool lastPosed = false; // lastPose / lastStab / lastPanes are lastEq's
        auto putLast = [&](int64_t reps) {
            if (!gpuDirect && !lastPosed && reps > 0) {
                checkDepth(false);
                static constexpr float kIdentity[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
                std::copy(std::begin(kIdentity), std::end(kIdentity), lastStab);
                lastPose = view::Pose{};
                if (req.equirect) {
                    stabAt({lastEq.timestamp_ms, lastEq.timestamp_us}, lastStab);
                } else {
                    poseAt({lastEq.timestamp_ms, lastEq.timestamp_us}, lastPose, lastStab);
                    lastPanes =
                        paneViews(c, req.outWidth, req.outHeight, lastEq.timestamp_ms, lastPose);
                }
                lastPosed = true;
            }
            for (int64_t r = 0; r < reps; ++r) {
                ++outFrames;
                bool added;
                if (gpuDirect)
                    added = lastFlat.p010
                                ? writer->addP010Frame(lastFlat.data.data(), lastFlat.width,
                                                       lastFlat.height, err)
                                : writer->addNv12Frame(lastFlat.data.data(), lastFlat.width,
                                                       lastFlat.height, err);
                else if (req.equirect)
                    added = writer->addSphericalEquirectFrame(
                        lastEq.rgba.data(), lastEq.width, lastEq.height,
                        c.stab ? lastStab : nullptr, gradeNext(), err);
                else
                    added = lastPanes.empty() ? writer->addEquirectFrame(
                                                    lastEq.rgba.data(), lastEq.width, lastEq.height,
                                                    c.poseAt ? &lastPose : nullptr,
                                                    c.stab ? lastStab : nullptr, gradeNext(), err)
                                              : writer->addEquirectPanes(
                                                    lastEq.rgba.data(), lastEq.width, lastEq.height,
                                                    lastPanes, fillRgba(c.split),
                                                    c.stab ? lastStab : nullptr, gradeNext(), err);
                if (!added || !feedAudio()) {
                    failClip(QString::fromStdString(err));
                    return false;
                }
            }
            written += reps;
            return true;
        };
        while (written < limit[i]) {
            if (m_cancel.load(std::memory_order_relaxed)) {
                cancelled = true;
                break;
            }

            if (gpuDirect) {
                stitch::FlatFrame ff =
                    req.equirect
                        ? src->ReadEquirectFrame(req.outWidth, req.outHeight, stabAt, gradeNext())
                        : src->ReadFlatFrame(req.outWidth, req.outHeight, poseAt, gradeNext());
                if (ff.data.empty()) { // clean end-of-clip, or error
                    const std::string &e = src->GetLastError();
                    if (!e.empty()) {
                        failClip(QString::fromStdString(e));
                        return;
                    }
                    break;
                }
                if (ff.timestamp_ms + srcHalfMs < readFromMs)
                    continue; // straggler ahead of the in-point
                checkDepth(ff.p010);
                lastFlat = std::move(ff);
                lastPtsUs = lastFlat.timestamp_us;
            } else {
                stitch::Frame eq = src->ReadFrame();
                if (eq.rgba.empty()) { // clean end-of-clip, or error
                    const std::string &e = src->GetLastError();
                    if (!e.empty()) {
                        failClip(QString::fromStdString(e));
                        return;
                    }
                    break;
                }
                // NativeStitchSource::SeekTo already lands at-or-after trimInMs;
                // drop any straggler still ahead of the in-point just in case.
                if (eq.timestamp_ms + srcHalfMs < readFromMs)
                    continue;
                lastEq = std::move(eq);
                lastPtsUs = lastEq.timestamp_us;
                lastPosed =
                    false; // posed only when written: a dropped frame skips the CPU reproject
            }
            if (!putLast(repeatsFor(lastPtsUs)))
                return;
            if (count > 0)
                emitPct(base + span * static_cast<double>(written - skip[i]) / count, label);
        }
        // The file ended before the clip's span on the timeline did. Every
        // later picture, overlay and sound is placed by the frames written,
        // so the span is filled or the export fails -- never cut short.
        // Filled when the frames missing fall within the last picture's own
        // time (up to the next source frame, plus an output frame for the
        // ms-rounded trim): a cadence the conform's nearest-frame rule rounds
        // a frame short at the end (a 29.97 fps file into 30 fps).
        // With a window, its end in the clip: a window ending inside the
        // clip stops the reading there, which isn't the file ending.
        if (!cancelled && written < limit[i]) {
            const double srcFrameUs = 1e6 / (probe.fps > 0 ? probe.fps : req.fps);
            const double holdUntilUs = lastPtsUs + srcFrameUs + outFrameMs * c.speed * 1000.0;
            const int64_t missing = limit[i] - written;
            if (lastPtsUs < 0 || targetSrcUs(limit[i] - 1) >= holdUntilUs) {
                failClip(tr("the file ended %1 frames before the clip's end on the timeline "
                            "(%2 of %3 frames). Was it replaced by a shorter file? Trim the "
                            "clip's end to where the file ends.")
                             .arg(frames[i] - written)
                             .arg(written)
                             .arg(frames[i]));
                return;
            }
            core::log::Info("[export] %s: the last picture held for %lld frame(s) to the "
                            "clip's end\n",
                            qPrintable(c.clipPath), static_cast<long long>(missing));
            if (!putLast(missing))
                return;
            emitPct(base + span, label);
        }
        // After the frames: the GPU stitch can also give up part-way.
        const stitch::GpuFallback fb = src->GetGpuFallback();
        if (!fb.codec.empty())
            codecClips << tr("%1 (%2)").arg(QFileInfo(c.clipPath).fileName(),
                                            QString::fromStdString(fb.codec));
        if (fb.stitch || (fb.decode && fb.codec.empty()))
            cpuClips << QFileInfo(c.clipPath).fileName();
        framesBefore += count;
    }

    if (cancelled) {
        writer.reset(); // closes the file and removes it
        // Empty error string on !ok is the "cancelled by the user" signal.
        emit finished(false, QString(), req.outPath);
        return;
    }

    const int64_t total = writer->finish(err);
    if (total < 0) {
        failed(QString::fromStdString(err));
        return;
    }
    emitPct(100, tr("Done"));
    eightBitClips.removeDuplicates(); // a file used twice on the timeline
    if (!eightBitClips.isEmpty())
        note = tr("These clips were exported with 8-bit precision inside the 10-bit file "
                  "(the GPU stitch isn't available for them): %1")
                   .arg(eightBitClips.join(QStringLiteral(", ")));
    cpuClips.removeDuplicates();
    if (!cpuClips.isEmpty()) {
        if (!note.isEmpty())
            note += QStringLiteral("\n\n");
        note += tr("The graphics card couldn't decode or stitch these clips, most often because "
                   "its memory was full, so they were done on the processor, more slowly: %1")
                    .arg(cpuClips.join(QStringLiteral(", ")));
    }
    codecClips.removeDuplicates();
    if (!codecClips.isEmpty()) {
        if (!note.isEmpty())
            note += QStringLiteral("\n\n");
        note += tr("The graphics card can't decode these clips' video format, so they were "
                   "decoded on the processor, more slowly: %1")
                    .arg(codecClips.join(QStringLiteral(", ")));
    }
    // An encoder that can't hold a bitrate: the file's size isn't the one
    // the Export dialog estimated.
    if (writer->constantQp() >= 0) {
        if (!note.isEmpty())
            note += QStringLiteral("\n\n");
        note += tr("Exported at constant quality (QP %1): the graphics card's driver offers no "
                   "bitrate control, so the file is as large as the picture needs rather than "
                   "the chosen bitrate. On Intel graphics, bitrate control needs the HuC "
                   "firmware: see Getting started in the user manual.")
                    .arg(writer->constantQp());
    }
    emit finished(true, note, req.outPath);
}
