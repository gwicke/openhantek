// SPDX-License-Identifier: GPL-2.0+

#pragma once

#include <QDialog>
#include <QMap>
#include <QSet>
#include <QPair>
#include <QVector>

#include "settings.h"

class DsoSettings;
class HantekDsoControl;
class QLabel;
class QDoubleSpinBox;
class QProgressBar;
class QWidget;
class QPushButton;

/// \brief Modal DSO-2150 calibration dialog.
///
/// Sections:
///  1. Reset to factory defaults — host tables back to identity.
///  2. Gain point (current range) — one shared entered voltage; only
///     the currently selected range(s) change, scaled about the
///     existing zero anchor.
///  3. Full calibration (offset + gain + bias) — one unified pass:
///     for each covering voltage (prompted once, skippable) every
///     range it fits is swept at DC bias -3..+3 div, then every range
///     is swept grounded at the same bias knots. From that single
///     dataset it solves the centred (offset, gain) table and the
///     per-(channel, range) bias knots A(f), B(f) anchored on it
///     (0-div knot = centred affine). Ranges without a usable
///     voltage point extrapolate gain downward, keeping stored
///     bias knots where its grounded sweep is incomplete.
///
/// All sections preview at the user's previous scope mode (including
/// DC bias) before offering Save, and return to the section list.
/// Points are stored as raw pedestal-blocked centres, so every solve
/// is absolute in that space. The device pedestal byte is never
/// written by these flows (the legacy restore button aside).
class CalibrationDialog : public QDialog {
    Q_OBJECT

  public:
    /// \param unitKey Per-unit settings key (serial, or labelled port-path fallback).
    CalibrationDialog(HantekDsoControl *dsoControl, DsoSettings *settings, const QString &unitKey,
                      QWidget *parent = nullptr);
    ~CalibrationDialog() override;

  protected:
    void reject() override;

  private slots:
    void onProgress(int framesDone, int framesTotal, double centreCh1, double centreCh2, int candidate);
    void onFinished(int candidate, int oldCal, double centreCh1, double centreCh2,
                    double offsetRealCh1, double offsetRealCh2);
    void onFailed(const QString &message);
    void onSaveClicked();
    void onResetClicked();
    void onPointGainClicked();
    void onUnifiedClicked();
    void onRestoreClicked();
    void onStepOk();
    void onStepSkip();
    void onStepRepeat();
    void onCloseClicked();

  private:
    struct Point {
        int gainId = 0;
        double targetV = 0.0; ///< nominal volts; 0 = grounded zero point
        bool zero = true;
        int biasDivs = 0; ///< Unified only: DC bias in divs for this point
        int voltSlot = -1; ///< Unified only: covering-voltage slot (signed set), -1 = grounded
    };

    enum class State { Idle, AwaitingOk, Measuring, Done };
    enum class Phase { Reset, PointGain, Unified };
    /// Sub-stages of the unified section, in convergence order:
    /// grounded reference sweep at every bias knot (slope anchor,
    /// closest in time to the voltage points), covering-voltage
    /// sweeps at every bias knot (0-div knot = centred gain point),
    /// then a final grounded sweep (0-div knot = centred zero
    /// re-anchor; per-knot B(f) anchor). Mirrors the old gain
    /// section's ZeroRef -> Voltages -> ZeroAgain ordering.
    enum class UnifiedStage { GroundedRef, Voltages, Grounded };

    void buildQueue();
    void beginSection(Phase section);
    void finishReset();
    void presentGroup();
    void measureNextInGroup();
    void finishPhase();
    void discardUnsavedDraft();
    void setSectionButtonsEnabled(bool enabled);
    void showSectionList();
    void hideSectionList();
    void restorePreviousMode();
    void persistTable(bool currentOnly = false);
    void persistBiasTable();
    void installBiasTable();
    /// Solve bias knots from the probe measurements into biasDraft and
    /// report per-(ch,g) max |residual| after correction.
    QString solveUnified();
    void solvePointGain();
    void installTable();
    void configureForPoint(const Point &point);
    double idealCode(int channel, int gainId, double volts) const;
    double pedBlock(double rawCentre) const;
    QString summaryText() const;
    static QString formatVolts(double v);
    QString rangeLabel(int gainId) const;

    HantekDsoControl *dsoControl;
    DsoSettings *settings;
    QString unitKey;

