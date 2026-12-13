// MainWindow's export and screenshot: the flat-video export dialog, per-clip
// export jobs, source-presence checks, and still capture through the same
// path the export uses. Declarations stay in MainWindow.h.

#include "MainWindow.h"

#include <QFileInfo>
#include <QMessageBox>
#include <QMetaObject>
#include <QPushButton>

#include <algorithm>
#include <array>
#include <cmath>

#include "EditToolbar.h"
#include "ExportOptionsDialog.h"
#include "ExportRunner.h"
#include "PlaybackController.h"
#include "PlayerBar.h"
#include "ReframeExportController.h"
#include "RenderJobs.h"
#include "SystemCheck.h"
#include "TimelineWidget.h"
#include "panels/AudioPanel.h" // noiseModeName
#include "panels/ReframePanel.h"
#include "../core/ClipItem.h"
#include "../core/Project.h"
#include "../core/Timeline.h"
#include "../render/EquirectViewportWindow.h"
#include <orbis-core/audio/NoiseFilter.h> // orbiscore::voiceModesReady

void MainWindow::exportFlatVideo() { exportVideo(false); }

void MainWindow::exportEquirectVideo() { exportVideo(true); }

void MainWindow::exportVideo(bool initialEquirect)
{
    if (m_exports->exporting())
        return;
    const int nclips = m_timeline->count();
    if (nclips == 0)
        return;
    const QString initialTitle =
        initialEquirect ? tr("Export 360° equirectangular") : tr("Export flat video");
    // Checked first: without a hardware encoder the export would only fail
    // once FFmpeg opens the encoder, with its own error text.
    if (!syscheck::hwEncoderAvailable()) {
        QMessageBox box(QMessageBox::Warning, initialTitle, syscheck::hwEncoderMissingText(),
                        QMessageBox::Ok, this);
        // What each encoder lacks, for a bug report.
        box.setDetailedText(syscheck::hwEncoderReport());
        box.exec();
        return;
    }
    // Every source looked for on the disk now (the marks follow), not as last
    // checked: a missing main clip would only fail partway through, a
    // missing overlay or sound clip would be left out without a word. Either
    // way the user sorts it out first.
    recheckMissingMedia();
    if (!checkSourcesPresent(renderjobs::missingSourceLines(
            *m_timeline, renderjobs::MissingFor::Export, m_project->mediaPool())))
        return;

    if (exportPart(*m_timeline, 0, 0).scope.rangeMs < 100) {
        QMessageBox::warning(this, initialTitle, tr("The timeline is too short to export."));
        return;
    }

    // What to export is the part selected on the timeline (none: the whole
    // timeline), picked there before; the dialog shows it, and its × and
    // From / To change it while it's open.
    ExportOptionsDialog opts(currentExportPart().scope, exportFps(), m_project->output(), this,
                             initialEquirect);
    connect(&opts, &ExportOptionsDialog::wholeTimelineRequested, m_timelineWidget,
            &TimelineWidget::clearExportRange);
    // From / To typed in: the part on the timeline, and the end changed
    // shown in the viewport (the end's last frame for To). The whole span
    // is the whole timeline; a part shorter than the least is ignored (the
    // fields go back to the part as it is).
    connect(&opts, &ExportOptionsDialog::rangeEdited, this, [this, &opts](qint64 from, qint64 to) {
        if (to - from < TimelineWidget::kMinRangeMs) {
            opts.setScope(currentExportPart().scope);
            return;
        }
        const ExportPart was = currentExportPart();
        if (from <= 0 && to >= was.scope.totalMs)
            m_timelineWidget->clearExportRange();
        else
            m_timelineWidget->setExportRange(from, to);
        const qint64 wasFrom = was.scope.whole ? 0 : was.fromMs;
        emit m_timelineWidget->seekRequested(from != wasFrom ? from : std::max(from, to - 1));
    });
    const QMetaObject::Connection follow =
        connect(m_timelineWidget, &TimelineWidget::exportRangeChanged, &opts,
                [this, &opts] { opts.setScope(currentExportPart().scope); });
    const int answer = opts.exec();
    disconnect(follow);
    if (answer != QDialog::Accepted)
        return;
    opts.rememberQuality();

    const ExportPart part = currentExportPart();
    if (part.first < 0)
        return;
    const bool equirect = opts.equirect();
    const QString exportTitle =
        equirect ? tr("Export 360° equirectangular") : tr("Export flat video");
    if (equirect && part.scope.hasFlatClips) {
        QMessageBox::warning(
            this, exportTitle,
            tr("Flat video clips on the main track cannot be exported as 360° equirectangular."));
        return;
    }
    const double fps = exportFps();

    // A clip with the privacy blur on is only exported once all of it that
    // shows has been scanned for plates: its trimmed range, and the footage
    // past it that a transition plays. Asked: the clips the part takes
    // something of, and a clip beside it only for the footage a transition
    // reaching into the part plays of it (past its trim).
    struct Shown {
        const ClipItem *clip;
        qint64 fromMs, toMs;
    };
    QVector<Shown> shown;
    for (int i = part.first; i <= part.last; ++i) {
        const ClipItem &c = m_timeline->clipAt(i);
        qint64 from = c.trimInMs, to = c.trimOutMs;
        if (!equirect)
            m_timeline->shownSourceRange(c.id, from, to);
        shown.push_back({&c, from, to});
    }
    if (!equirect && !part.scope.whole) {
        // The transition at a cut, if it plays footage past the trims and
        // reaches into [fromMs, toMs).
        const auto reaching = [&](int leftIndex) -> const Transition * {
            const Transition *t = m_timeline->transitionAfter(m_timeline->clipAt(leftIndex).id);
            if (!t || !t->usesHandles())
                return nullptr;
            const Timeline::TransitionSpan sp = m_timeline->transitionSpan(*t);
            return sp.plays() && sp.endMs() > part.fromMs && sp.startMs() < part.toMs ? t : nullptr;
        };
        if (part.first > 0 && reaching(part.first - 1)) {
            const ClipItem &c = m_timeline->clipAt(part.first - 1);
            qint64 from = c.trimInMs, to = c.trimOutMs;
            m_timeline->shownSourceRange(c.id, from, to);
            shown.push_back({&c, c.trimOutMs, to}); // its tail, past the out-point
        }
        if (part.last + 1 < nclips && reaching(part.last)) {
            const ClipItem &c = m_timeline->clipAt(part.last + 1);
            qint64 from = c.trimInMs, to = c.trimOutMs;
            m_timeline->shownSourceRange(c.id, from, to);
            shown.push_back({&c, from, c.trimInMs}); // its head, before the in-point
        }
    }
    for (const Shown &sh : shown)
        if (const QString why = m_privacy.blocker(*sh.clip, sh.fromMs, sh.toMs); !why.isEmpty()) {
            QMessageBox::warning(this, exportTitle, why);
            return;
        }
    {
        QStringList stale;
        for (const Shown &sh : shown)
            if (const QString w = m_privacy.staleness(*sh.clip, sh.fromMs, sh.toMs, true);
                !w.isEmpty())
                stale << w;
        if (!confirmStalePrivacy(exportTitle, stale))
            return;
    }

    // A voice mode that can't run here: the clip's sound goes out with its
    // background noise. Asked for the clips whose sound the part plays; the
    // user may want it anyway.
    if (const auto voiced = renderjobs::voiceModeClips(*m_timeline, part.fromMs, part.toMs);
        !voiced.empty()) {
        std::string why;
        if (!orbiscore::voiceModesReady(&why)) {
            const QString reason = QString::fromStdString(why);
            QString text;
            if (voiced.size() == 1) {
                text = tr("“%1” uses “%2”, which can't run on this computer (%3). Its audio will "
                          "be exported without it.")
                           .arg(voiced[0].first, noiseModeName(voiced[0].second), reason);
            } else {
                QStringList clips;
                for (const auto &[name, mode] : voiced)
                    clips << tr("“%1” (%2)").arg(name, noiseModeName(mode));
                clips.removeDuplicates();
                text = tr("These clips use a voice mode, which can't run on this computer (%1): "
                          "%2. Their audio will be exported without it.")
                           .arg(reason, clips.join(QStringLiteral(", ")));
            }
            QMessageBox box(QMessageBox::Warning, exportTitle, text, QMessageBox::Cancel, this);
            QPushButton *go = box.addButton(tr("Export anyway"), QMessageBox::AcceptRole);
            box.setDefaultButton(QMessageBox::Cancel);
            box.exec();
            if (box.clickedButton() != go)
                return;
        }
    }

    const QString path =
        askOutputPath(exportTitle, renderjobs::suggestedExportPath(m_project->filePath()),
                      tr("MP4 video (*.mp4)"), QStringLiteral("mp4"));
    if (path.isEmpty())
        return;

    ReframeExportController::Request req;
    req.outPath = path;
    req.fps = fps;
    req.outWidth = opts.outWidth();
    req.outHeight = opts.outHeight();
    req.h265 = opts.h265();
    req.tenBit = opts.tenBit();
    req.equirect = equirect;
    req.bitrateKbps = opts.bitrateKbps();
    req.fromMs = part.fromMs;
    req.toMs = part.toMs;

    // Per clip: the reframe track and the built stabilizer; the export samples
    // both per decoded frame at its own source time.
    for (int i = 0; i < nclips; ++i)
        req.clips.push_back(exportJobFor(m_timeline->clipAt(i)));
    req.mix = renderjobs::mixClips(*m_timeline); // the audio tracks
    // The overlay tracks, over the flat main clips (omitted in 360 mode).
    if (!equirect)
        req.insets = renderjobs::insetJobs(*m_timeline, req.outWidth, req.outHeight, m_privacy,
                                           fieldSources(true));

    // The export opens its own NativeStitchSource (on the shared decode
    // device) -- pause playback so the two stitch pipelines don't contend
    // for the GPU.
    QMetaObject::invokeMethod(m_controller, &PlaybackController::pause);
    // ... and give it room on the graphics card for its own clip.
    makeGpuRoomForJob();

    m_exports->startExport(req);
}

