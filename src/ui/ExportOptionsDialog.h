#pragma once

#include <QDialog>
#include <QStringList>

#include "../core/OutputSettings.h"

#include <cstdint>

class QComboBox;
class QFormLayout;
class QLabel;
class QPushButton;
class QSpinBox;
class QTimeEdit;
class QToolButton;

// Modal dialog shown before a flat reframe export: what's exported (the
// whole timeline, or the part selected on the timeline, with its ends to
// type in), output resolution, codec and bit depth. The resolution and bit
// depth default to the project's (Project Settings); the resolution only
// offers sizes with the project's aspect -- a different aspect would be a
// different crop than the one framed in the viewport. The video bitrate
// comes from a quality level (worked out from resolution, fps and codec) or
// is typed in; the level and a typed rate are remembered between exports.
// The caller fills in the clip list / trims / pose arrays separately.
class ExportOptionsDialog : public QDialog {
    Q_OBJECT

public:
    // What will be exported: the whole timeline, or the part of it selected
    // on the timeline (TimelineWidget's export range). Its
    // clipCount / rangeMs / keyCount are shown as a read-only summary so the
    // user can see what will be exported; `keylessClips` names the clips
    // without reframe keys (they export a static forward view), listed with a
    // warning when only some are.
    struct Scope {
        QString label; // "Whole timeline", "Part of the timeline, 01:05"
        bool whole = true;
        // The part, timeline ms [fromMs, toMs) (the whole: 0 and totalMs),
        // and the timeline's length: the From / To fields.
        qint64 fromMs = 0, toMs = 0, totalMs = 0;
        int clipCount = 0;
        qint64 rangeMs = 0;
        int keyCount = 0;
        QStringList keylessClips;
        // For 360 equirectangular export: largest 360 lens width in the scope
        // (picks the default 2:1 preset), timeline features that don't apply
        // on a sphere and will be skipped, and whether any flat main-track
        // clips fall inside the scope.
        int sourceLensWidth = 0;
        QStringList equirectSkipped;
        bool hasFlatClips = false;
    };
    // `fps` is the rate the export will actually run at. The part itself is
    // picked on the timeline before the dialog opens; × and From / To change
    // it from here (signals), and setScope shows the result.
    ExportOptionsDialog(const Scope &scope, double fps, const OutputSettings &output,
                        QWidget *parent = nullptr, bool initialEquirect = false);

    // What's to export now: the label, the summary, the file size.
    void setScope(const Scope &scope);
    const Scope &scope() const { return m_scopeNow; }

    bool equirect() const;
    int outWidth() const;
    int outHeight() const;
    bool h265() const;
    // HEVC Main 10 (H.265 only).
    bool tenBit() const;
    qint64 bitrateKbps() const;

    // Saves the quality choice for the next export; call once accepted.
    void rememberQuality() const;

signals:
    // The × beside a selected range: back to the whole timeline.
    void wholeTimelineRequested();
    // From / To typed in (once editing one is finished): the part wanted,
    // timeline ms.
    void rangeEdited(qint64 fromMs, qint64 toMs);

private:
    OutputSettings::Quality quality() const;
    void populateResolutions();
    void updateCodecConstraints();
    void updateRate();
    void showScope();

    Scope m_scopeNow;
    OutputSettings m_output;
    QFormLayout *m_form = nullptr;
    QLabel *m_scopeLabel = nullptr;
    QToolButton *m_whole = nullptr;
    QTimeEdit *m_from = nullptr;
    QTimeEdit *m_to = nullptr;
    QLabel *m_summary = nullptr;
    QLabel *m_keyless = nullptr;
    QLabel *m_equirectNotice = nullptr;

    double m_fps = 0.0;
    qint64 m_rangeMs = 0;
    QComboBox *m_format = nullptr;
    QComboBox *m_resolution = nullptr;
    QComboBox *m_codec = nullptr;
    QComboBox *m_bitDepth = nullptr;
    QComboBox *m_quality = nullptr;
    QSpinBox *m_customMbps = nullptr; // the rate; editable for Custom only
    QLabel *m_estimate = nullptr;
    QPushButton *m_exportBtn = nullptr;
};
