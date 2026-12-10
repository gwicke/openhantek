// SPDX-License-Identifier: GPL-2.0+

#include "calibrationdialog.h"
#include "controlsettings.h"
#include "hantekdsocontrol.h"
#include "settings.h"
#include "dsomodel.h"
#include "usb/usbdevice.h"

#include <QInputDialog>
#include <QLabel>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

#include <cmath>

namespace {
constexpr int kFrames = 16;
/// A range "supports" a voltage when the deflection is between these
/// bounds (in divisions): enough signal to fit gain, not so much that
/// the point sits on the rails.
constexpr double kMinDeflectionDiv = 0.5;
constexpr double kMaxDeflectionDiv = 3.5;
/// Nominal anchor deflection (divs) used to generate covering voltages.
constexpr double kAnchorDeflectionDiv = 3.4;
} // namespace

CalibrationDialog::CalibrationDialog(HantekDsoControl *dsoControl, DsoSettings *settings, const QString &unitKey,
                                     QWidget *parent)
    : QDialog(parent), dsoControl(dsoControl), settings(settings), unitKey(unitKey) {
    setWindowTitle(tr("Calibrate DSO-2150 (per range)"));
    setModal(true);

    const auto *spec = dsoControl->getDevice()->getModel()->spec();
    channels = (int)spec->channels;
    for (const auto &g : spec->gain) gainSteps.append(g.gainSteps);
    // Covering voltages derived from the range table: start at the
    // smallest range, anchor at kAnchorDeflectionDiv; each next voltage
    // is anchored on the smallest range not covered by the previous one.
    // For the 2150 (0.08..40 V/div) this yields {0.272, 2.72, 27.2, 136} V, partitioning
    // all 9 ranges with no overlaps missed and no sub-division deflections.
    for (int g = 0; g < (int)gainSteps.size();) {
        const double v = kAnchorDeflectionDiv * gainSteps[g];
        coveringVoltages.append(v);
        while (g < (int)gainSteps.size() && std::abs(v) > kMinDeflectionDiv * gainSteps[g]) ++g;
    }
    const int nG = (int)gainSteps.size();
    zeroIn = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    gainPtIn = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    gainPtTarget = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    pointOffsetReal = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    pointPass = QVector<QVector<int>>(channels, QVector<int>(nG, -1));
    table = QVector<QVector<QPair<double, double>>>(channels, QVector<QPair<double, double>>(nG, qMakePair(1.0, 0.0)));
    extrapolated = QVector<QVector<bool>>(channels, QVector<bool>(nG, false));
    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < nG; ++g) table[ch][g] = settings ? settings->gainCalibrationFor(unitKey, ch, g) : qMakePair(1.0, 0.0);

    auto *layout = new QVBoxLayout(this);
    auto *prompt = new QLabel(
        tr("Per-range calibration runs in two iterations. It will, per range: measure the grounded "
           "zero, then ask you to dial in a known DC voltage (covering several ranges at once) and "
           "measure it. Enter the exact voltage shown by your multimeter when prompted.\n"
           "The oscilloscope's own calibration byte is not changed; all corrections are host-side."),
        this);
    prompt->setWordWrap(true);
    layout->addWidget(prompt);

    startButton = new QPushButton(tr("Start calibration"), this);
    layout->addWidget(startButton);

    statusLabel = new QLabel(tr("Device byte (shared, untouched): %1").arg(dsoControl->getCalDataCached()), this);
    layout->addWidget(statusLabel);

    progressBar = new QProgressBar(this);
    progressBar->setRange(0, kFrames);
    progressBar->setValue(0);
    layout->addWidget(progressBar);

    resultLabel = new QLabel(this);
    resultLabel->setWordWrap(true);
    layout->addWidget(resultLabel);

    auto *buttonRow = new QHBoxLayout;
    restoreButton = new QPushButton(tr("Restore previous (device byte)"), this);
    restoreButton->setEnabled(settings && settings->calibrationFor(unitKey) >= 0);
    buttonRow->addWidget(restoreButton);
    storeButton = new QPushButton(tr("Store per-range calibration"), this);
    storeButton->setEnabled(false);
    buttonRow->addWidget(storeButton);
    closeButton = new QPushButton(tr("Close"), this);
    buttonRow->addWidget(closeButton);
    layout->addLayout(buttonRow);

    connect(dsoControl, &HantekDsoControl::calibrationProgress, this, &CalibrationDialog::onProgress);
    connect(dsoControl, &HantekDsoControl::calibrationFinished, this, &CalibrationDialog::onFinished);
    connect(dsoControl, &HantekDsoControl::calibrationFailed, this, &CalibrationDialog::onFailed);
    connect(startButton, &QPushButton::clicked, this, &CalibrationDialog::onStartClicked);
    connect(restoreButton, &QPushButton::clicked, this, &CalibrationDialog::onRestoreClicked);
    connect(storeButton, &QPushButton::clicked, this, &CalibrationDialog::onStoreClicked);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::accept);

    statusLabel->setText(tr("Ready — press “Start calibration” when both inputs are grounded (DC coupling)."));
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

