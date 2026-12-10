// SPDX-License-Identifier: GPL-2.0+

#include "calibrationdialog.h"
#include "controlsettings.h"
#include "hantekdsocontrol.h"
#include "dsomodel.h"
#include "settings.h"
#include "usb/usbdevice.h"
#include "utils/printutils.h"
#include "viewconstants.h"

#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

#include <cmath>
#include <QDebug>

namespace {
constexpr int kFrames = 16;
/// A range "supports" a voltage when the deflection is between these
/// bounds (divisions): enough signal to fit gain, not on the rails
/// (half-screen = 4 divs).
constexpr double kMinDeflectionDiv = 0.5;
constexpr double kMaxDeflectionDiv = 3.5;
/// Covering voltages sit just below the full scale of the first range
/// they calibrate: this fraction of that range's 4-div half-screen span.
constexpr double kFullScaleFraction = 0.85;
} // namespace

CalibrationDialog::CalibrationDialog(HantekDsoControl *dsoControl, DsoSettings *settings, const QString &unitKey,
                                     QWidget *parent)
    : QDialog(parent), dsoControl(dsoControl), settings(settings), unitKey(unitKey) {
    setWindowTitle(tr("Calibrate DSO-2150 (per range)"));
    setModal(true);

    const auto *spec = dsoControl->getDevice()->getModel()->spec();
    channels = (int)spec->channels;
    for (const auto &g : spec->gain) gainSteps.append(g.gainSteps);
    // Presented ranges (what the user sees in the UI, V/div) drive the
    // suggested voltages: just below each range's full scale
    // (0.85 * 4 divs * V/div), deduplicated via the covering walk.
    const std::vector<double> &uiSteps = settings->scope.gainSteps;
    for (int i = 0; i < (int)uiSteps.size();) {
        const double v = kFullScaleFraction * 4.0 * uiSteps[i];
        coveringVoltages.append(v);
        while (i < (int)uiSteps.size() && std::abs(v) > kMinDeflectionDiv * uiSteps[i]) ++i;
    }
    const int nG = (int)gainSteps.size();
    zeroIn = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    gainPtIn = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    gainPtTarget = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    pointOffsetReal = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    table = QVector<QVector<QPair<double, double>>>(channels, QVector<QPair<double, double>>(nG, qMakePair(1.0, 0.0)));
    extrapolated = QVector<QVector<bool>>(channels, QVector<bool>(nG, false));
    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < nG; ++g)
            table[ch][g] = settings ? settings->gainCalibrationFor(unitKey, ch, g) : qMakePair(1.0, 0.0);
    qDebug() << "calib dialog ctor key" << unitKey << "loaded ch1 g5 a" << table[1][5].first << "b" << table[1][5].second;

    auto *layout = new QVBoxLayout(this);
    auto *prompt = new QLabel(
        tr("Per-range calibration, two iterations. Every step shows what to prepare first; "
           "nothing is measured until you press OK. The oscilloscope's own calibration byte "
           "is not changed — all corrections are host-side, per channel and range."),
        this);
    prompt->setWordWrap(true);
    layout->addWidget(prompt);

    stepLabel = new QLabel(this);
    stepLabel->setWordWrap(true);
    layout->addWidget(stepLabel);

    voltageEdit = new QDoubleSpinBox(this);
    voltageEdit->setDecimals(4);
    voltageEdit->setRange(-160.0, 160.0);
    voltageEdit->setSuffix(tr(" V"));
    voltageEdit->hide();
    layout->addWidget(voltageEdit);

    auto *stepRow = new QHBoxLayout;
    stepOkButton = new QPushButton(tr("OK — measure"), this);
    stepOkButton->setEnabled(false);
    stepSkipButton = new QPushButton(tr("Skip this voltage"), this);
    stepSkipButton->setEnabled(false);
    stepRow->addWidget(stepOkButton);
    stepRow->addWidget(stepSkipButton);
    stepRow->addStretch();
    layout->addLayout(stepRow);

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
    startButton = new QPushButton(tr("Start calibration"), this);
    buttonRow->addWidget(startButton);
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
    connect(stepOkButton, &QPushButton::clicked, this, &CalibrationDialog::onStepOk);
    connect(stepSkipButton, &QPushButton::clicked, this, &CalibrationDialog::onStepSkip);
    connect(restoreButton, &QPushButton::clicked, this, &CalibrationDialog::onRestoreClicked);
    connect(storeButton, &QPushButton::clicked, this, &CalibrationDialog::onStoreClicked);
    connect(closeButton, &QPushButton::clicked, this, &QDialog::accept);

    statusLabel->setText(tr("Ready — press “Start calibration”, then follow the step instructions."));
    startButton->setFocus();
}

