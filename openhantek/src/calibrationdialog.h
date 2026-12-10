// SPDX-License-Identifier: GPL-2.0+

#pragma once

#include <QDialog>

class DsoSettings;
class HantekDsoControl;
class QLabel;
class QProgressBar;
class QPushButton;

/// \brief Modal DSO-2150 zero-offset calibration dialog.
///
/// Measurement (raw-code medians over forced-trigger frames) runs in
/// HantekDsoControl; this dialog only displays progress/results and,
/// after the user has seen a finished measurement, offers to store
/// the candidate byte on the device. Nothing is written before the
/// explicit "Calibrate & store" confirmation.
class CalibrationDialog : public QDialog {
    Q_OBJECT

  public:
    /// \param unitKey Per-unit settings key (serial, or labelled port-path fallback).
    explicit CalibrationDialog(HantekDsoControl *dsoControl, DsoSettings *settings, const QString &unitKey,
                               QWidget *parent = nullptr);
    ~CalibrationDialog() override;

  protected:
    void reject() override;

  private slots:
    void onProgress(int framesDone, int framesTotal, double centreCh1, double centreCh2, int candidate);
    void onFinished(int candidate, int oldCal, int centreCh1, int centreCh2);
    void onFailed(const QString &message);
    void onStoreClicked();
    void onStartClicked();
    void onRestoreClicked();

  private:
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

    int candidate = -1;
    int oldCal = 0;
    bool measuring = false;
    bool stored = false;
};
