#pragma once

#include <QDateTime>
#include <QHash>
#include <QKeySequence>
#include <QList>
#include <QMainWindow>
#include <QSet>
#include <QString>
#include <QVector>

#include <functional>
#include <array>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <orbis-core/stab/GyroStabilizer.h> // orbiscore::GyroStabilizer / StabConfig
#include <MediaInfo.h>                      // camera::MediaInfo

#include "PrivacyBlur.h" // PrivacyBlur
#ifdef ORBIS_REFRAME_HAVE_PLATE_SCAN
#include "PlateScanJob.h" // platescan::Request, Result, FollowResult
#endif
#ifdef ORBIS_REFRAME_HAVE_TRACKING
#include "SubjectTrackJob.h" // subjecttrack::Result
#endif
#include "ClipBackend.h"             // ClipBackend
#include "ShortcutHelp.h"            // KeyHelp
#include "StabilizerCache.h"         // StabilizerCache
#include "FrameViewCache.h"          // FrameViewCache
#include "ReframeExportController.h" // ReframeExportController::ClipJob
#include "RenderJobs.h"              // renderjobs::FieldSources
#include "ExportOptionsDialog.h"     // ExportOptionsDialog::Scope
#include "../core/ClipItem.h"        // ColorGrade (the copied grade)
#include "../core/InsetGeometry.h"   // inset::Look (overlays)
#include "../core/OpenRange.h"       // openrange::Asked (--in / --out)
#include "../core/ProjectFolder.h"   // projectfolder::LutUse

class QAction;
class QTimer;
class QCloseEvent;
class QMoveEvent;
class QResizeEvent;
class QShortcut;
class QSplitter;
class QStackedWidget;
class QThread;
class QVulkanInstance;
class Project;
class ProjectLibrary;
class ProjectFiles;
class TrackFiles;
class ProjectLibraryPage;
class Timeline;
struct ClipItem;
class EquirectViewportWindow;
class PlaybackController;
class ProxyOfferBar;
class PlateJobController;
class ClipMeasurements;
class ExportRunner;
class MediaImporter;
class SubjectTrackController;
class AudioPlayer;
class AudioPanel;
class ColourPanel;
class PrivacyPanel;
class MediaInfoPanel;
class OverlayPanel;
class ReframePanel;
class SplitScreenPanel;
class MediaPoolPanel;
class TitlesPanel;
class AnimationPanel;
class TitleLookPanel;
class TitleTextPanel;
class TransitionsPanel;
class EffectsPanel;
class ClipEffectsPanel;
class TransitionPanel;
class SettingsSidebar;
class TabSidebar;
class QActionGroup;
namespace stitch {
struct PreviewStitchConfig;
}
class StitchingPanel;
class StabilizationPanel;
class TimelineWidget;
class WaveformCache;
class ClipFactsCache;
class TelemetryCache;
class ThumbnailCache;
class Autosave;
class PlayerBar;
class EditToolbar;
struct Track;
struct TrackClip;

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    // No Vulkan instance (tests): the viewport is created but never shown,
    // so it keeps the view's state (pose, marker, frames handed to it)
    // without rendering; nothing else needs a GPU until a clip is stitched
    // through `clipBackend`.
    explicit MainWindow(QVulkanInstance *vulkanInstance,
                        ClipBackend clipBackend = ClipBackend::real(), QWidget *parent = nullptr);
    ~MainWindow() override;

    EquirectViewportWindow *viewport() const { return m_viewport; }
    // The app's own full-screen view (setFullScreenView), whatever the
    // platform reports as the window's state.
    bool fullScreenView() const { return m_fullScreen; }

    // Open a path given on the command line: a *.orp project file loads the
    // project, anything else is treated as a loose source clip, trimmed to
    // `range` when one is given.
    void openPath(const QString &path, const openrange::Asked &range = {});
    // Probe a bare source clip, make it a fresh one-clip project, and play it.
    // `range` (--in / --out) becomes the clip's trim; an edge outside the
    // clip is moved to its end, with a notice.
    void openClip(const QString &clipPath, const openrange::Asked &range = {});
    // Load a project file and start playing its timeline.
    void openProject(const QString &projectPath);
    // The start screen (no project open): the project library.
    void showLibrary();
    // Apply the saved maximized state after show(). Wayland needs the normal
    // window shown first, or it uses the maximized size as the size to return
    // to after de-maximizing.
    void restoreStartupWindowState();
    // View ▸ Graphics card asked for a restart and the window closed for it:
    // main() starts orbis-reframe again with restartArguments() once this
    // window is gone (and with it the project's lock).
    bool restartRequested() const { return m_restartRequested; }
    QStringList restartArguments() const;