double CalibrationDialog::pedBlock(double rawCentre) const {
    const double cal = dsoControl->getCalDataCached();
    if (rawCentre >= 0xFF) return rawCentre;
    return std::max(0.0, rawCentre - cal);
}

double CalibrationDialog::idealCode(int channel, int gainId, double volts) const {
    double offsetReal = pointOffsetReal[channel][gainId];
    if (std::isnan(offsetReal)) offsetReal = dsoControl->getDeviceSettings()->voltage[channel].offsetReal;
    return offsetReal * 255.0 + volts / gainSteps[gainId] * 255.0 / 8.0;
}

void CalibrationDialog::buildQueue() {
    queue.clear();
    const int nG = (int)gainSteps.size();
    for (int g = 0; g < nG; ++g) queue.append({g, 0.0, true});
    for (double v : coveringVoltages) {
        if (skippedVoltage.contains(v)) continue;
        const double effV = enteredVoltage.value(v, v);
        for (int g = 0; g < nG; ++g) {
            const double divs = std::abs(effV) / gainSteps[g];
            if (divs >= kMinDeflectionDiv && divs <= kMaxDeflectionDiv) queue.append({g, v, false});
        }
    }
    stepIndex = 0;
}

void CalibrationDialog::configureForPoint(const Point &point) {
    auto invoke = [this](void (HantekDsoControl::*fn)(int), int arg) {
        QMetaObject::invokeMethod(dsoControl, [this, fn, arg]() { (dsoControl->*fn)(arg); }, Qt::BlockingQueuedConnection);
    };
    (void)invoke;
    QMetaObject::invokeMethod(
        dsoControl,
        [this, point]() {
            for (int ch = 0; ch < channels; ++ch) {
                dsoControl->setChannelUsed(ch, true);
                dsoControl->setGain(ch, gainSteps[point.gainId]);
                dsoControl->setOffset(ch, 0.5);
                dsoControl->setCoupling(ch, Dso::Coupling::DC);
            }
        },
        Qt::BlockingQueuedConnection);
}

void CalibrationDialog::solveFromPoints() {
    // Points were collected with the *previous* table already applied in
    // convertRawDataToSamples, so measured centres are post-correction
    // codes. Solve the composite directly: want a'*in + b' == ideal.
    for (int ch = 0; ch < channels; ++ch) {
        for (int g = 0; g < gainSteps.size(); ++g) extrapolated[ch][g] = false;
        QVector<bool> hasGain(gainSteps.size(), false);
        for (int g = 0; g < gainSteps.size(); ++g) {
            const double zIn = zeroIn[ch][g], mIn = gainPtIn[ch][g], tgt = gainPtTarget[ch][g];
            if (std::isnan(zIn)) continue;
            const double zIdeal = idealCode(ch, g, 0.0);
            if (std::isnan(mIn) || std::isnan(tgt) || std::abs(mIn - zIn) < 1.0) {
                table[ch][g] = qMakePair(1.0, zIdeal - zIn);
            } else {
                const double mIdeal = idealCode(ch, g, tgt);
                const double a = (mIdeal - zIdeal) / (mIn - zIn);
                const double b = zIdeal - a * zIn;
                if (a > 0.5 && a < 2.0) { table[ch][g] = qMakePair(a, b); hasGain[g] = true; }
                else table[ch][g] = qMakePair(1.0, zIdeal - zIn);
            }
        }
        // Down-extrapolation: ranges without a gain point inherit the
        // nearest larger measured range's gain (zero term stays
        // range-local). Marked in the summary as "(extrapolated)".
        int nextMeasured = -1;
        for (int g = gainSteps.size() - 1; g >= 0; --g) {
            if (hasGain[g]) nextMeasured = g;
            else if (nextMeasured >= 0 && !std::isnan(zeroIn[ch][g])) {
                table[ch][g].first = table[ch][nextMeasured].first;
                extrapolated[ch][g] = true;
            }
        }
    }
}