CalibrationDialog::~CalibrationDialog() {
    disconnect(dsoControl, &HantekDsoControl::calibrationProgress, this, &CalibrationDialog::onProgress);
    disconnect(dsoControl, &HantekDsoControl::calibrationFinished, this, &CalibrationDialog::onFinished);
    disconnect(dsoControl, &HantekDsoControl::calibrationFailed, this, &CalibrationDialog::onFailed);
    if (state == State::Measuring) dsoControl->cancelCalibration();
}

void CalibrationDialog::reject() {
    if (state == State::Measuring) dsoControl->cancelCalibration();
    state = State::Idle;
    QDialog::reject();
}

QString CalibrationDialog::rangeLabel(int gainId) const {
    const double uiStep = gainId < (int)settings->scope.gainSteps.size()
                              ? settings->scope.gainSteps[gainId]
                              : gainSteps[gainId];
    return tr("±%1 range").arg(valueToString(uiStep * DIVS_VOLTAGE / 2.0, UNIT_VOLTS, 0));
}

QString CalibrationDialog::formatVolts(double v) {
    const double a = std::abs(v);
    if (a > 0 && a < 0.001) return tr("%1 mV").arg(v * 1000.0, 0, 'f', 1);
    if (a > 0 && a < 1.0) return tr("%1 mV").arg(v * 1000.0, 0, 'f', 0);
    return tr("%1 V").arg(v, 0, 'f', 3);
}

double CalibrationDialog::pedBlock(double rawCentre) const {
    const double cal = dsoControl->getCalDataCached();
    if (rawCentre >= 0xFF) return rawCentre;
    return std::max(0.0, rawCentre - cal);
}

double CalibrationDialog::idealCode(int channel, int gainId, double volts) const {
    double offsetReal = pointOffsetReal[channel][gainId];
    if (std::isnan(offsetReal)) offsetReal = dsoControl->getDeviceSettings()->voltage[channel].offsetReal;
    // Model gainSteps are V per screen height (8 divs); the conversion is
    // volts = (code/255 - offsetReal) * gainStep, hence code = offsetReal*255
    // + volts/gainStep*255. (Dividing by 8 again here inflated gain fits 8x.)
    return offsetReal * 255.0 + volts / gainSteps[gainId] * 255.0;
}

void CalibrationDialog::buildQueue() {
    queue.clear();
    const int nG = (int)gainSteps.size();
    for (int g = 0; g < nG; ++g) queue.append({g, 0.0, true});
    const std::vector<double> &uiSteps = settings->scope.gainSteps;
    for (double v : coveringVoltages) {
        if (skippedVoltage.contains(v)) continue;
        const double effV = enteredVoltage.value(v, v);
        for (int g = 0; g < nG && g < (int)uiSteps.size(); ++g) {
            const double divs = std::abs(effV) / uiSteps[g];
            if (divs >= kMinDeflectionDiv && divs <= kMaxDeflectionDiv) queue.append({g, v, false});
        }
    }
    stepIndex = 0;
}

