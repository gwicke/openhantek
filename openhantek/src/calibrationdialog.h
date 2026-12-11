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
/// Two things live here:
///  - the legacy shared device byte (read/restore, see docs §8), left
///    untouched by the per-range procedure;
///  - the per-(channel,gainId) host-side affine calibration (§9):
///    zero point per range, then one dialled voltage per covering set
///    of ranges, solved in double code units, iterated twice
///    (gain -> offset -> gain feedback), stored only on explicit
///    confirmation. The device byte is never written by this flow.
///
/// Manual gating: steps are grouped by required input state (grounded,
/// then one dialled voltage). Each group first shows prep instructions
/// and waits for OK; all ranges in the group then measure back-to-back
/// with no per-range prompts. Nothing reconfigures the device or starts
/// a measurement until OK is pressed; finishing/skipping a step only
/// presents the next step's instructions.
///
/// The dialog opens on a section list (reset / offset / gain). Running
/// a section hides the list; finishing, saving, or failing returns to
/// the same list. With a section's preview still unsaved, the Save
/// button for that section stays visible above the list, and starting
/// another section offers/discards the unsaved preview.
///
/// Four independent sections, each savable on its own:
///  1. Reset to factory defaults — host table back to identity (1,0).
///  2. Offset calibration — grounded sweep; re-anchors b per range
///     under the currently stored/draft gain factors a.
///  3. Gain calibration — grounded reference sweep, covering-voltage
///     sweeps, then a second grounded sweep so the zero is recomputed
///     under the new gains (gain -> offset feedback) before solving.
///  4. Point gain calibration — only for the range(s) currently
///     selected in the scope settings. No offset step: the user enters
///     one shared voltage (pre-filled near full scale, editable) and
///     a is scaled about the existing zero anchor so that voltage
///     reads correctly; b moves only as that rescale requires, and
///     every other range is untouched.
/// After each section the draft is installed and the user's previous
/// scope mode restored as a live preview before saving is offered.
/// Points are stored as raw pedestal-blocked centres, so the affine
/// solve is absolute in that space and independent of whichever table
/// happened to be installed while measuring — this is what makes
/// repeated sections converge instead of mixing input spaces.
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
    void onOffsetClicked();
    void onGainClicked();
    void onPointGainClicked();
    void onBiasClicked();
    void onRestoreClicked();
    void onStepOk();
    void onStepSkip();
    void onCloseClicked();

  private:
    struct Point {
        int gainId = 0;
        double targetV = 0.0; ///< nominal volts; 0 = grounded zero point
        bool zero = true;
        int biasDivs = 0; ///< Bias-probe only: DC bias in divs for this point
    };

    enum class State { Idle, AwaitingOk, Measuring };
    enum class Phase { Reset, Offset, Gain, PointGain, Bias };
    /// Sub-stages of the gain section: reference zero, covering
    /// voltages, then zero again so b is anchored under the new a.
    enum class GainStage { ZeroRef, Voltages, ZeroAgain };
    /// Sub-stages of the bias section: nominal voltage sweep, then
    /// grounded sweep (so the pair is measured under identical DAC
    /// conditions and the gain-at-bias fit cannot drift against it).
    enum class BiasStage { Nominal, Grounded };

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
    QString solveBiasKnots();
    void solvePointGain();
    void solveFromPoints();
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
    QPushButton *offsetButton;
    QPushButton *gainButton;
    QPushButton *pointGainButton;
    QPushButton *biasButton;
    QPushButton *stepOkButton;
    QPushButton *stepSkipButton;
    QPushButton *restoreButton;
    QPushButton *storeButton;
    QPushButton *closeButton;

    State state = State::Idle;
    Phase phase = Phase::Offset;
    GainStage gainStage = GainStage::ZeroRef;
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
    QVector<QVector<double>> zeroRefPed;
    QVector<QVector<double>> gainPtPed;              ///< [ch][gainId] pedestal-blocked raw centre at targetV
    QVector<QVector<double>> gainPtTarget;           ///< [ch][gainId] target volts of gain point
    QVector<QVector<double>> pointOffsetReal;        ///< [ch][gainId] offsetReal captured at measure time
    QVector<int> currentGainIds;                     ///< per-channel range snapshot for the point-gain section
    QVector<QVector<QPair<double, double>>> table;   ///< [ch][gainId] (a,b)
    /// Bias section: grounded ped centre [ch][gainId][biasSlot], and
    /// the offsetReal snapshot that produced it. Slots index kBiasDivs.
    QVector<QVector<QVector<double>>> biasProbePed;
    /// Non-zero nominal-voltage centres [ch][gainId][biasSlot] and the
    /// target volts applied (shared for both channels).
    QVector<QVector<QVector<double>>> biasVoltPed;
    QVector<QVector<QVector<double>>> biasVoltOffsetReal;
    double biasVoltageTarget = 0.0;   ///< entered nominal volts (0 = stage skipped)
    BiasStage biasStage = BiasStage::Nominal;
    double biasNominalV = 0.0;        ///< nominal point voltage key for enteredVoltage
    QVector<QVector<QVector<double>>> biasProbeOffsetReal;
    /// Bias knots: stored table [ch][gainId] and working draft.
    QVector<QVector<QVector<DsoSettings::BiasKnot>>> biasTable;
    QVector<QVector<QVector<DsoSettings::BiasKnot>>> biasDraft;
    QVector<QVector<bool>> extrapolated;             ///< [ch][gainId] gain inherited from next larger measured range

    int oldCal = 0;
};