double MainWindow::exportFps() const
{
    // One output frame rate for the whole timeline: the project's (Project
    // Settings), or clip 0's when it's "match first clip". Each clip is
    // conformed to it -- frames dropped or repeated by source time, at the
    // clip's speed (ReframeExportController).
    return m_project->output().effectiveFps(m_timeline->clipAt(0).fps);
}

MainWindow::ExportPart MainWindow::currentExportPart() const
{
    return m_timelineWidget->hasExportRange()
               ? exportPart(*m_timeline, m_timelineWidget->exportRangeFromMs(),
                            m_timelineWidget->exportRangeToMs())
               : exportPart(*m_timeline, 0, 0);
}

MainWindow::ExportPart MainWindow::exportPart(const Timeline &tl, qint64 fromMs, qint64 toMs)
{
    // The clips the part takes something of, and what they hold.
    ExportPart part;
    const bool whole = toMs <= fromMs;
    part.fromMs = whole ? 0 : fromMs;
    part.toMs = whole ? 0 : toMs;
    ExportOptionsDialog::Scope &sc = part.scope;
    sc.whole = whole;
    qint64 atMs = 0;
    bool hasSplit = false;
    bool hasScreenFx = false;
    for (int i = 0; i < tl.count(); ++i) {
        const ClipItem &c = tl.clipAt(i);
        const qint64 endMs = atMs + c.timelineDurationMs();
        if (whole || (endMs > fromMs && atMs < toMs)) {
            if (part.first < 0)
                part.first = i;
            part.last = i;
            ++sc.clipCount;
            sc.keyCount += c.reframe.count();
            if (c.flat) {
                sc.hasFlatClips = true;
            } else {
                sc.sourceLensWidth = std::max(sc.sourceLensWidth, c.sourceWidth);
                if (c.split.isSplit())
                    hasSplit = true;
                if (c.effects.sharpen || c.effects.vignette || c.effects.grain)
                    hasScreenFx = true;
            }
            if (c.reframe.isEmpty()) {
                const qint64 s = atMs / 1000;
                sc.keylessClips << tr("%1 · %2 (at %3:%4)")
                                       .arg(i + 1)
                                       .arg(QFileInfo(c.sourcePath).fileName().toHtmlEscaped())
                                       .arg(s / 60, 2, 10, QLatin1Char('0'))
                                       .arg(s % 60, 2, 10, QLatin1Char('0'));
            }
        }
        atMs = endMs;
    }
    const qint64 rangeStart = whole ? 0 : fromMs;
    const qint64 rangeEnd = whole ? atMs : toMs;
    bool hasOverlays = false;
    for (int t = 0; t < tl.trackCount() && !hasOverlays; ++t) {
        const Track &tr = tl.trackAt(t);
        if (tr.kind != Track::Kind::Video || tr.muted)
            continue;
        for (const TrackClip &tc : tr.clips) {
            if (tc.endMs() > rangeStart && tc.startMs < rangeEnd) {
                hasOverlays = true;
                break;
            }
        }
    }
    bool hasTransitions = false;
    for (const Transition &tr : tl.transitions()) {
        const Timeline::TransitionSpan sp = tl.transitionSpan(tr);
        if (sp.plays() && sp.endMs() > rangeStart && sp.startMs() < rangeEnd) {
            hasTransitions = true;
            break;
        }
    }
    if (hasOverlays)
        sc.equirectSkipped << tr("overlays, titles and gauges");
    if (hasSplit)
        sc.equirectSkipped << tr("split screen");
    if (hasTransitions)
        sc.equirectSkipped << tr("transitions");
    if (hasScreenFx)
        sc.equirectSkipped << tr("screen-space effects (sharpen, vignette, grain)");
    sc.totalMs = atMs;
    sc.fromMs = part.fromMs;
    sc.toMs = part.toMs;
    if (whole) {
        sc.rangeMs = atMs;
        sc.label = tr("Whole timeline");
    } else {
        sc.rangeMs = toMs - fromMs;
        // mm:ss (h:mm:ss from an hour), as the timeline's ruler.
        const qint64 secs = (sc.rangeMs + 500) / 1000;
        const QString len = secs >= 3600 ? QStringLiteral("%1:%2:%3")
                                               .arg(secs / 3600)
                                               .arg(secs / 60 % 60, 2, 10, QLatin1Char('0'))
                                               .arg(secs % 60, 2, 10, QLatin1Char('0'))
                                         : QStringLiteral("%1:%2")
                                               .arg(secs / 60, 2, 10, QLatin1Char('0'))
                                               .arg(secs % 60, 2, 10, QLatin1Char('0'));
        sc.label = tr("Part of the timeline, %1").arg(len);
    }
    return part;
}