void CalibrationDialog::configureForPoint(const Point &point) {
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
    for (int ch = 0; ch < channels; ++ch) {
        for (int g = 0; g < gainSteps.size(); ++g) extrapolated[ch][g] = false;
        QVector<bool> hasGain(gainSteps.size(), false);
        QVector<double> pedCentre(gainSteps.size(), std::nan(""));
        for (int g = 0; g < gainSteps.size(); ++g) {
            const double zIn = zeroIn[ch][g], mIn = gainPtIn[ch][g], tgt = gainPtTarget[ch][g];
            if (std::isnan(zIn)) continue;
            const double zIdeal = idealCode(ch, g, 0.0);
            // Centres were mapped through the currently installed table
            // (aOld,bOld) in onFinished(); the solve yields a correction
            // *relative* to that input space. Compose it with the old
            // table — the application applies a single affine map to
            // pedestal-blocked codes, so (a,b) alone would discard
            // (aOld,bOld) and leave a zero error of about -a*bOld,
            // worst on the channel with the largest offset.
            const double aOld = table[ch][g].first;
            if (aOld != 0.0) pedCentre[g] = (zIn - table[ch][g].second) / aOld;
            const double bOld = table[ch][g].second;
            double a = 1.0;
            double b = zIdeal - zIn;
            bool gainOk = false;
            if (!std::isnan(mIn) && !std::isnan(tgt) && std::abs(mIn - zIn) >= 1.0) {
                const double mIdeal = idealCode(ch, g, tgt);
                const double aRel = (mIdeal - zIdeal) / (mIn - zIn);
                if (aRel > 0.5 && aRel < 2.0) {
                    a = aRel;
                    b = zIdeal - aRel * zIn;
                    gainOk = true;
                }
            }
            table[ch][g] = qMakePair(a * aOld, a * bOld + b);
            qDebug() << "calib solve ch" << ch << "g" << g << "zIn" << zIn << "zIdeal" << zIdeal
                     << "offReal" << pointOffsetReal[ch][g] << "-> a" << table[ch][g].first
                     << "b" << table[ch][g].second;
            if (gainOk) hasGain[g] = true;
        }
        int nextMeasured = -1;
        for (int g = gainSteps.size() - 1; g >= 0; --g) {
            if (hasGain[g]) nextMeasured = g;
            else if (nextMeasured >= 0 && !std::isnan(zeroIn[ch][g]) && !std::isnan(pedCentre[g])) {
                // Inherit the gain factor, but re-anchor b so the zero
                // stays exact under the new a: b was solved for a=1, and
                // applying a!=1 with that b shifts the zero by (a-1)*centre
                // (~23 codes here -> hundreds of mV at wide ranges).
                const double aExtrap = table[ch][nextMeasured].first;
                table[ch][g].first = aExtrap;
                table[ch][g].second = idealCode(ch, g, 0.0) - aExtrap * pedCentre[g];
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
            out += tr(" %1 a=%2 b=%3%4;")
                         .arg(rangeLabel(g))
                         .arg(a, 0, 'f', 4).arg(b, 0, 'f', 2)
                         .arg(extrapolated[ch][g] ? tr(" (extrapolated)") : QString());
        }
        out += "\n";
    }
    return out;
}

/// Present prep instructions for the next input-state group and wait
/// for OK. Touches nothing on the device. A group is a run of queued
/// points sharing one input preparation (grounded, or one voltage);
/// all its ranges measure back-to-back after a single OK.
void CalibrationDialog::presentGroup() {
    stepOkButton->setEnabled(false);
    stepSkipButton->setEnabled(false);
    voltageEdit->hide();

    if (stepIndex >= (size_t)queue.size()) {
        solveFromPoints();
        installTable();
        if (pass == 0) {
            pass = 1;
            buildQueue();
            statusLabel->setText(tr("Iteration 1 solved and installed. Iteration 2 re-measures "
                                    "everything to close gain/offset residuals."));
            if (!queue.isEmpty()) { presentGroup(); return; }
        }
        state = State::Done;
        procedureDone = true;
        statusLabel->setText(tr("Measurement complete — nothing stored yet. Review, then store."));
        resultLabel->setText(summaryText());
        stepLabel->setText(tr("All steps done."));
        storeButton->setEnabled(true);
        startButton->setEnabled(true);
        storeButton->setFocus();
        return;
    }

    const Point &point = queue[stepIndex];
    progressBar->setValue(0);

    // Collect the group: consecutive points with the same preparation.
    QStringList rangeNames;
    for (size_t i = stepIndex; i < queue.size(); ++i) {
        const Point &q = queue[i];
        if (q.zero != point.zero) break;
        if (!q.zero && q.targetV != point.targetV) break;
        rangeNames.append(rangeLabel(q.gainId));
    }
    const QString ranges = rangeNames.join(QStringLiteral(", "));

    if (point.zero) {
        stepLabel->setText(
            tr("Pass %1 — grounded zero:\n"
               "Prepare: disconnect both inputs (or fit GND leads), coupling DC.\n"
               "Then press OK; the scope will sweep these ranges and measure the grounded zero "
               "on each: %2.")
                .arg(pass + 1).arg(ranges));
    } else if (enteredVoltage.contains(point.targetV)) {
        stepLabel->setText(
            tr("Pass %1 — %2:\n"
               "Prepare: keep %3 applied on both channels (already dialled in).\n"
               "Then press OK to measure these ranges at that voltage: %4.")
                .arg(pass + 1).arg(formatVolts(enteredVoltage[point.targetV]))
                .arg(formatVolts(enteredVoltage[point.targetV])).arg(ranges));
    } else {
        const double uiStep = (point.gainId < (int)settings->scope.gainSteps.size()
                                   ? settings->scope.gainSteps[point.gainId]
                                   : gainSteps[point.gainId]);
        stepLabel->setText(
            tr("Pass %1 — %2:\n"
               "Prepare: dial in approx. %3 DC on both channels (just below the %4 full "
               "scale, ±%5) and check it on your multimeter at the scope input.\n"
               "Enter the exact measured voltage below (pre-filled), then press OK to sweep "
               "these ranges: %6 — or Skip this voltage.")
                .arg(pass + 1)
                .arg(formatVolts(point.targetV))
                .arg(formatVolts(point.targetV))
                .arg(rangeLabel(point.gainId))
                .arg(formatVolts(uiStep * 4.0))
                .arg(ranges));
        voltageEdit->setValue(point.targetV);
        voltageEdit->show();
        stepSkipButton->setEnabled(true);
    }
    state = State::AwaitingOk;
    stepOkButton->setEnabled(true);
    stepOkButton->setFocus();
}

/// Measure the point at stepIndex (same input preparation as the group
/// the user just OK'd). No prompting happens here.
void CalibrationDialog::measureNextInGroup() {
    if (stepIndex >= (size_t)queue.size()) { presentGroup(); return; }
    const Point point = queue[stepIndex];
    configureForPoint(point);
    // offsetReal is snapshotted in the control thread at measure time
    // (see onFinished) — reading the settings struct here would race it.
    state = State::Measuring;
    stepOkButton->setEnabled(false);
    stepSkipButton->setEnabled(false);
    voltageEdit->hide();
    statusLabel->setText(tr("Measuring %1…").arg(rangeLabel(point.gainId)));
    QMetaObject::invokeMethod(dsoControl, "measureCalibrationPoint", Qt::QueuedConnection, Q_ARG(int, kFrames));
}

void CalibrationDialog::onStepOk() {
    if (state != State::AwaitingOk || stepIndex >= (size_t)queue.size()) return;
    Point point = queue[stepIndex];

    if (!point.zero && !enteredVoltage.contains(point.targetV)) {
        const double v = voltageEdit->value();
        enteredVoltage[point.targetV] = v;
        // Only run ranges whose deflection window supports the exact value.
        const std::vector<double> &uiSteps = settings->scope.gainSteps;
        QVector<Point> kept;
        for (size_t i = stepIndex; i < queue.size(); ++i) {
            const Point &q = queue[i];
            if (!q.zero && q.targetV == point.targetV) {
                const double step = q.gainId < (int)uiSteps.size() ? uiSteps[q.gainId] : gainSteps[q.gainId];
                const double divs = std::abs(v) / step;
                if (divs < kMinDeflectionDiv || divs > kMaxDeflectionDiv) continue;
            }
            kept.append(q);
        }
        queue.resize(stepIndex);
        queue.append(kept);
        if (stepIndex >= (size_t)queue.size()) { presentGroup(); return; }
        point = queue[stepIndex];
    }
    measureNextInGroup();
}

void CalibrationDialog::onStepSkip() {
    if (state != State::AwaitingOk || stepIndex >= (size_t)queue.size()) return;
    const Point &point = queue[stepIndex];
    if (point.zero) return;
    skippedVoltage.insert(point.targetV);
    // Drop this voltage's remaining queued points; present the next
    // group (which waits for OK again — skipping never auto-starts).
    while (stepIndex < queue.size() && !queue[stepIndex].zero &&
           queue[stepIndex].targetV == point.targetV)
        ++stepIndex;
    presentGroup();
}

void CalibrationDialog::onStartClicked() {
    if (state == State::Measuring || state == State::AwaitingOk) return;
    procedureDone = false;
    pass = 0;
    enteredVoltage.clear();
    skippedVoltage.clear();
    const int nG = (int)gainSteps.size();
    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < nG; ++g) {
            zeroIn[ch][g] = std::nan("");
            gainPtIn[ch][g] = std::nan("");
            gainPtTarget[ch][g] = std::nan("");
            pointOffsetReal[ch][g] = std::nan("");
            extrapolated[ch][g] = false;
        }
    buildQueue();
    startButton->setEnabled(false);
    storeButton->setEnabled(false);
    presentGroup();
}

