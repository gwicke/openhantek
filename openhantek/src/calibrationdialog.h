// SPDX-License-Identifier: GPL-2.0+

#pragma once

#include <QDialog>
#include <QMap>
#include <QSet>
#include <QPair>
#include <QVector>

class DsoSettings;
class HantekDsoControl;
class QLabel;
class QDoubleSpinBox;
class QProgressBar;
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
/// Phases: Offset (grounded sweep, savable on its own) then Gain
/// (covering voltages). After each phase the draft table is installed
/// and the user's previous scope mode is restored as a live preview
/// behind the dialog before saving is offered.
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
    void onStoreClicked();
    void onStartClicked();
    void onRestoreClicked();
    void onStepOk();
    void onStepSkip();
    void onContinueToGain();
    void onSaveOffset();
    void onSaveGain();

  private:
    struct Point {
        int gainId = 0;
        double targetV = 0.0; ///< nominal volts; 0 = grounded zero point
        bool zero = true;
    };

    enum class State { Idle, AwaitingOk, Measuring, Preview, Done };
    enum class Phase { Offset, Gain };

    void buildQueue();
    void presentGroup();
    void measureNextInGroup();
    void finishPhase();
    void restorePreviousMode();
    void persistTable();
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
    QPushButton *startButton;
    QPushButton *stepOkButton;
    QPushButton *stepSkipButton;
    QPushButton *restoreButton;
    QPushButton *storeButton;
    QPushButton *continueButton;
    QPushButton *closeButton;

    State state = State::Idle;
    Phase phase = Phase::Offset;
    int channels = 2;
    QVector<double> gainSteps;                       ///< V/div per gainId
    QVector<double> coveringVoltages;                ///< generated nominal voltages
    QVector<Point> queue;
    size_t stepIndex = 0;
    int pass = 0;                                    ///< 0 = first solve, 1 = iteration
    QMap<double, double> enteredVoltage;             ///< nominal -> user-entered actual volts
    QSet<double> skippedVoltage;                     ///< nominal voltages the user skipped
    QVector<QVector<double>> zeroIn;                 ///< [ch][gainId] pedestal-applied zero centre
    QVector<QVector<double>> gainPtIn;               ///< [ch][gainId] pedestal-applied centre at targetV
    QVector<QVector<double>> gainPtTarget;           ///< [ch][gainId] target volts of gain point
    QVector<QVector<double>> pointOffsetReal;        ///< [ch][gainId] offsetReal captured at measure time
    QVector<QVector<QPair<double, double>>> table;   ///< [ch][gainId] (a,b)
    QVector<QVector<bool>> extrapolated;             ///< [ch][gainId] gain inherited from next larger measured range

    int oldCal = 0;
    bool procedureDone = false;
};