ReframeExportController::ClipJob MainWindow::exportJobFor(const ClipItem &c) const
{
    return renderjobs::clipJob(c, *m_timeline, m_privacy, tracks());
}

bool MainWindow::checkSourcesPresent(const QStringList &missing)
{
    if (missing.isEmpty())
        return true;
    renderjobs::showMissingMedia(
        this, tr("Export flat video"),
        tr("The timeline can't be exported: these source files are missing."), missing,
        renderjobs::missingMediaAdvice(*m_timeline, renderjobs::MissingFor::Export));
    return false;
}

void MainWindow::updateExportEnabled()
{
    const bool on = !m_exports->exporting() && m_timeline->count() > 0 && m_fps > 0.0;
    m_exportAction->setEnabled(on);
    if (m_export360Action)
        m_export360Action->setEnabled(on);
}

void MainWindow::updateScreenshotEnabled()
{
    // The screenshot is the timeline's frame: not while a Media tab file
    // is shown instead.
    const bool on = !m_exports->savingStill() && !m_exports->exporting() &&
                    m_timeline->count() > 0 && m_fps > 0.0 && !previewing();
    m_screenshotAction->setEnabled(on);
    m_playerBar->setScreenshotEnabled(on);
    // While tracking, the button is the Stop control.
    m_reframePanel->setTrackEnabled(
        trackingRunning() || (!m_exports->exporting() && m_timeline->count() > 0 && m_fps > 0.0));
}

