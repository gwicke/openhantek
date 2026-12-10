// SPDX-License-Identifier: GPL-2.0+

#include "calibrationdialog.h"
#include "hantekdsocontrol.h"
#include "settings.h"

#include <QLabel>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

CalibrationDialog::CalibrationDialog(HantekDsoControl *dsoControl, DsoSettings *settings, const QString &unitKey,
                                     QWidget *parent)
    : QDialog(parent), dsoControl(dsoControl), settings(settings), unitKey(unitKey) {
    setWindowTitle(tr("Calibrate DSO-2150 zero offset"));
    setModal(true);

    auto *layout = new QVBoxLayout(this);

    auto *prompt = new QLabel(
        tr("Disconnect both inputs (or fit GND leads) and switch both channels to DC coupling.\n"
           "The oscilloscope will temporarily use forced triggering at its most sensitive "
           "setting, collect %1 grounded frames and compute the ADC zero pedestal.\n"
           "Nothing is written to the device until you confirm the result below.")
            .arg(16),
        this);
    prompt->setWordWrap(true);
    layout->addWidget(prompt);

    startButton = new QPushButton(tr("Start calibration"), this);
    layout->addWidget(startButton);

    statusLabel = new QLabel(tr("Current calibration: %1").arg(dsoControl->getCalDataCached()), this);
    layout->addWidget(statusLabel);

    progressBar = new QProgressBar(this);
    progressBar->setRange(0, 16);
    progressBar->setValue(0);
    layout->addWidget(progressBar);

    resultLabel = new QLabel(this);
    resultLabel->setWordWrap(true);
    layout->addWidget(resultLabel);

    auto *buttonRow = new QHBoxLayout;
    restoreButton = new QPushButton(tr("Restore previous"), this);
    restoreButton->setEnabled(false);
    buttonRow->addWidget(restoreButton);
    storeButton = new QPushButton(tr("Calibrate & store"), this);
    storeButton->setEnabled(false);
    closeButton = new QPushButton(tr("Close"), this);
    buttonRow->addWidget(storeButton);
    buttonRow->addWidget(closeButton);
    layout->addLayout(buttonRow);

    connect(dsoControl, &HantekDsoControl::calibrationProgress, this, &CalibrationDialog::onProgress);
    connect(dsoControl, &HantekDsoControl::calibrationFinished, this, &CalibrationDialog::onFinished);
    connect(dsoControl, &HantekDsoControl::calibrationFailed, this, &CalibrationDialog::onFailed);
    connect(startButton, &QPushButton::clicked, this, &CalibrationDialog::onStartClicked);
    connect(restoreButton, &QPushButton::clicked, this, &CalibrationDialog::onRestoreClicked);
    connect(storeButton, &QPushButton::clicked, this, &CalibrationDialog::onStoreClicked);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::accept);

    statusLabel->setText(
        tr("Ready — press “Start calibration” when the inputs are grounded. Nothing runs until then."));
    startButton->setFocus();
}

CalibrationDialog::~CalibrationDialog() {
    disconnect(dsoControl, &HantekDsoControl::calibrationProgress, this, &CalibrationDialog::onProgress);
    disconnect(dsoControl, &HantekDsoControl::calibrationFinished, this, &CalibrationDialog::onFinished);
    disconnect(dsoControl, &HantekDsoControl::calibrationFailed, this, &CalibrationDialog::onFailed);
    if (measuring) dsoControl->cancelCalibration();
}

void CalibrationDialog::reject() {
    if (measuring) dsoControl->cancelCalibration();
    measuring = false;
    QDialog::reject();
}

void CalibrationDialog::onStartClicked() {
    if (measuring) return;
    candidate = -1;
    measuring = true;
    startButton->setEnabled(false);
    storeButton->setEnabled(false);
    progressBar->setValue(0);
    statusLabel->setText(tr("Measuring grounded inputs…"));
    QMetaObject::invokeMethod(dsoControl, "startCalibration", Qt::QueuedConnection, Q_ARG(int, 16));
}

void CalibrationDialog::onRestoreClicked() {
    const int previous = settings ? settings->calibrationFor(unitKey) : -1;
    if (previous < 0) {
        QMessageBox::warning(this, tr("Restore previous calibration"),
                             tr("No previous calibration is stored for this device."));
        return;
    }
    uint8_t value = static_cast<uint8_t>(previous);
    Dso::ErrorCode rc = Dso::ErrorCode::CONNECTION;
    QMetaObject::invokeMethod(
        dsoControl,
        [this, value, &rc]() { rc = dsoControl->setCalData(value); },
        Qt::BlockingQueuedConnection);
    if (rc == Dso::ErrorCode::NONE) {
        oldCal = previous;
        statusLabel->setText(tr("Previous calibration %1 restored and verified.").arg(previous));
        resultLabel->setText(tr("Restored: %1").arg(previous));
    } else {
        QMessageBox::warning(this, tr("Restore previous calibration"),
                             tr("Couldn't restore the previous calibration on the oscilloscope."));
    }
}