void CalibrationDialog::onProgress(int framesDone, int framesTotal, double centreCh1, double centreCh2, int) {
    progressBar->setMaximum(framesTotal);
    progressBar->setValue(framesDone);
    resultLabel->setText(tr("Frame %1/%2 — CH1 centre %3, CH2 centre %4 codes")
                             .arg(framesDone).arg(framesTotal)
                             .arg(centreCh1, 0, 'f', 2).arg(centreCh2, 0, 'f', 2));
}

void CalibrationDialog::onFinished(int, int, double centreCh1, double centreCh2, double offsetRealCh1,
                                   double offsetRealCh2) {
    progressBar->setValue(progressBar->maximum());
    if (state != State::Measuring || stepIndex >= (size_t)queue.size()) return;
    const Point point = queue[stepIndex++];
    const int g = point.gainId;
    const double centres[2] = {centreCh1, centreCh2};
    const double offsets[2] = {offsetRealCh1, offsetRealCh2};
    for (int ch = 0; ch < channels; ++ch) pointOffsetReal[ch][g] = offsets[ch];
    for (int ch = 0; ch < channels; ++ch) {
        const double in = table[ch][g].first * pedBlock(centres[ch]) + table[ch][g].second;
        qDebug() << "calib pt ch" << ch << "g" << g << (point.zero ? "zero" : "gain") << "rawCentre" << centres[ch]
                 << "ped" << pedBlock(centres[ch]) << "in" << in << "offRealSnap" << offsets[ch];
        if (point.zero) zeroIn[ch][g] = in;
        else { gainPtIn[ch][g] = in; gainPtTarget[ch][g] = enteredVoltage[point.targetV]; }
    }
    // Same input preparation as the point just measured? Continue the
    // sweep without prompting; only an input change prompts again.
    if (stepIndex < (size_t)queue.size()) {
        const Point &next = queue[stepIndex];
        const bool sameGroup = (point.zero == next.zero) &&
                               (next.zero || point.targetV == next.targetV) &&
                               (next.zero || enteredVoltage.contains(next.targetV));
        if (sameGroup) { measureNextInGroup(); return; }
    }
    presentGroup();
}

void CalibrationDialog::onFailed(const QString &message) {
    state = State::Idle;
    statusLabel->setText(message);
    resultLabel->clear();
    stepOkButton->setEnabled(false);
    stepSkipButton->setEnabled(false);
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