void MainWindow::takeScreenshot()
{
    if (m_exports->savingStill() || m_exports->exporting())
        return;
    const ClipItem *c = m_timeline->clipById(m_clipId);
    if (!c)
        return;
    if (const QString why = m_privacy.blocker(*c, m_lastPositionMs, m_lastPositionMs);
        !why.isEmpty()) {
        QMessageBox::warning(this, tr("Screenshot"), why);
        return;
    }
    // In a transition, the other clip shows too: past its trim.
    for (const renderjobs::TransitionLayer &l : renderjobs::transitionLayers(*m_timeline)) {
        if (l.clipIndex < 0)
            continue; // black
        const ClipItem &o = m_timeline->clipAt(l.clipIndex);
        const qint64 end = l.startMs + std::llround((l.trimOutMs - l.trimInMs) / o.speed);
        if (m_lastTimelineMs < l.startMs || m_lastTimelineMs >= end)
            continue;
        const qint64 at = l.trimInMs + std::llround((m_lastTimelineMs - l.startMs) * o.speed);
        if (const QString why = m_privacy.blocker(o, at, at); !why.isEmpty()) {
            QMessageBox::warning(this, tr("Screenshot"), why);
            return;
        }
    }
    // A frame either side: the playhead's time is not the shown frame's.
    const qint64 frameMs = std::llround(1000.0 / c->fps);
    if (const QString w =
            m_privacy.staleness(*c, m_lastPositionMs - frameMs, m_lastPositionMs + frameMs, true);
        !confirmStalePrivacy(tr("Screenshot"), w.isEmpty() ? QStringList() : QStringList{w}))
        return;

    // Captured before the save dialog, so a playing timeline doesn't move the
    // frame on: the export's view of the clip, looked at through whatever the
    // viewport shows now -- the sampled reframe path, or a free look / drag.
    // A split clip: every pane as the viewport shows it, the active one's
    // view being the viewport's own.
    ExportRunner::Still still;
    still.job = exportJobFor(*c);
    std::array<view::Pose, pane::kMaxPanes> shown;
    m_viewport->PanePoses(shown.data());
    still.pose = shown[0];
    if (still.job.split.isSplit())
        still.job.panePoseAt = [shown](qint64, int pane, view::Pose &pose) {
            if (pane >= 0 && pane < pane::kMaxPanes)
                pose = shown[size_t(pane)];
        };
    still.sourceMs = m_lastPositionMs;
    still.timelineMs = std::max<qint64>(0, m_lastTimelineMs);
    still.fps = m_project->output().effectiveFps(m_timeline->clipAt(0).fps);
    still.width = m_project->output().width;
    still.height = m_project->output().height;

    const QString path = askOutputPath(
        tr("Save screenshot"),
        renderjobs::suggestedScreenshotPath(m_project->filePath(), c->sourcePath, still.timelineMs),
        tr("PNG image (*.png)"), QStringLiteral("png"));
    if (path.isEmpty() || m_exports->savingStill() || m_exports->exporting())
        return;
    still.path = path;

    m_editToolbar->showNotice(tr("Saving screenshot…"), true);
    // The overlays showing at the playhead, composited like the export does.
    still.insets = renderjobs::insetJobs(*m_timeline, still.width, still.height, m_privacy,
                                         fieldSources(true));
    // Room on the graphics card for the still's own stitch.
    makeGpuRoomForJob();
    m_exports->startStill(std::move(still));
}