    QLabel *stepLabel;
    QLabel *statusLabel;
    QLabel *resultLabel;
    QDoubleSpinBox *voltageEdit;
    QProgressBar *progressBar;
    QWidget *sectionWidget;
    QPushButton *resetButton;
    QPushButton *pointGainButton;
    QPushButton *unifiedButton;
    QPushButton *stepOkButton;
    QPushButton *stepSkipButton;
    QPushButton *repeatButton;
    QPushButton *restoreButton;
    QPushButton *storeButton;
    QPushButton *closeButton;

    State state = State::Idle;
    Phase phase = Phase::Unified;
    bool previewSaved = true;
    int channels = 2;
    QVector<double> gainSteps;                       ///< V/div per gainId
    QVector<double> coveringVoltages;                ///< generated nominal voltages
    QVector<Point> queue;
    size_t stepIndex = 0;
    QMap<double, double> enteredVoltage;             ///< nominal -> user-entered actual volts
    QSet<double> skippedVoltage;                     ///< nominal voltages the user skipped
    QVector<QVector<double>> zeroPed;                ///< [ch][gainId] pedestal-blocked raw zero centre
    /// Grounded zero measured *before* the voltage sweeps of the gain
    /// section. Kept separate from zeroPed (which the post-voltage
    /// sweep overwrites): aFit is computed against this centre, since
    /// it is closest in time to the voltage points, and b is then
    /// re-anchored to the later zero under the new a — the first
    /// offset rebased onto the new gain, not averaged into it.
    QVector<QVector<double>> zeroRefPed; ///< legacy member kept for centred-point storage compatibility
    QVector<QVector<double>> gainPtPed;              ///< [ch][gainId] pedestal-blocked raw centre at targetV
    QVector<QVector<double>> gainPtTarget;           ///< [ch][gainId] target volts of gain point
    QVector<QVector<double>> pointOffsetReal;        ///< [ch][gainId] offsetReal captured at measure time
    QVector<int> currentGainIds;                     ///< per-channel range snapshot for the point-gain section
    QVector<QVector<QPair<double, double>>> table;   ///< [ch][gainId] (a,b)
    /// Centred sign-split gains from the current unified solve
    /// ([ch][gainId]); the symmetric centred `a` above is the fallback
    /// actually applied at DAC centre (0-div knot is pinned to it in
    /// bias knots too, so the split applies only off-centre... no:
    /// conversion uses the knot's A+/A- also at the 0-div knot, which
    /// solveUnified pins to these values).
    QVector<QVector<double>> centredPos;
    QVector<QVector<double>> centredNeg;
    /// Bias section: grounded ped centre [ch][gainId][biasSlot], and
    /// the offsetReal snapshot that produced it. Slots index kBiasDivs.
    QVector<QVector<QVector<double>>> biasProbePed;
    /// Non-zero nominal-voltage centres, one slot per covering voltage:
    /// [ch][gainId][biasSlot][voltSlot]. Voltages are the covering set
    /// (see coveringVoltages); each is entered exactly by the user and
    /// measured only on ranges inside the deflection window. (No
    /// per-voltage offsetReal snapshots: the anchored slopes need only
    /// code differences; first version wrongly sized this array
    /// [gain][slot] and indexed it [g][slot][ch].)
    QVector<QVector<QVector<QVector<double>>>> biasVoltPed;
    QVector<double> biasVoltTargets;  ///< entered volts per voltSlot (NaN = skipped/unmeasured)
    UnifiedStage unifiedStage = UnifiedStage::GroundedRef;
    QVector<QVector<QVector<double>>> biasProbeOffsetReal;
    /// Grounded reference sweep (stage 1), kept separate from the
    /// final grounded sweep in biasProbePed: slopes are anchored on
    /// these centres; B(f)/b anchor on the final sweep.
    QVector<QVector<QVector<double>>> biasRefPed;
    QVector<QVector<QVector<double>>> biasRefOffsetReal;
    /// Bias knots: stored table [ch][gainId] and working draft.
    QVector<QVector<QVector<DsoSettings::BiasKnot>>> biasTable;
    QVector<QVector<QVector<DsoSettings::BiasKnot>>> biasDraft;
    QVector<QVector<bool>> extrapolated;             ///< [ch][gainId] gain inherited from next larger measured range

    int oldCal = 0;
    Point lastPoint;          ///< last completed point (for Repeat)
    bool hasLastPoint = false;
    bool repeating_ = false;  ///< in-flight measurement is a repeat of lastPoint
};