protected:
    void closeEvent(QCloseEvent *event) override;
    void moveEvent(QMoveEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    // Installed on the application: a text/number field (the panels' spin
    // boxes) claims Space, [ ], K, Delete... while it has focus, so the
    // editor's shortcuts go dead. A click anywhere outside the field --
    // viewport, timeline, empty panel space -- or Enter / Escape in it hands
    // focus back (the field commits its value on focus-out).
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    // Remember the window's geometry while it is neither maximized nor in
    // full screen; a close saves it as the size to return to. The update waits
    // one timer turn: KDE Wayland sends the resize to the maximized size
    // before it reports the maximized state.
    void noteNormalGeometry();
    void scheduleNormalGeometry();
    // The constructor's parts, in the order it runs them: the viewport (and
    // the widget holding its place), the edit model, the window's layout and
    // pages, the playback thread, then each area's wiring and the menus.
    // Where two parts connect to the same signal, that order is the order
    // their slots run in.
    QWidget *createViewport(QVulkanInstance *vulkanInstance);
    void setupModel();
    void setupSourcesSidebar();
    void setupLayout(QWidget *viewportContainer);
    void setupPages();
    void setupPlayback();
    // A job is about to open its own stitch on the GPU (an export, a still,
    // a subject track, a plate scan or follow): playback gives back what it
    // can spare and the background measurements on the GPU stop until
    // there's room for them again.
    void makeGpuRoomForJob();
    void connectStitchAndStabilization();
    void connectTimeline();
    void connectOverlaysAndAudio();
    void connectEdits();
    void connectReframe();
    void connectColour();
    // MainWindowEffects.cpp: the Effects tab, the timeline's effect drops
    // and the clip's Effects section.
    void connectEffects();
    // Put the effect named `name` (fx::kVignette, ...) on clip `clipId`,
    // with its defaults; one already on it stays as it is. A colour look
    // tile (EffectsPanel::lookTile, kCustomLook) replaces the clip's look;
    // Custom LUT asks for the file first.
    void addEffect(int clipId, const QString &name);
    // The clip's effects into the Effects section, with the look files it
    // offers and whether the clip's look can be applied.
    void syncEffectsPanel(const ClipItem &clip);
    // The project's looks (its looks/ folder) and the clips' look files.
    QStringList availableLooks() const;
    // Effects ▸ Load LUT... (and the Custom LUT tile): pick a .cube (or a
    // zip with them), copy it into the project's looks/, make it clip
    // `clipId`'s look. Nothing changes when the user cancels.
    void loadLook(int clipId);
    void connectMeasurements();
    void connectPrivacy();
    void connectTransitions();
    void setupMenus();
    void connectController();
    void connectPlayerBar();
    void setupMediaCheck();
    void connectFullScreen();

    // File -> "Export flat video…": checks (NVENC, the sources), the
    // options dialog (what's exported: the part selected on the timeline,
    // else the whole timeline), the privacy checks and where to save, then
    // m_exports renders it to one flat .mp4.
    void exportFlatVideo();
    void exportEquirectVideo();
    void exportVideo(bool initialEquirect);
    // What a part of the timeline holds: [fromMs, toMs) (toMs <= fromMs: the
    // whole timeline, fromMs = toMs = 0), the clips it takes something of
    // (first..last; -1 for none), and the dialog's summary of it.
    struct ExportPart {
        qint64 fromMs = 0, toMs = 0;
        int first = -1, last = -1;
        ExportOptionsDialog::Scope scope;
    };
    static ExportPart exportPart(const Timeline &tl, qint64 fromMs, qint64 toMs);
    ExportPart currentExportPart() const; // the export range's, else the whole's
    double exportFps() const;
    // One timeline clip as the export renders it (renderjobs::clipJob).
    ReframeExportController::ClipJob exportJobFor(const ClipItem &c) const;
    // Player bar camera button / Ctrl+Shift+P: render the frame at the
    // playhead at the project output size, through the export path (same
    // stitch, stabilization, grade; the viewport's current view), and save
    // it as a PNG where a save dialog says.
    void takeScreenshot();
    void updateExportEnabled();
    void updateScreenshotEnabled();
    // Track subject (Reframe panel; ORBIS_REFRAME_HAVE_TRACKING): arm / disarm
    // drawing a box in the viewport; a drawn box starts tracking from the
    // playhead, and the path lands in the clip's ReframeTrack as keys.
    void setTrackSelecting(bool on);
    void startSubjectTracking(const QRectF &box);
#ifdef ORBIS_REFRAME_HAVE_TRACKING
    // The tracked path -> the clip's reframe keys; the playhead to where it
    // ended.
    void finishSubjectTracking(const subjecttrack::Result &r);
#endif
    // A Track subject run is going (always false without tracking).
    bool trackingRunning() const;
    // Point the viewport along the authored reframe path. `sourceMs` is in the
    // current clip's (m_clipId) source time. A split clip's every pane, the
    // active one's view only when it has keys -- or, on `clipChanged`, the
    // forward view it exports with (FrameViewCache::provider).
    void applySampledPose(qint64 sourceMs, bool clipChanged = false);
    // Split screen: the pane of `c` the viewport and the reframe edits steer
    // -- the viewport's active pane, or pane 0 on a clip with fewer panes.
    int paneOf(const ClipItem &c) const;
    // ... of the clip under the playhead (0 when there is none).
    int playingPane() const;
    // Make `pane` the active one (the Reframe panel's Pane, a click in the
    // viewport), and show its view and keys.
    void setActivePane(int pane);
    // Fill panes: every pane of the clip under the playhead a key at the
    // playhead, turned from pane 1's view (pane::fillYawOffset).
    void fillPanes();
    // The poses Fill panes gives the clip's panes 1.. (pane 0 keeps
    // `base`), for `split`: {pane, pose} (Timeline::PanePose).
    std::vector<std::pair<int, ReframePose>> fillPoses(const pane::Split &split,
                                                       const ReframePose &base) const;
    // The clip under the playhead and the one after it: build their
    // stabilizers (so a cut finds the next one ready), publish, and refresh
    // the paused picture if the current one was new.
    void ensureStabilizers();
    // The current clip's sync / seam status lines from m_measurements: the
    // file previewed's while there is one (measuredClip).
    void updateSyncStatus();
    void updateSeamStatus();
    const ClipItem *measuredClip() const;
    // The seam alignment fine-tune and lens colour for a source
    // (SourceMeasured::seamCorrection / lensColour), each if it was measured under
    // the current lens-guard setting (else none; Project::fileSeamCorrection).
    // pushSeamCorrection() hands every timeline source's values, and the
    // file previewed's, to the playback controller.
    void seamCorrectionFor(const QString &clipPath, orbiscore::SeamCorrection &seam,
                           orbiscore::LensColour &colour) const;
    void pushSeamCorrection();
    // Push the current clip's (m_clipId) correction for the frame on screen
    // (the playhead's `sourceMs` until that clip has shown one) into the
    // viewport. Identity when its stabilization is Off or its stabilizer isn't
    // built.
    void applyStabilization(qint64 sourceMs);
    // Copy the viewport's current pose into the Reframe panel's numeric fields
    // (whatever's on screen -- sampled path, free-look, or a drag result).
    void syncReframePanel();
    // Push a clip's colour grade and effects into the viewport, its LUT
    // loaded.
    void applyColorGrade(const ClipItem &clip);
    // The grade of the clip the Colour panel edits (settingsClip()) into
    // it, with the LUTs it offers and whether the clip's own can be applied;
    // with none, the panel is off. It takes no grade from its callers: the
    // panel's edits go to that clip, so it must show that clip's grade.
    void syncColourPanel();
    // The project's LUTs (its luts/ folder), the clips', and, for a clip in
    // HDR format `hdrFormat` ("HLG"), the one the app ships for it (unless
    // the project has a copy).
    QStringList availableLuts(const QString &hdrFormat) const;
    // The folder of the LUTs the app ships (core::paths::lutsDir), absolute.
    static QString shippedLutsDir();
    // Colour panel ▸ Load LUT...: pick a .cube (or a zip with them), copy it
    // into the project, give it to the clip in the panel.
    void loadLut();
    // The Load LUT dialog: the .cube the user picks (or one out of a zip),
    // checked and copied into the project's luts/ or looks/. Empty when
    // cancelled or, after telling the user why, when it can't be used.
    QString pickLut(projectfolder::LutUse use);
    // `grade` with its LUT in the project's luts/ folder: one from elsewhere
    // (a LUT the app ships, another project's, through copy / paste) is
    // copied in, so the project doesn't depend on a file outside its folder.
    // False, after telling the user why, when the copy fails.
    bool lutIntoProject(ColorGrade &grade);
    // The .cube the user picks out of `zipFile` (asked when there are
    // several), unpacked into the project. Empty with *error set when that
    // fails, empty with *error untouched when the user cancels.
    QString lutFromZip(const QString &zipFile, QString *error,
                       projectfolder::LutUse use = projectfolder::LutUse::Clip);
    // Bind authoring (m_clipId / m_lastPositionMs / stabilizer / viewport pose
    // / Audio+Colour panels) to whichever clip covers `timelineMs`. Shared by
    // the playback position tick and undo()/redo() (which replace the whole
    // Timeline, so m_clipId can't just be reused -- rebind by position).
    void bindActiveClipAt(qint64 timelineMs);
    // Moves the player bar and the timeline's playhead together.
    void showPlayhead(qint64 timelineMs);
    // Undo/redo: Project::undo()/redo() rebuild the whole Timeline (new
    // clip ids throughout), so this resyncs everything downstream of the
    // model by timeline position rather than trying to preserve m_clipId.
    void undo();
    void redo();
    void afterUndoRedo();

    // Rebuild the controller's segment list from the timeline. Queued to the
    // worker thread.
    void pushTimelineToController();
    // Audio streams in `path`, cached per source.
    int audioStreamCount(const QString &path);
    // A stream's waveform for the timeline (null until scanned -- the scan
    // starts here and refreshTimelineWidget runs when it lands).
    std::shared_ptr<const std::vector<float>> waveformFor(const QString &path, int stream);
    // Extra tracks: push them to the timeline widget; select an audio clip
    // (-1 = none); react to any change to them.
    void refreshTrackRows();
    void selectTrackClip(int clipId);
    // The Media tab's preview (MainWindowSource.cpp): a file played in the
    // viewport in the timeline's place (PlaybackController::showSource),
    // without putting it on the timeline. previewMedia is the play button /
    // Space on a file: shows it and plays it, or plays / pauses it when it's
    // the one shown. leaveSource goes back to the timeline, as it was; any
    // edit, a click on the timeline, Esc and the player bar's button do.
    void previewMedia(const QString &path);
    bool showSource(const QString &path);
    // The file shown again, as it is now (its stitch settings changed),
    // where it was: the playhead, the view, playing or not.
    void reshowSource();
    void leaveSource();
    bool previewing() const { return !m_sourcePath.isEmpty(); }
    // A 360 file previewed: the Colour and Stabilization panels edit its
    // own settings (MediaItem::settings), not a timeline clip's.
    bool editingSourceSettings() const { return previewing() && m_sourceClip.has_value(); }
    // The clip those panels show: the file previewed's, else the timeline's
    // (editClipId()).
    const ClipItem *settingsClip() const;
    // Into the file previewed's own settings, the rest of them as they are.
    void setSourceStabilization(const orbiscore::StabConfig &stab);
    void setSourceGrade(const ColorGrade &grade);
    // The file previewed's own settings changed in the pool (an edit, Save
    // As's LUT copy): onto its preview, the picture and the panels.
    void sourceSettingsChanged();
    // The presented frames' views and grades (FrameViewCache), again.
    void updateFrameViews();
    // The file shown's highlight marks on the player bar's strip: its own
    // and its camera's it doesn't hide (MediaItem::marks), none on the
    // timeline. Again after each change to the media pool.
    void showSourceMarks();
    // undo() / redo() of a step that changed only the media pool (a mark
    // set in the preview) leave the file previewed shown, where it was.
    void undoRedoKeepingSource(const std::function<void()> &step);
    // The playback keys and buttons in the file shown: a frame, a second,
    // its start / end, its highlight marks. False (nothing done) when the
    // timeline is shown.
    enum class SourceStep {
        Frame,
        Second,
        Edge,
        Mark,
        None
    };
    bool stepSource(SourceStep step, int direction);
    void seekSource(qint64 sourceMs, bool pause);
    // Transitions (MainWindowTransitions.cpp). Select the one at the cut
    // after clip `leftClipId` (0 = none): the Transition tab shows it.
    void selectTransition(int leftClipId);
    // Put a transition of `type` (Transition::typeName) at the cut after
    // clip `leftClipId`, or at the cut nearest the playhead; it's selected.
    void addTransition(int leftClipId, const QString &type);
    void addTransitionAtPlayhead(const QString &type);
    // The timeline's transition boxes and the Transition panel, from the
    // model (after a transition, trim or speed changed).
    void refreshTransitions();
    // The video clip selected by a click on the timeline (0 = none: the
    // panels then follow the playhead). The panels (Audio, Colour, Media
    // info) and the trim buttons edit editClipId(): the selected clip, else
    // the one under the playhead. Reframe keys and the viewport stay with the
    // clip under the playhead (m_clipId).
    void selectVideoClip(int clipId);
    const ClipItem *selectedVideoClip() const;
    int editClipId() const;
    void refreshClipPanels();
    // Reflect the panel's clip's (editClipId()) stabilization in the
    // Stabilization panel; greyed out without one.
    void syncStabilizationPanel();
    // Direction lock: the source time (s) of clip `c` under the playhead,
    // whose heading the view holds; the clip's first frame when the playhead
    // is on another clip.
    float directionSecAtPlayhead(const ClipItem &c) const;
    // `cfg` onto the clip the Stabilization panel shows (settingsClip()).
    void setPanelStabilization(const ClipItem &c, const orbiscore::StabConfig &cfg);
    // `cfg` for clip `target`, pasted from a clip of `fromSource`: a held
    // direction is a time in its file, so on another file's clip it starts
    // at that clip's first frame.
    orbiscore::StabConfig pastedStabilization(orbiscore::StabConfig cfg, const QString &fromSource,
                                              const ClipItem &target) const;
    // The 360 file the Stitching panel shows and edits: the one previewed
    // from the Media tab, else that of the clip the panels edit
    // (editClipId); empty for none, or a flat one.
    QString stitchingPath() const;
    // Change that file's stitch settings (MediaItem::stitch; its own, else
    // its defaults, Project::fileStitch) with `edit`.
    void editFileStitch(const std::function<void(const QString &, SourceStitch &)> &edit);
    // The Stitching panel shows stitchingPath()'s settings, or nothing.
    void syncStitchingPanel();
    // Lens calibrations (Calibrate lenses): the one kept for `sourcePath`'s
    // camera and `guard`, if it was made against the calibration its file
    // carries; what a clip whose guard changes to `guard` gets in place of
    // `current` (a clip on the file's stays on it).
    std::optional<stitch::LensCalibration>
    storedLensCalibration(const QString &sourcePath,
                          stitch::PreviewStitchConfig::LensGuard guard) const;
    std::optional<stitch::LensCalibration>
    lensCalibrationForGuard(const QString &sourcePath,
                            const std::optional<stitch::LensCalibration> &current,
                            stitch::PreviewStitchConfig::LensGuard guard) const;
    void openLensCalibration();
    // Privacy blur (Privacy panel): the panel for the clip being edited;
    // every source's blur (and "Show regions" outlines) to playback.
    void syncPrivacyPanel();
    void pushBlur();
    // Right click on the picture: remove / restore the blur track under it
    // (manual correction).
    void showPictureMenu(const QPoint &globalPos, const std::array<float, 3> &dir);
    // Before an export / screenshot: false when a clip's blur is stale and
    // the user cancels.
    bool confirmStalePrivacy(const QString &title, const QStringList &warnings);
    // Before an export: false, after saying which, when any of `missing`
    // (source files) is missing -- the user sorts them out first.
    bool checkSourcesPresent(const QStringList &missing);
    void startPlateScan();
    // "Blur a plate…": arm / disarm the box select for it; follow the plate
    // in a drawn box (output-rect fractions) from the playhead on.
    void setPlateSelecting(bool on);
    // The "Blur a plate…" button / B: arm it, cancel the box, or stop a
    // running follow.
    void togglePlateBlur();
    void startPlateFollow(const QRectF &box);
#ifdef ORBIS_REFRAME_HAVE_PLATE_SCAN
    platescan::Request plateRequestFor(const ClipItem &c);
    // A finished scan -> the scan cache; a finished follow -> the clip's
    // blur additions.
    void finishPlateScan(const platescan::Result &r);
    void finishPlateFollow(const platescan::FollowResult &r);
#endif
    // A plate scan or follow is running / is a follow; stop it (all no-ops
    // without the plate scan).
    bool plateJobRunning() const;
    bool plateFollowing() const;
    void stopPlateJob();

    void onTracksChanged();
    void fitTimelineHeight(); // the split, until the user drags it
    // The Audio panel: the selected audio clip if there is one, else the
    // clip under the playhead.
    void refreshAudioPanel();
    // The audio clips the Audio tab shows, and what they are to it
    // (`scope`): the selected audio clip; else every clip linked to the
    // selected overlay clip, or to the video clip selected or under the
    // playhead, in track order.
    QList<int> audioPanelClipIds(QString *scope = nullptr) const;
    // Select the last clip TrackFiles added, if it added any.
    void selectAdded(std::optional<int> lastClipId);
    // A new title at `atMs` (clamped to the timeline) on overlay track
    // `trackId` if it has room there (else the first that has, else a new
    // one), selected, with the Picture in picture tab showing to edit it.
    void addTitle(int trackId, qint64 atMs, const QString &presetId);
    // The overlay clips to playback's InsetFeed.
    void pushInsetsToController();
    // What the titles' fields and the gauges read from the main track's
    // files (renderjobs::FieldSources): when each was recorded, and its GPS
    // and motion -- each only gathered when something reads it. A file's
    // GPS and motion are read in the background: until they're in it has
    // none (the overlays update when they arrive), unless `wait` -- for an
    // export or a screenshot.
    renderjobs::FieldSources fieldSources(bool wait = false);
    // Where the export's, a screenshot's and the tracker's stabilizers get
    // their clips' IMU tracks: m_telemetry's reads, waited for on their own
    // threads.
    renderjobs::Tracks tracks() const;
    // The 360 file on screen: the one previewed from the Media tab, else
    // the clip under the playhead's (empty for a flat clip, or none).
    QString shownFilePath() const;
    // The edit toolbar's bar while shownFilePath()'s motion data is read.
    void updateReadProgress();
    // Why title `c`'s fields (gauge `c`) show nothing somewhere (the main-track clips
    // under it whose files don't say when they were recorded, or that have
    // no GPS there or only for part of it), or "".
    QString titleClockNote(const TrackClip &c);
    // The selected track clip if it is on an overlay track (else null).
    const TrackClip *selectedOverlayClip(int *trackId = nullptr) const;
    // The Overlay panel: the selected overlay clip, at the playhead.
    void refreshOverlayPanel();
    // The selected overlay clip's track a layer to the front (-1) / back (1).
    void moveSelectedOverlayLayer(int step);
    // The selected overlay clip's keys at the playhead (the Overlay panel's
    // Set key / Delete, and K / Shift+K with an overlay selected): set one
    // with its look there (the playhead must be over it), or delete the one
    // within Timeline::kInsetKeyDeleteSnapMs. Clear (Ctrl+Shift+K): delete
    // them all, leaving the look at the playhead.
    void setOverlayKeyAtPlayhead();
    void deleteOverlayKeyAtPlayhead();
    void clearOverlayKeys();
    // Set an overlay clip's look (position / size / opacity): a key at the
    // playhead if it has keys (the playhead must be over it), else its one
    // look.
    void applyInsetLook(int clipId, const inset::Look &look);
    // Put an overlay clip's sound on an audio track, linked to it so it
    // follows its moves, trims, splits and removal, and select it.
    void putOverlayAudioOnTrack(int clipId);
    // The same without selecting (adding an overlay does it): the audio
    // clip's id -- the one already there if its sound is on a track -- or 0
    // if the file has no sound.
    int addOverlayAudio(int clipId);
    // The trim buttons / [ ] keys: the selected audio clip if there is one
    // (at the playhead's point in it), else the video clip under the playhead.
    void trimAtPlayhead(bool in);
    void clearTrim();
    // Edit ▸ Add mark / Delete mark (M / Shift+M): on the clip under the
    // playhead, at the playhead (Timeline::addClipMark / removeClipMarkNear).
    void addMarkAtPlayhead();
    void deleteMarkAtPlayhead();
    // The highlight marks clip `c`'s file holds (none for a flat clip).
    QList<qint64> cameraMarks(const ClipItem &c) const;

    // Keyboard shortcuts. Every single-key / navigation shortcut goes
    // through addKey(), which also lists it in Help -> Keyboard shortcuts
    // (menu actions are listed from the menus themselves).
    void setupKeyboardShortcuts();
    // View menu: the preview's stitch size.
    void setupViewMenu();
    // View ▸ Graphics card (gpusetting): Automatic or one of the GPUs, from
    // the next start, with an offer to restart now.
    void setupGraphicsCardMenu(QMenu *viewMenu);
    void pickGraphicsCard(QAction *action);
    void updatePreviewMenu(const stitch::PreviewStitchConfig &cfg);
    // The project's preview config as playback takes it: with the app's
    // View ▸ Play from preview files on top (not the project's: it doesn't
    // change the output).
    void pushPreviewConfig(const stitch::PreviewStitchConfig &cfg);
    // View ▸ Play from preview files, from the menu or the offer bar: saved
    // (QSettings player/proxies), the menu ticked, playback told.
    void setPlayFromProxies(bool always);
    // Offers the preview files in the bar under the viewport, `reason` first
    // ("Clip 2 plays slowly: …"); false when it isn't asked now (playing
    // from them already, answered this session, or Don't ask again).
    bool offerProxies(const QString &reason);
    // File ▸ Project settings…
    void editProjectSettings();
    // `keysLabel` replaces the keys' own names in the list ("Alt+1 … Alt+9").
    void addKey(const QString &group, const QString &what, const QList<QKeySequence> &keys,
                const std::function<void()> &fn, const QString &keysLabel = QString());
    // Seek the playhead from the keyboard. Updates the cached position at
    // once, so a held arrow key steps from where the last press went rather
    // than from a position the worker hasn't reported yet.
    void navigateTo(qint64 timelineMs, bool pause);
    // Full screen (F11, a double-click on the picture): only the viewport and
    // the player bar, which hides when the mouse rests and comes back when it
    // moves. Off again with Esc / F11, or when the project closes.
    void setFullScreenView(bool on);
    void showPlayerBarForAWhile();
    // The player bar's time display (the project's output rate) and its cut
    // ticks, from the timeline.
    void updatePlayerBar();
    // The player bar's volume / mute -> the audio output, remembered per user.
    void applyPreviewVolume();
    // S: split the selected audio / overlay clip at the playhead if there is
    // one, else the video clip under the playhead.
    void splitAtPlayhead();
    // Delete: the keys selected in a clip's key lane, else the selected
    // transition, audio / overlay clip or video clip, else the reframe
    // keyframe at the playhead. A multi-clip selection removes every clip in
    // it.
    void deleteAtPlayhead();
    // The timeline's rectangle selection: one clip becomes the active one for
    // the panels; several leave no active clip, while the widget keeps the
    // set the menus and Delete work on.
    void selectTimelineClips(const QVector<int> &mainClipIds, const QVector<int> &trackClipIds);
    // Remove the selected clips from the timeline (linked audio included).
    void removeTimelineClips(const QVector<int> &mainClipIds, const QVector<int> &trackClipIds);
    // The same, and their take files go to the trash / are deleted for good
    // after asking. Nothing changes when another clip still uses a file.
    void removeTimelineClipsFromDisk(const QVector<int> &mainClipIds,
                                     const QVector<int> &trackClipIds, bool toTrash);
    void removeSelectedTimelineMedia(bool toTrash);
    // Reflect clip `c`'s source file in the Media information panel (probed
    // once per path, cached in m_mediaInfo; a failed probe isn't cached).
    void syncMediaInfoPanel(const ClipItem &c);
    // `path`'s facts in the Media information section; `previewed`: a
    // Media tab file shown instead of the timeline (MediaInfoPanel::setInfo).
    void showMediaInfo(const QString &path, bool previewed);
    // `path`'s probe, from m_mediaInfo (probed and cached on first use);
    // nullptr, with *error, when it can't be probed.
    const camera::MediaInfo *mediaInfoFor(const QString &path, QString *error = nullptr);
    // Repaint the timeline widget from the model + refresh the edit
    // toolbar's reframe-button state + update the export action.
    void refreshTimelineWidget();
    // pushTimelineToController + refreshTimelineWidget.
    void syncTimeline();
    // syncTimeline + re-seek so the playhead stays on the same source frame
    // after a trim / structural edit. Connected to every structural / trim
    // Timeline signal.
    void remapPlayheadAfterEdit();
    // File dialog -> probe -> Timeline::insertClip at `index` (-1 = append).
    void addClipToTimeline(int index = -1);
    // Probe -> insert `paths` in order from `index` (-1 = append). Files that
    // aren't clips are reported and skipped. Used by the picker and by drops.
    void addClipFiles(const QStringList &paths, int index);

    // Media pool (the left sidebar's Media tab; importing is m_mediaImport's).
    // Add pool files to the timeline by kind: an .insv at the end of the
    // video track, flat video onto an overlay track and audio onto an audio
    // track at the playhead (the first track with room, or a new one).
    void addMediaToTimeline(const QStringList &paths);
    // Mark the files the timeline uses in the Media tab.
    void updateMediaInUse();
    // Locate file… on a missing file (MediaImporter::locate): the file found
    // (and others found with it) replaces the old path in the pool and on
    // the timeline.
    void locateMedia(const QString &path);
    // A clip report on `paths` (ClipReportDialog); File > Clip report… asks
    // for the files first.
    void showClipReport(const QStringList &paths);
    void chooseClipReportFiles();
    // "Could not open / add clip" with `why`, offering a clip report on
    // `path`.
    void warnClipRefused(const QString &title, const QString &why, const QString &path);
    // Remove from file system, after asking: the pool items' files go to
    // the trash, or are deleted for good. A take loses all its files (its
    // companions, a split recording's parts, the camera's proxies, previews
    // and other files beside it, and the X6's backup sound file). An item
    // whose files could not all be removed stays in the pool, and the
    // warning names them.
    void moveMediaToTrash(const QStringList &paths);
    void deleteMediaPermanently(const QStringList &paths);
    void removeMediaFromDisk(const QStringList &paths, bool toTrash);
    // Files that went missing or came back since the last look (a drive
    // unplugged or plugged in again, a file moved away or back): the Media
    // tab, the timeline, playback, the overlays and the sound follow, and the
    // notice line says which.
    void recheckMissingMedia();

    // File menu project actions.
    // New project…: name, location and output format, then a project folder
    // with the (empty) project saved in it.
    void newProject();
    // Open project…: any project file, also one outside the library.
    void openProjectFile();
    // Project library…: close the project (asking to save) and show the
    // start screen.
    void closeToLibrary();
    // The editor in the window instead of the library; the editor's actions
    // and shortcuts work only while it's shown.
    void showEditor();
    void setEditorActive(bool active);
    // No clip: the panels' no-clip state, the controller idle.
    void bindEmptyTimeline();
    // Another project (opened, new, closed): the part selected to export on
    // the timeline, and selecting one, are dropped -- they were the old
    // project's.
    void forgetExportPart();
    // Plate scans and waveforms in the project folder's cache/ (the user
    // cache for an untitled or loose project) of `projectFile`; on every
    // file path change, and before a project loads.
    void updateCacheDirs(const QString &projectFile);
    void updateWindowTitle();
    // QFileDialog::getSaveFileName with a "&Save" button (Alt+S / S in the
    // file list): Qt's own label has no mnemonic. `path` may name the file.
    QString askSaveFileName(const QString &caption, const QString &path, const QString &filter);
    // askSaveFileName for a file the app writes: `suffix` added when the
    // name has none, and asked again while it names one of the project's
    // own files (renderjobs::projectFileAt), which writing would destroy.
    QString askOutputPath(const QString &caption, const QString &path, const QString &filter,
                          const QString &suffix);

    // The window's two pages: the library (start screen) and the editor.
    QStackedWidget *m_pages = nullptr;
    ProjectLibraryPage *m_libraryPage = nullptr;
    QSplitter *m_editorPage = nullptr; // viewer pane over the timeline pane
    QWidget *m_timelinePane = nullptr; // the edit toolbar over the timeline
    bool m_timelineHeightSet = false;  // the user dragged the split (remembered)
    std::unique_ptr<ProjectLibrary> m_library;
    // Save / Save as, the unsaved-changes and recovery questions, the open
    // and new-project dialogs.
    std::unique_ptr<ProjectFiles> m_files;
    // Off while the library is shown (they'd act on the hidden editor).
    QList<QAction *> m_editorActions;
    // The left sidebar (sources) and its Media tab.
    TabSidebar *m_sourcesSidebar = nullptr;
    MediaPoolPanel *m_mediaPanel = nullptr;
    TitlesPanel *m_titlesPanel = nullptr;
    TransitionsPanel *m_transitionsPanel = nullptr;
    EffectsPanel *m_effectsPanel = nullptr;
    MediaImporter *m_mediaImport = nullptr; // Import files… / folder…, drops, Locate file…
    QList<QShortcut *> m_editorShortcuts;
    QActionGroup *m_previewSize = nullptr;
    bool m_playFromProxies = false; // View ▸ Play from preview files (QSettings player/proxies)
    QActionGroup *m_proxyGroup = nullptr;     // its Never / Always
    ProxyOfferBar *m_proxyOfferBar = nullptr; // offers it when the full files are too slow
    bool m_proxyOfferAnswered = false;        // Not now: not again this session

    ClipBackend m_clipBackend;
    EquirectViewportWindow *m_viewport = nullptr;
    // Without Vulkan: m_viewport, not in a window container, so owned here.
    std::unique_ptr<EquirectViewportWindow> m_unshownViewport;
    TimelineWidget *m_timelineWidget = nullptr;
    PlayerBar *m_playerBar = nullptr; // under the viewport
    EditToolbar *m_editToolbar = nullptr;
    // The right sidebar (settings) and its sections, which it owns.
    SettingsSidebar *m_sidebar = nullptr;
    StitchingPanel *m_stitchingPanel = nullptr;
    StabilizationPanel *m_stabilizationPanel = nullptr;
    ReframePanel *m_reframePanel = nullptr;
    SplitScreenPanel *m_splitScreenPanel = nullptr;
    AudioPanel *m_audioPanel = nullptr;
    QHash<QString, int> m_audioTrackCounts; // source path -> audio stream count
    ColourPanel *m_colourPanel = nullptr;
    ClipEffectsPanel *m_clipEffectsPanel = nullptr;
    OverlayPanel *m_overlayPanel = nullptr;            // overlay videos
    AnimationPanel *m_overlayAnimationPanel = nullptr; // ... how they come and go
    TitleTextPanel *m_titleTextPanel = nullptr;        // the Overlay tab: a title's text
    TitleLookPanel *m_titleLookPanel = nullptr;        // ... and how it's drawn
    AnimationPanel *m_titleAnimationPanel = nullptr;   // ... how it comes and goes
    OverlayPanel *m_titlePlacementPanel = nullptr;     // ... and its position and timing
    TransitionPanel *m_transitionPanel = nullptr;      // the selected transition
    MediaInfoPanel *m_mediaInfoPanel = nullptr;
    QHash<QString, camera::MediaInfo> m_mediaInfo; // source path -> probe
    // Source path -> recording start (recordedTimes), also when unknown: a
    // file that can't be probed isn't probed again on every refresh.
    QHash<QString, QDateTime> m_recordedTimes;
    // The edit model: a Project owning a Timeline. Authoring (trim via [ ],
    // reframe via K / viewport drag) targets m_clipId, the clip currently
    // under the playhead (0 == nothing open); the timeline widget's own
    // edge-drag / context menu act on whichever clip was grabbed. m_timeline
    // is a cached m_project->timeline().
    Project *m_project = nullptr;
    Autosave *m_autosave = nullptr; // the recovery file of unsaved changes
    Timeline *m_timeline = nullptr;
    int m_clipId = 0;
    int m_selectedTrackClipId = -1;           // an audio clip selected on the timeline
    int m_selectedClipId = 0;                 // a video clip selected on the timeline
    int m_selectedTransition = 0;             // a transition selected: the clip before its cut
    std::unique_ptr<TrackFiles> m_trackFiles; // audio files and overlay videos onto tracks
    WaveformCache *m_waveforms = nullptr;
    ClipFactsCache *m_clipFacts = nullptr; // each 360 file's guard profiles and marks
    // The Stitching panel's lens calibration choices for the clip it shows
    // (none = the camera file's), in its list's order.
    std::vector<std::optional<stitch::LensCalibration>> m_calibrationChoices;
    TelemetryCache *m_telemetry = nullptr; // each 360 file's IMU, GPS and motion, read once
    // The Media tab's thumbnails on disk; shared with the panel's worker
    // threads, which may outlive this window's members.
    std::shared_ptr<ThumbnailCache> m_thumbnailCache;

    // Native gyro stabilization, per clip; the clip under the playhead and
    // the next one are built ahead (ensureStabilizers()).
    StabilizerCache m_stabilizers;
    FrameViewCache m_frameViews; // each clip's reframe path and grade, for presented frames
    // Hand every clip's built stabilizer (and its capture-time correction)
    // to playback. Call after the cache or the clips change.
    void publishStabilizer();
    // Per clip id: whether its capture-time correction was on (its
    // stabilization on) when last seen, to tell when a change toggles it.
    // Rebuilt with the controller's segments.
    QHash<int, bool> m_captureTimingOn;
    // The background sync / seam measurements. A result that lands while
    // playing is applied at the next pause (the re-stitch is a seek).
    ClipMeasurements *m_measurements = nullptr;
    bool m_playing = false;          // the controller's playingChanged
    double m_previewRate = 1.0;      // the player bar's speed; the sound plays at 1x only
    bool m_fullScreen = false;       // setFullScreenView()
    bool m_wasMaximized = false;     // before full screen
    bool m_startMaximized = false;   // saved state, applied after show()
    bool m_restartRequested = false; // View ▸ Graphics card: Restart now
    // The window's size and place while it's neither maximized nor in full
    // screen; the next start applies them before a saved maximized state.
    QRect m_normalGeometry;
    QTimer *m_normalGeometryTimer = nullptr; // commits a move or resize after it settles
    QTimer *m_playerBarHide = nullptr;       // full screen: hides the player bar
    QTimer *m_mediaCheck = nullptr;          // recheckMissingMedia() while the app is in front
    // A sync / seam result arrived while playing; applied on the next pause.
    bool m_measuredWhilePlaying = false;
    // The file previewed (previewMedia; empty: the timeline is shown), its
    // frame rate, length, its camera's marks (its own are its media pool
    // item's) and the playhead in it (source ms),
    // and the view the timeline had, given back when it's shown again.
    // m_positionsAreSource follows the controller's sourceShownChanged: the
    // positions it sends from then on are the file's.
    QString m_sourcePath;
    double m_sourceFps = 0.0;
    qint64 m_sourceDurationMs = 0;
    QList<qint64> m_sourceMarks;
    qint64 m_sourcePositionMs = 0;
    view::Pose m_sourceSavedPose;
    bool m_positionsAreSource = false;
    // A 360 file previewed as the clip it would be at the timeline's end
    // (Timeline::newClip; id PlaybackController::kSourceClipId), with the
    // file's own stabilization and colour once it has them: its
    // stabilization is built and published like a timeline clip's.
    std::optional<ClipItem> m_sourceClip;

    PlaybackController *m_controller = nullptr;
    QThread *m_playbackThread = nullptr;
    // Audio playback -- a slave of m_controller's clock, not a separate
    // playback path; see AudioPlayer's own comment.
    AudioPlayer *m_audioPlayer = nullptr;
    bool m_noSoundNoticeShown = false;  // "No sound output found", once a session
    QSet<QString> m_gpuFallbackNoticed; // files said to play slowly, once a session each
    QAction *m_exportAction = nullptr;
    QAction *m_export360Action = nullptr;
    // The clip under the playhead, remembered so the export can re-open it
    // independently of playback; empty until a clip opens. Plus its frame rate.
    QString m_clipPath;
    double m_fps = 0.0;
    QAction *m_screenshotAction = nullptr;
    ExportRunner *m_exports = nullptr; // the export and screenshots, one of each at a time
    SubjectTrackController *m_tracker = nullptr; // Track subject (null without tracking)
    PrivacyPanel *m_privacyPanel = nullptr;
    PrivacyBlur m_privacy; // the plate scans and each clip's blur resolved against them
    // Plate scan or "Blur a plate…" follow, one at a time (null without the
    // plate scan). The source / start of the one running, for its handlers.
    PlateJobController *m_plateJobs = nullptr;
    QString m_plateJobSource;
    int m_plateJobClipId = 0;
    qint64 m_plateJobFromMs = 0, m_plateJobToMs = 0;
    bool m_plateSelecting = false;   // "Blur a plate…" is waiting for its box
    bool m_showPlateRegions = false; // Privacy panel "Show regions" (a view setting)
    bool m_trackSelecting = false;
    // Last playhead position, in the current clip's source time, so the
    // [ / ] / K shortcuts can act "at the playhead" without querying the
    // worker thread.
    qint64 m_lastPositionMs = 0;
    // Last playhead position in *timeline* ms (unlike m_lastPositionMs, valid
    // independently of m_clipId) -- undo()/redo() rebuild every ClipItem with
    // a fresh id, so afterUndoRedo() rebinds from this instead.
    qint64 m_lastTimelineMs = 0;
    QAction *m_undoAction = nullptr;
    QAction *m_addMarkAction = nullptr;    // Edit ▸ Add mark (M)
    QAction *m_deleteMarkAction = nullptr; // Edit ▸ Delete mark (Shift+M)
    // The grade from Copy grade (Colour panel / a clip's right-click menu);
    // kept for the session, not in the project.
    std::optional<ColorGrade> m_copiedGrade;
    // The reframe keyframes from Copy keyframe / Copy keyframes (a diamond's
    // menu, a clip menu's selection, or the Reframe section); kept for the
    // session, not in the project.
    QVector<ReframeKey> m_copiedReframeKeys;
    QString m_lastLutDir;                              // where Load LUT... last found one
    std::optional<orbiscore::StabConfig> m_copiedStab; // Copy / Paste stabilization
    QString m_copiedStabSource;                        // ... and the file it was copied from
    QList<KeyHelp> m_keyHelp;                          // shortcuts made by addKey(), in order
    QAction *m_redoAction = nullptr;
    // Reframe authoring armed (drag/zoom writes a keyframe); viewport drag in
    // progress (suspend pushing the sampled pose).
    bool m_reframeArmed = false;
    bool m_viewportDragging = false;
    // True while openClip()/openProject() are rebuilding the model, so the
    // clipTrimChanged handler doesn't try to remap the playhead against a
    // half-built timeline / a stale m_clipId.
    bool m_rebindingModel = false;
};