void CalibrationDialog::installTable() {
    std::vector<std::vector<QPair<double, double>>> t;
    for (int ch = 0; ch < channels; ++ch) {
        std::vector<QPair<double, double>> row;
        for (int g = 0; g < gainSteps.size(); ++g) row.push_back(table[ch][g]);
        t.push_back(row);
    }
    QMetaObject::invokeMethod(dsoControl, [this, t]() { dsoControl->setGainCalibrationTable(t); },
                              Qt::BlockingQueuedConnection);
}

QString CalibrationDialog::summaryText() const {
    QString out;
    for (int ch = 0; ch < channels; ++ch) {
        out += tr("CH%1:").arg(ch + 1);
        for (int g = 0; g < gainSteps.size(); ++g) {
            const auto &[a, b] = table[ch][g];
            out += tr(" %1V/div a=%2 b=%3%4;")
                         .arg(gainSteps[g]).arg(a, 0, 'f', 4).arg(b, 0, 'f', 2)
                         .arg(extrapolated[ch][g] ? tr(" (extrapolated)") : QString());
        }
        out += "\n";
    }
    return out;
}

void CalibrationDialog::advanceStep() {
    if (stepIndex >= (size_t)queue.size()) {
        solveFromPoints();
        installTable();
        if (pass == 0) {
            pass = 1;
            statusLabel->setText(tr("Iteration 1 complete; re-measuring to close gain/offset residuals…"));
            buildQueue();
            advanceStep();
            return;
        }
        procedureDone = true;
        measuring = false;
        statusLabel->setText(tr("Measurement complete — nothing stored yet."));
        resultLabel->setText(summaryText());
        storeButton->setEnabled(true);
        startButton->setEnabled(true);
        storeButton->setFocus();
        return;
    }

    const Point &point = queue[stepIndex];
    configureForPoint(point);

    if (!point.zero && !enteredVoltage.contains(point.targetV) && !skippedVoltage.contains(point.targetV)) {
        // Pre-filled with the nominal voltage; edit to the exact
        // multimeter reading, or Cancel to skip this voltage entirely
        // (its ranges then keep zero-only correction + extrapolation).
        bool ok = false;
        const double v = QInputDialog::getDouble(
            this, tr("Calibration voltage"),
            tr("Dial in approx. %1 V DC on both channels. Enter the exact value your "
               "multimeter shows at the scope input, or Cancel to skip this voltage:")
                .arg(point.targetV),
            point.targetV, -160.0, 160.0, 4, &ok);
        if (!ok) {
            skippedVoltage.insert(point.targetV);
            // Drop the rest of this voltage's block from the queue.
            while (stepIndex < queue.size() && !queue[stepIndex].zero &&
                   queue[stepIndex].targetV == point.targetV)
                ++stepIndex;
            advanceStep();
            return;
        }
        enteredVoltage[point.targetV] = v;
        // The entered value may differ from nominal: only run ranges
        // whose deflection window actually supports it.
        {
            QVector<Point> kept;
            for (size_t i = stepIndex; i < queue.size(); ++i) {
                const Point &q = queue[i];
                if (!q.zero && q.targetV == point.targetV) {
                    const double divs = std::abs(v) / gainSteps[q.gainId];
                    if (divs < kMinDeflectionDiv || divs > kMaxDeflectionDiv) continue;
                }
                kept.append(q);
            }
            queue.resize(stepIndex);
            queue.append(kept);
        }
    }
    if (!point.zero && skippedVoltage.contains(point.targetV)) { advanceStep(); return; }

    for (int ch = 0; ch < channels; ++ch)
        pointOffsetReal[ch][point.gainId] = dsoControl->getDeviceSettings()->voltage[ch].offsetReal;

    statusLabel->setText(point.zero
                             ? tr("Pass %1 — %2 V/div: measuring grounded zero…").arg(pass + 1).arg(gainSteps[point.gainId])
                             : tr("Pass %1 — %2 V/div: measuring %3 V…")
                                   .arg(pass + 1).arg(gainSteps[point.gainId]).arg(enteredVoltage[point.targetV]));
    measuring = true;
    QMetaObject::invokeMethod(dsoControl, "measureCalibrationPoint", Qt::QueuedConnection, Q_ARG(int, kFrames));
}