void CalibrationDialog::onProgress(int framesDone, int framesTotal, double centreCh1, double centreCh2, int candidate) {
    progressBar->setMaximum(framesTotal);
    progressBar->setValue(framesDone);
    resultLabel->setText(tr("Frame %1/%2 — CH1 centre %3, CH2 centre %4, candidate %5")
                             .arg(framesDone)
                             .arg(framesTotal)
                             .arg(centreCh1, 0, 'f', 1)
                             .arg(centreCh2, 0, 'f', 1)
                             .arg(candidate));
}

void CalibrationDialog::onFinished(int newCandidate, int old, int centreCh1, int centreCh2) {
    candidate = newCandidate;
    oldCal = old;
    measuring = false;
    progressBar->setValue(progressBar->maximum());

    QString text = tr("CH1 grounded centre: %1 codes\nCH2 grounded centre: %2 codes\n"
                      "Current calibration: %3\nSuggested calibration: %4 (delta %+d)")
                       .arg(centreCh1)
                       .arg(centreCh2)
                       .arg(oldCal)
                       .arg(candidate)
                       .arg(candidate - oldCal);
    if (candidate > 0x30)
        text += tr("\n\nWarning: this value is far outside the documented factory range (0–10) and cannot be stored. "
                   "A signal may still be connected, or the analog front end may be faulty.");
    if (std::abs(centreCh1 - centreCh2) > 4)
        text += tr("\n\nNote: the two channel centres differ by more than 4 codes. "
                   "The device has a single shared calibration byte and cannot correct both exactly.");
    const bool plausible = candidate <= 0x30;
    statusLabel->setText(plausible ? tr("Measurement complete — nothing stored yet. Review, then store.")
                                   : tr("Measurement complete — candidate implausible, storing disabled."));
    resultLabel->setText(text);
    storeButton->setEnabled(plausible);
    restoreButton->setEnabled(settings && settings->calibrationFor(unitKey) >= 0);
    startButton->setEnabled(true);
    if (plausible) storeButton->setFocus(); else startButton->setFocus();
}

void CalibrationDialog::onFailed(const QString &message) {
    measuring = false;
    statusLabel->setText(message);
    resultLabel->clear();
    storeButton->setEnabled(false);
}

void CalibrationDialog::onStoreClicked() {
    if (candidate < 0) return;

    const QString question = (candidate == oldCal)
                                 ? tr("Store calibration %1 on the device? It is unchanged.").arg(candidate)
                                 : tr("Store calibration %1 on the device (previously %2)?\n"
                                      "The value is written to the oscilloscope and takes effect immediately.")
                                       .arg(candidate)
                                       .arg(oldCal);
    if (QMessageBox::question(this, tr("Calibrate & store"), question) != QMessageBox::Yes) return;

    uint8_t value = static_cast<uint8_t>(candidate);
    bool wasSampling = dsoControl->isSampling();
    if (wasSampling) dsoControl->enableSampling(false);

    // setCalData must run on the control thread; the dialog is modal on
    // the GUI thread, so use a blocking queued call.
    Dso::ErrorCode rc = Dso::ErrorCode::CONNECTION;
    QMetaObject::invokeMethod(
        dsoControl,
        [this, value, &rc]() { rc = dsoControl->setCalData(value); },
        Qt::BlockingQueuedConnection);

    if (wasSampling) dsoControl->enableSampling(true);

    if (rc == Dso::ErrorCode::NONE) {
        stored = true;
        statusLabel->setText(tr("Calibration %1 stored and verified.").arg(candidate));
        resultLabel->setText(tr("Stored: %1 (was %2)").arg(candidate).arg(oldCal));
        oldCal = candidate;
        if (settings) settings->setCalibrationFor(unitKey, candidate);
        storeButton->setEnabled(false);
    } else {
        statusLabel->setText(tr("Storing the calibration failed; the device value was not changed."));
        QMessageBox::warning(this, tr("Calibrate & store"),
                             tr("Couldn't store the calibration on the oscilloscope."));
    }
}
