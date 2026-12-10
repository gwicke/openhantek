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
    void onFinished(int candidate, int oldCal, double centreCh1, double centreCh2);
    void onFailed(const QString &message);
    void onStoreClicked();
    void onStartClicked();
    void onRestoreClicked();

  private:
    struct Point {
        int gainId = 0;
        double targetV = 0.0; ///< 0 = grounded zero point
        bool zero = true;
    };

    void buildQueue();
    void advanceStep();
    void configureForPoint(const Point &point);
    double idealCode(int channel, int gainId, double volts) const;
    double pedBlock(double rawCentre) const;
    void solveFromPoints();
    void installTable();
    QString summaryText() const;

    HantekDsoControl *dsoControl;
    DsoSettings *settings;
    QString unitKey;

    QLabel *statusLabel;
    QLabel *resultLabel;
    QProgressBar *progressBar;
    QPushButton *startButton;
    QPushButton *restoreButton;
    QPushButton *storeButton;
    QPushButton *closeButton;

    int channels = 2;
    QVector<double> gainSteps;                       ///< V/div per gainId
    QVector<Point> queue;
    size_t stepIndex = 0;
    int pass = 0;                                    ///< 0 = first solve, 1 = iteration
    QVector<double> coveringVoltages;                ///< generated nominal voltages
    QMap<double, double> enteredVoltage;             ///< nominal -> user-entered actual volts
    QSet<double> skippedVoltage;                     ///< nominal voltages the user cancelled
    QVector<QVector<double>> zeroIn;                 ///< [ch][gainId] pedestal-applied zero centre
    QVector<QVector<double>> gainPtIn;               ///< [ch][gainId] pedestal-applied centre at targetV
    QVector<QVector<double>> gainPtTarget;           ///< [ch][gainId] target volts of gain point
    QVector<QVector<double>> pointOffsetReal;        ///< [ch][gainId] offsetReal captured at measure time
    QVector<QVector<int>> pointPass;                 ///< [ch][gainId] pass the gain point was measured in
    QVector<QVector<bool>> extrapolated;             ///< [ch][gainId] gain inherited from next larger measured range
    QVector<QVector<QPair<double, double>>> table;   ///< [ch][gainId] (a,b)

    int oldCal = 0;
    bool measuring = false;
    bool procedureDone = false;
};