void CalibrationDialog::onStartClicked() {
    if (measuring) return;
    procedureDone = false;
    pass = 0;
    stepIndex = 0;
    enteredVoltage.clear();
    skippedVoltage.clear();
    const int nG = (int)gainSteps.size();
    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < nG; ++g) {
            zeroIn[ch][g] = std::nan("");
            gainPtIn[ch][g] = std::nan("");
            gainPtTarget[ch][g] = std::nan("");
            pointOffsetReal[ch][g] = std::nan("");
            pointPass[ch][g] = -1;
            extrapolated[ch][g] = false;
        }
    buildQueue(); // zeros first, then one block per nominal covering voltage
    startButton->setEnabled(false);
    storeButton->setEnabled(false);
    measuring = true;
    advanceStep();
}

void CalibrationDialog::onProgress(int framesDone, int framesTotal, double centreCh1, double centreCh2, int) {
    progressBar->setMaximum(framesTotal);
    progressBar->setValue(framesDone);
    resultLabel->setText(tr("Frame %1/%2 — CH1 centre %3, CH2 centre %4 codes")
                             .arg(framesDone).arg(framesTotal)
                             .arg(centreCh1, 0, 'f', 2).arg(centreCh2, 0, 'f', 2));
}

void CalibrationDialog::onFinished(int, int, double centreCh1, double centreCh2) {
    progressBar->setValue(progressBar->maximum());
    if (!procedureDone && stepIndex < (size_t)queue.size()) {
        const Point &point = queue[stepIndex++];
        const int g = point.gainId;
        const double centres[2] = {centreCh1, centreCh2};
        for (int ch = 0; ch < channels; ++ch) {
            // Centres are raw device codes. Map them through the
            // pedestal block and the table installed during this pass
            // (identity on pass 0) into the solver's input space.
            const double in = table[ch][g].first * pedBlock(centres[ch]) + table[ch][g].second;
            if (point.zero) zeroIn[ch][g] = in;
            else { gainPtIn[ch][g] = in; gainPtTarget[ch][g] = enteredVoltage[point.targetV]; pointPass[ch][g] = pass; }
        }
        advanceStep();
    }
}

void CalibrationDialog::onFailed(const QString &message) {
    measuring = false;
    statusLabel->setText(message);
    resultLabel->clear();
    storeButton->setEnabled(false);
    startButton->setEnabled(true);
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
        statusLabel->setText(tr("Previous device calibration %1 restored and verified.").arg(previous));
    } else {
        QMessageBox::warning(this, tr("Restore previous calibration"),
                             tr("Couldn't restore the previous calibration on the oscilloscope."));
    }
}

void CalibrationDialog::onStoreClicked() {
    if (QMessageBox::question(this, tr("Store per-range calibration"),
                                tr("Store the per-range host-side calibration for this unit? "
                                   "Exported and displayed voltages will use it immediately.")) != QMessageBox::Yes)
        return;
    if (settings) {
        for (int ch = 0; ch < channels; ++ch)
            for (int g = 0; g < gainSteps.size(); ++g)
                settings->setGainCalibrationFor(unitKey, ch, g, table[ch][g].first, table[ch][g].second);
    }
    statusLabel->setText(tr("Per-range calibration stored for this unit."));
    storeButton->setEnabled(false);
}
