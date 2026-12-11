// SPDX-License-Identifier: GPL-2.0+

#include "calibrationdialog.h"
#include "controlsettings.h"
#include "hantekdsocontrol.h"
#include "dsomodel.h"
#include "settings.h"
#include "usb/usbdevice.h"
#include "viewconstants.h"
#include "utils/printutils.h"
#include "viewconstants.h"

#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <QDebug>

namespace {
/// Frames pooled per point. 48 frames ≈ 8x the samples of the old 16:
/// frame time at the smallest record is sub-second, so this costs a
/// few seconds per point and buys sqrt(3) on top of the robust
/// estimator, plus a meaningful standard-error estimate.
constexpr int kFrames = 48;
/// A range "supports" a voltage when the deflection is between these
/// bounds (divisions): enough signal to fit gain, not on the rails
/// (half-screen = 4 divs).
constexpr double kMinDeflectionDiv = 0.5;
constexpr double kMaxDeflectionDiv = 3.5;
/// Covering voltages sit just below the full scale of the first range
/// they calibrate: this fraction of that range's 4-div half-screen span.
constexpr double kFullScaleFraction = 0.85;
/// Bias-probe sweep: DC bias in divs from centre. +-3 div is the
/// reliable travel (full +-4 div near the DAC ends measured
/// unreliably on the 2150); +-4 is deliberately excluded.
constexpr int kBiasProbeDivs[] = {-3, -2, -1, 0, 1, 2, 3};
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
    // suggested voltages: one anchor per range, just below its full
    // scale (0.85 * 4 divs * V/div). Every range is fitted at ~3.4 divs
    // deflection from its own prompt instead of sharing a voltage with
    // neighbours at 1.7/0.7 divs. Wider ranges additionally measure at
    // the smaller anchors when inside the deflection window.
    const std::vector<double> &uiSteps = settings->scope.gainSteps;
    for (double step : uiSteps) coveringVoltages.append(kFullScaleFraction * 4.0 * step);
    const int nG = (int)gainSteps.size();
    zeroPed = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    zeroRefPed = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    gainPtPed = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    gainPtTarget = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    pointOffsetReal = QVector<QVector<double>>(channels, QVector<double>(nG, std::nan("")));
    const int nBiasSlots = (int)(sizeof(kBiasProbeDivs) / sizeof(kBiasProbeDivs[0]));
    biasProbePed = QVector<QVector<QVector<double>>>(
        channels, QVector<QVector<double>>(nG, QVector<double>(nBiasSlots, std::nan(""))));
    biasProbeOffsetReal = biasProbePed;
    biasVoltPed = biasProbePed;
    biasVoltOffsetReal = biasProbePed;
    biasTable = QVector<QVector<QVector<DsoSettings::BiasKnot>>>(
        channels, QVector<QVector<DsoSettings::BiasKnot>>(nG));
    biasDraft = biasTable;
    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < nG; ++g) {
            biasTable[ch][g] = settings ? settings->biasCalibrationFor(unitKey, ch, g) : QVector<DsoSettings::BiasKnot>{};
            biasDraft[ch][g] = biasTable[ch][g];
        }
    table = QVector<QVector<QPair<double, double>>>(channels, QVector<QPair<double, double>>(nG, qMakePair(1.0, 0.0)));
    extrapolated = QVector<QVector<bool>>(channels, QVector<bool>(nG, false));
    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < nG; ++g)
            table[ch][g] = settings ? settings->gainCalibrationFor(unitKey, ch, g) : qMakePair(1.0, 0.0);

    auto *layout = new QVBoxLayout(this);
    auto *prompt = new QLabel(
        tr("Per-range host-side calibration, in five independent sections. "
           "Every step shows what to prepare first; nothing is measured until you press OK. "
           "The oscilloscope's own calibration byte is not changed by offset/gain calibration. "
           "After each section you preview the draft at your previous scope settings and "
           "decide whether to save it."),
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

    auto *stepColumn = new QVBoxLayout;
    stepOkButton = new QPushButton(tr("OK — measure"), this);
    stepOkButton->setEnabled(false);
    stepSkipButton = new QPushButton(tr("Skip this voltage"), this);
    stepSkipButton->setEnabled(false);
    stepColumn->addWidget(stepOkButton);
    stepColumn->addWidget(stepSkipButton);
    layout->addLayout(stepColumn);

    statusLabel = new QLabel(tr("Device byte (shared, untouched): %1").arg(dsoControl->getCalDataCached()), this);
    layout->addWidget(statusLabel);

    progressBar = new QProgressBar(this);
    progressBar->setRange(0, kFrames);
    progressBar->setValue(0);
    layout->addWidget(progressBar);

    resultLabel = new QLabel(this);
    resultLabel->setWordWrap(true);
    layout->addWidget(resultLabel);

    sectionWidget = new QWidget(this);
    auto *sectionColumn = new QVBoxLayout(sectionWidget);
    sectionColumn->setContentsMargins(0, 0, 0, 0);
    resetButton = new QPushButton(tr("1) Reset to factory defaults"), this);
    offsetButton = new QPushButton(tr("2) Offset calibration"), this);
    gainButton = new QPushButton(tr("3) Gain calibration"), this);
    pointGainButton = new QPushButton(tr("4) Gain point (current range)"), this);
    biasButton = new QPushButton(tr("5) Bias calibration"), this);
    sectionColumn->addWidget(resetButton);
    sectionColumn->addWidget(offsetButton);
    sectionColumn->addWidget(gainButton);
    sectionColumn->addWidget(pointGainButton);
    sectionColumn->addWidget(biasButton);
    layout->addWidget(sectionWidget);

    auto *buttonColumn = new QVBoxLayout;
    restoreButton = new QPushButton(tr("Restore previous (device byte)"), this);
    restoreButton->setEnabled(settings && settings->calibrationFor(unitKey) >= 0);
    buttonColumn->addWidget(restoreButton);
    storeButton = new QPushButton(tr("Save calibration"), this);
    storeButton->setEnabled(false);
    storeButton->hide();
    buttonColumn->addWidget(storeButton);
    closeButton = new QPushButton(tr("Close"), this);
    buttonColumn->addWidget(closeButton);
    layout->addLayout(buttonColumn);

    // Vertically stacked layout (text + buttons): keep the dialog
    // narrow instead of stretching to the widest button row.
    setMinimumWidth(360);

    connect(dsoControl, &HantekDsoControl::calibrationProgress, this, &CalibrationDialog::onProgress);
    connect(dsoControl, &HantekDsoControl::calibrationFinished, this, &CalibrationDialog::onFinished);
    connect(dsoControl, &HantekDsoControl::calibrationFailed, this, &CalibrationDialog::onFailed);
    connect(resetButton, &QPushButton::clicked, this, &CalibrationDialog::onResetClicked);
    connect(offsetButton, &QPushButton::clicked, this, &CalibrationDialog::onOffsetClicked);
    connect(gainButton, &QPushButton::clicked, this, &CalibrationDialog::onGainClicked);
    connect(pointGainButton, &QPushButton::clicked, this, &CalibrationDialog::onPointGainClicked);
    connect(biasButton, &QPushButton::clicked, this, &CalibrationDialog::onBiasClicked);
    connect(stepOkButton, &QPushButton::clicked, this, &CalibrationDialog::onStepOk);
    connect(stepSkipButton, &QPushButton::clicked, this, &CalibrationDialog::onStepSkip);
    connect(restoreButton, &QPushButton::clicked, this, &CalibrationDialog::onRestoreClicked);
    connect(storeButton, &QPushButton::clicked, this, &CalibrationDialog::onSaveClicked);
    connect(closeButton, &QPushButton::clicked, this, &CalibrationDialog::onCloseClicked);

    // Open on the section list: per-step controls appear only while a
    // section is running.
    stepOkButton->hide();
    stepSkipButton->hide();
    progressBar->hide();
    statusLabel->setText(tr("Ready — choose a section, then follow its step instructions."));
    showSectionList();
}

CalibrationDialog::~CalibrationDialog() {
    disconnect(dsoControl, &HantekDsoControl::calibrationProgress, this, &CalibrationDialog::onProgress);
    disconnect(dsoControl, &HantekDsoControl::calibrationFinished, this, &CalibrationDialog::onFinished);
    disconnect(dsoControl, &HantekDsoControl::calibrationFailed, this, &CalibrationDialog::onFailed);
    if (state == State::Measuring) dsoControl->cancelCalibration();
    if (!previewSaved) discardUnsavedDraft();
}

void CalibrationDialog::reject() {
    if (state == State::Measuring) dsoControl->cancelCalibration();
    if (!previewSaved) discardUnsavedDraft();
    state = State::Idle;
    QDialog::reject();
}

void CalibrationDialog::onCloseClicked() {
    if (state == State::Measuring) dsoControl->cancelCalibration();
    if (!previewSaved) discardUnsavedDraft();
    accept();
}

void CalibrationDialog::discardUnsavedDraft() {
    // Nothing was saved for this preview: reinstall the stored table
    // so the trace behind us goes back to the saved calibration.
    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < (int)gainSteps.size(); ++g)
            table[ch][g] = settings ? settings->gainCalibrationFor(unitKey, ch, g) : qMakePair(1.0, 0.0);
    if (settings)
        for (int ch = 0; ch < channels; ++ch)
            for (int g = 0; g < (int)gainSteps.size(); ++g)
                biasDraft[ch][g] = settings->biasCalibrationFor(unitKey, ch, g);
    installTable();
    installBiasTable();
    restorePreviousMode();
    previewSaved = true;
    storeButton->setEnabled(false);
}

void CalibrationDialog::setSectionButtonsEnabled(bool enabled) {
    resetButton->setEnabled(enabled);
    offsetButton->setEnabled(enabled);
    gainButton->setEnabled(enabled);
    pointGainButton->setEnabled(enabled);
    biasButton->setEnabled(enabled);
}

void CalibrationDialog::hideSectionList() {
    sectionWidget->hide();
    storeButton->hide();
    stepLabel->clear();
    resultLabel->clear();
    stepOkButton->show();
    stepSkipButton->show();
    progressBar->show();
    voltageEdit->hide();
}

void CalibrationDialog::showSectionList() {
    // Back to the entry list shown when the dialog opened. An unsaved
    // preview keeps its Save button visible; its draft stays installed
    // until saved, discarded (section change / close), or replaced.
    state = State::Idle;
    sectionWidget->show();
    setSectionButtonsEnabled(true);
    stepOkButton->hide();
    stepSkipButton->hide();
    voltageEdit->hide();
    progressBar->hide();
    resultLabel->clear();
    stepLabel->setText(tr("Choose a section: reset to factory defaults, offset "
                          "calibration, gain calibration, gain point for the "
                          "currently selected range, or bias calibration."));
    storeButton->setVisible(!previewSaved);
    storeButton->setEnabled(!previewSaved);
    resultLabel->setText(summaryText());
    offsetButton->setFocus();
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
    if (phase == Phase::Offset || gainStage == GainStage::ZeroRef || gainStage == GainStage::ZeroAgain) {
        for (int g = 0; g < nG; ++g) queue.append({g, 0.0, true});
        stepIndex = 0;
        return;
    }
    const std::vector<double> &uiSteps = settings->scope.gainSteps;
    if (phase == Phase::Bias) {
        // Automated full pass: every range x every bias step. Stage
        // Nominal applies one dialled non-zero voltage first (gain-
        // at-bias); stage Grounded re-measures the zero under the
        // same DAC conditions. Points run back-to-back after each OK.
        const bool nominalStage = biasStage == BiasStage::Nominal;
        for (int g = 0; g < nG; ++g)
            for (int divs : kBiasProbeDivs)
                queue.append({g, nominalStage ? biasNominalV : 0.0, !nominalStage, divs});
        stepIndex = 0;
        return;
    }
    if (phase == Phase::PointGain) {
        // One shared voltage for both channels: near the full scale of
        // the widest current range. One point per channel, each
        // configured at that channel's own current range
        // (configureForPoint honours currentGainIds for this phase).
        double v = 0.0;
        for (int g : currentGainIds)
            if (g >= 0 && g < nG && g < (int)uiSteps.size())
                v = std::max(v, kFullScaleFraction * 4.0 * uiSteps[g]);
        for (int ch = 0; ch < channels; ++ch) {
            const int g = (ch < (int)currentGainIds.size()) ? currentGainIds[ch] : -1;
            if (g < 0 || g >= nG) continue;
            queue.append({g, v, false});
        }
        stepIndex = 0;
        return;
    }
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
                // Point-gain: each channel at its own current range.
                // (Forcing both channels to point.gainId would measure
                // a channel at the other channel's range and solve it
                // under its own - the ranges would silently cross.)
                const int g = (phase == Phase::PointGain && ch < (int)currentGainIds.size())
                                  ? currentGainIds[ch]
                                  : point.gainId;
                dsoControl->setChannelUsed(ch, true);
                dsoControl->setGain(ch, gainSteps[g]);
                dsoControl->setOffset(ch, phase == Phase::Bias
                                              ? 0.5 + point.biasDivs / DIVS_VOLTAGE
                                              : 0.5);
                dsoControl->setCoupling(ch, Dso::Coupling::DC);
            }
        },
        Qt::BlockingQueuedConnection);
}

void CalibrationDialog::solveFromPoints() {
    // Absolute solve in pedestal-blocked raw-code space. Centres were
    // stored raw (not mapped through any installed table), so (a,b)
    // below is the whole correction, independent of measurement order.
    // A range without a gain point keeps its current a and only gets
    // its b re-anchored — that is what makes a re-run of the offset
    // section after gain calibration converge instead of fighting it.
    for (int ch = 0; ch < channels; ++ch) {
        for (int g = 0; g < gainSteps.size(); ++g) extrapolated[ch][g] = false;
        QVector<bool> hasGain(gainSteps.size(), false);
        for (int g = 0; g < gainSteps.size(); ++g) {
            const double zPed = zeroPed[ch][g], mPed = gainPtPed[ch][g], tgt = gainPtTarget[ch][g];
            if (std::isnan(zPed)) continue;
            const double zIdeal = idealCode(ch, g, 0.0);
            double a = table[ch][g].first;
            double b = zIdeal - a * zPed;
            // Fit a against the reference zero (closest in time to the
            // voltage points), then rebase b onto the post-voltage
            // zero under the new a. Averaging the two zero sweeps
            // would smear any drift between them into both terms.
            const double zRef = std::isnan(zeroRefPed[ch][g]) ? zPed : zeroRefPed[ch][g];
            if (!std::isnan(mPed) && !std::isnan(tgt) && std::abs(mPed - zRef) >= 1.0) {
                const double mIdeal = idealCode(ch, g, tgt);
                const double aFit = (mIdeal - zIdeal) / (mPed - zRef);
                if (aFit > 0.5 && aFit < 2.0) {
                    a = aFit;
                    b = zIdeal - aFit * zPed;
                    hasGain[g] = true;
                }
            }
            table[ch][g] = qMakePair(a, b);
        }
        int nextMeasured = -1;
        for (int g = gainSteps.size() - 1; g >= 0; --g) {
            if (hasGain[g]) nextMeasured = g;
            else if (nextMeasured >= 0 && !std::isnan(zeroPed[ch][g]) && phase == Phase::Gain) {
                // Inherit the gain factor, but re-anchor b so the zero
                // stays exact under the new a: b solved for the old a
                // would shift the zero by (aNew-aOld)*centre.
                const double aExtrap = table[ch][nextMeasured].first;
                table[ch][g].first = aExtrap;
                table[ch][g].second = idealCode(ch, g, 0.0) - aExtrap * zeroPed[ch][g];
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
        finishPhase();
        return;
    }

    const Point &point = queue[stepIndex];
    progressBar->setValue(0);

    // Collect the group: consecutive points with the same preparation.
    // Each range is listed with its deflection at the group's voltage,
    // so it is obvious the voltage anchors only the first range near
    // full scale and sits lower on the wider ones.
    QStringList rangeNames;
    for (size_t i = stepIndex; i < queue.size(); ++i) {
        const Point &q = queue[i];
        if (q.zero != point.zero) break;
        if (q.biasDivs != point.biasDivs) break;
        if (!q.zero && q.targetV != point.targetV) break;
        QString label = rangeLabel(q.gainId);
        if (!q.zero) {
            const double v = enteredVoltage.value(q.targetV, q.targetV);
            const double step = q.gainId < (int)settings->scope.gainSteps.size()
                                    ? settings->scope.gainSteps[q.gainId]
                                    : gainSteps[q.gainId];
            label += tr(" (%1 div)").arg(std::abs(v) / step, 0, 'f', 1);
        }
        rangeNames.append(label);
    }
    const QString ranges = rangeNames.join(QStringLiteral(", "));

    if (phase == Phase::Bias) {
        if (biasStage == BiasStage::Nominal) {
            stepLabel->setText(
                tr("Bias calibration, stage 1 of 2 — nominal voltage:\n"
                   "Prepare: dial in approx. %1 DC on both channels (check it on your "
                   "multimeter at the scope input), coupling DC, and leave it alone.\n"
                   "Enter the exact voltage below, then press OK once: the scope sweeps "
                   "every range at DC bias -3..+3 div (%2 points per channel) with no "
                   "further prompts. To keep the previous grounded-only knots, press "
                   "Skip instead. Do not touch the inputs while it runs; close to abort.")
                    .arg(formatVolts(point.targetV))
                    .arg((int)gainSteps.size() * 7));
            voltageEdit->setValue(point.targetV);
            voltageEdit->show();
            stepSkipButton->setEnabled(true);
        } else {
            stepLabel->setText(
                tr("Bias calibration, stage 2 of 2 — grounded:\n"
                   "Prepare: disconnect both inputs (or fit GND leads), coupling DC, "
                   "and leave them alone.\n"
                   "Press OK once: every range is re-swept at DC bias -3..+3 div "
                   "(%1 points per channel) with no further prompts. "
                   "Do not touch the inputs while it runs; close the dialog to abort.")
                    .arg((int)gainSteps.size() * 7));
        }
    } else if (point.zero) {
        stepLabel->setText(
            tr("Grounded zero:\n"
               "Prepare: disconnect both inputs (or fit GND leads), coupling DC.\n"
               "Then press OK; the scope will sweep these ranges and measure the grounded zero "
               "on each: %2.")
                .arg(ranges));
    } else if (enteredVoltage.contains(point.targetV)) {
        stepLabel->setText(
            tr("%1:\n"
               "Prepare: keep %2 applied on both channels (already dialled in).\n"
               "Then press OK to measure these ranges at that voltage: %3.")
                .arg(formatVolts(enteredVoltage[point.targetV]))
                .arg(formatVolts(enteredVoltage[point.targetV])).arg(ranges));
    } else {
        const double uiStep = (point.gainId < (int)settings->scope.gainSteps.size()
                                   ? settings->scope.gainSteps[point.gainId]
                                   : gainSteps[point.gainId]);
        stepLabel->setText(
            phase == Phase::PointGain
                ? tr("%1:\n"
                     "Prepare: apply this DC voltage to both channels (same voltage on CH1 and CH2). "
                     "It is pre-filled just below the full scale of your current range; "
                     "adjust it to the voltage actually present, measured at the scope input.\n"
                     "Enter the exact voltage below, then press OK to measure the current range only. "
                     "The stored offset is kept — only the gain is adjusted.")
                      .arg(formatVolts(point.targetV))
                : tr("%1:\n"
                     "Prepare: dial in approx. %3 DC on both channels. This is just below %4's "
               "full scale (±%5); on the wider ranges in the sweep it will sit lower. "
               "Check it on your multimeter at the scope input.\n"
               "Enter the exact measured voltage below (pre-filled), then press OK to sweep "
               "these ranges: %6 — or Skip this voltage.")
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
    statusLabel->setText(phase == Phase::Bias
                             ? tr("Bias calibration: %1, bias %2 div…").arg(rangeLabel(point.gainId))
                                   .arg(point.biasDivs >= 0 ? QStringLiteral("+") + QString::number(point.biasDivs)
                                                            : QString::number(point.biasDivs))
                             : tr("Measuring %1…").arg(rangeLabel(point.gainId)));
    QMetaObject::invokeMethod(dsoControl, "measureCalibrationPoint", Qt::QueuedConnection, Q_ARG(int, kFrames));
}

void CalibrationDialog::onStepOk() {
    if (state != State::AwaitingOk || stepIndex >= (size_t)queue.size()) return;
    Point point = queue[stepIndex];

    if (!point.zero && !enteredVoltage.contains(point.targetV)) {
        const double v = voltageEdit->value();
        enteredVoltage[point.targetV] = v;
        if (phase == Phase::Bias && biasStage == BiasStage::Nominal)
            biasVoltageTarget = v;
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
    if (phase == Phase::Bias && biasStage == BiasStage::Nominal)
        biasVoltageTarget = 0.0;
    // Drop this voltage's remaining queued points; present the next
    // group (which waits for OK again — skipping never auto-starts).
    while (stepIndex < queue.size() && !queue[stepIndex].zero &&
           queue[stepIndex].targetV == point.targetV)
        ++stepIndex;
    presentGroup();
}

void CalibrationDialog::restorePreviousMode() {
    // Re-apply the user's scope mode (snapshot semantics from DsoSettings,
    // same setter math as MainWindow/applySettingsToDevice) with the draft
    // table already installed by installTable() — a live preview behind
    // the modal dialog. Runs on the control thread.
    const bool wasSampling = dsoControl->isSampling();
    QMetaObject::invokeMethod(
        dsoControl,
        [this, wasSampling]() {
            const DsoSettingsScope &scope = settings->scope;
            const auto *spec = dsoControl->getDevice()->getModel()->spec();
            for (unsigned ch = 0; ch < spec->channels; ++ch) {
                dsoControl->setCoupling(ch, scope.coupling(ch, spec));
                dsoControl->setGain(ch, scope.gain(ch) * DIVS_VOLTAGE);
                dsoControl->setOffset(ch, 0.5 + std::clamp(scope.voltage[ch].dcBiasDivs, -4.0, 4.0) / DIVS_VOLTAGE);
                dsoControl->setTriggerLevel(ch, scope.voltage[ch].trigger);
                dsoControl->setChannelUsed(ch, scope.voltage[ch].used);
            }
            if (!wasSampling) dsoControl->enableSampling(false);
            else dsoControl->enableSampling(true);
        },
        Qt::BlockingQueuedConnection);
}

void CalibrationDialog::finishPhase() {
    if (phase == Phase::Bias && biasStage == BiasStage::Nominal) {
        // Voltage sweep done (or the whole stage was skipped, which
        // lands here with an empty queue): capture the entered target
        // and re-measure grounded under identical DAC conditions.
        biasStage = BiasStage::Grounded;
        buildQueue();
        presentGroup();
        return;
    }
    if (phase == Phase::Bias) {
        // Solve 7-knot residual tables per (channel, range) from the
        // grounded sweep, install as a live preview, offer Save.
        // Nothing persists until Save (persistBiasTable).
        const QString report = solveBiasKnots();
        installBiasTable();
        restorePreviousMode();
        previewSaved = false;
        storeButton->setText(tr("Save bias calibration"));
        statusLabel->setText(tr("Bias calibration measured. Preview at your previous "
                                "settings (including DC bias) is live behind this "
                                "dialog — nothing stored yet."));
        showSectionList();
        resultLabel->setText(report);
        return;
    }
    if (phase == Phase::Gain && gainStage == GainStage::ZeroRef) {
        gainStage = GainStage::Voltages;
        buildQueue();
        statusLabel->setText(tr("Reference zero captured. Now the covering voltages."));
        presentGroup();
        return;
    }
    if (phase == Phase::Gain && gainStage == GainStage::Voltages) {
        // Zero again under the same (unchanged) input state transition:
        // gain changes move the rendered zero, so b must be re-anchored
        // before solving, or the pair never converges.
        gainStage = GainStage::ZeroAgain;
        buildQueue();
        statusLabel->setText(tr("Voltages captured. Re-measuring the grounded zero so the "
                                "offset is recomputed under the new gains."));
        presentGroup();
        return;
    }
    if (phase == Phase::PointGain) {
        solvePointGain();
        QString info;
        for (int ch = 0; ch < channels; ++ch) {
            const int gc = (ch < (int)currentGainIds.size()) ? currentGainIds[ch] : -1;
            if (gc < 0) continue;
            info += tr("CH%1 %2: target %3 V, a=%4 b=%5; ")
                        .arg(ch + 1).arg(rangeLabel(gc))
                        .arg(gainPtTarget[ch][gc], 0, 'f', 4)
                        .arg(table[ch][gc].first, 0, 'f', 4).arg(table[ch][gc].second, 0, 'f', 3);
        }
        statusLabel->setText(tr("Gain point measured (entered voltage used for both channels: %1). "
                                "Preview is live — nothing stored yet.").arg(info.trimmed()));
    }
    else solveFromPoints();
    installTable();
    restorePreviousMode();
    previewSaved = false;
    storeButton->setText(phase == Phase::Reset     ? tr("Save factory reset (identity table)")
                         : phase == Phase::Offset   ? tr("Save offset calibration")
                         : phase == Phase::PointGain ? tr("Save gain point (current range only)")
                         : phase == Phase::Bias      ? tr("Save bias calibration")
                                                     : tr("Save gain calibration"));
    statusLabel->setText(tr("%1 measured. Preview at your previous settings is live behind "
                            "this dialog — nothing stored yet.")
                             .arg(phase == Phase::Reset     ? tr("Factory reset")
                                  : phase == Phase::Offset   ? tr("Offset calibration")
                                  : phase == Phase::PointGain ? tr("Gain point calibration")
                                  : phase == Phase::Bias      ? tr("Bias calibration")
                                                              : tr("Gain calibration")));
    showSectionList();
}

void CalibrationDialog::installBiasTable() {
    std::vector<std::vector<std::vector<Dso::ControlSettings::BiasKnot>>> t;
    for (int ch = 0; ch < channels; ++ch) {
        std::vector<std::vector<Dso::ControlSettings::BiasKnot>> row;
        for (int g = 0; g < (int)gainSteps.size(); ++g) {
            std::vector<Dso::ControlSettings::BiasKnot> knots;
            for (const auto &k : biasDraft[ch][g]) knots.push_back({k.fraction, k.a, k.b});
            row.push_back(std::move(knots));
        }
        t.push_back(row);
    }
    QMetaObject::invokeMethod(dsoControl, [this, t]() { dsoControl->setBiasCalibrationTable(t); },
                              Qt::BlockingQueuedConnection);
}

void CalibrationDialog::persistBiasTable() {
    if (!settings) return;
    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < (int)gainSteps.size(); ++g)
            settings->setBiasCalibrationFor(unitKey, ch, g, biasDraft[ch][g]);
}

QString CalibrationDialog::solveBiasKnots() {
    // Two-point solve per knot: grounded centre pins (A, B) through the
    // known zero; the nominal-voltage centre pins the gain-at-bias.
    // Relative to the 0-div knot of the same sweep, whose (A, B) are
    // pinned to the stored affine (a, b) -- DAC-centre behaviour and
    // the other sections are untouched (as with the v1 residuals):
    //   A(f) = a0 * (mIdeal - zIdeal) / (mPed - zPed)   [nominal knot]
    //   B(f) = zIdeal(f) - A(f) * zPed(f)               [grounded knot]
    // expressed relative to the stored (a, b) via the 0-div knot:
    //   A_rel(f) = A(f)/a0,  B_rel(f) = B(f) - b0 + (a0 - A(f))*zPed0 ... 
    // (kept in absolute form here: knots store absolute (A, B); the
    // 0-div knot is forced to (a, b) exactly.)
    // Ranges missing either sweep keep their stored knots.
    const int nSlots = (int)(sizeof(kBiasProbeDivs) / sizeof(kBiasProbeDivs[0]));
    int zeroSlot = -1;
    for (int s = 0; s < nSlots; ++s)
        if (kBiasProbeDivs[s] == 0) zeroSlot = s;
    const bool hasNominal = biasVoltageTarget != 0.0;
    QStringList lines;
    for (int ch = 0; ch < channels; ++ch) {
        for (int g = 0; g < (int)gainSteps.size(); ++g) {
            const double a0 = table[ch][g].first, b0 = table[ch][g].second;
            // 0-div anchors from this sweep.
            double zPed0 = std::nan(""), mPed0 = std::nan("");
            double off0 = std::nan(""), offM0 = std::nan("");
            if (zeroSlot >= 0) {
                zPed0 = biasProbePed[ch][g][zeroSlot];
                off0 = biasProbeOffsetReal[ch][g][zeroSlot];
                if (hasNominal) {
                    mPed0 = biasVoltPed[ch][g][zeroSlot];
                    offM0 = biasVoltOffsetReal[ch][g][zeroSlot];
                }
            }
            QVector<DsoSettings::BiasKnot> knots;
            double maxGainDev = 0.0;
            bool complete = !std::isnan(zPed0) && !std::isnan(off0);
            if (complete && hasNominal && (std::isnan(mPed0) || std::isnan(offM0))) complete = false;
            if (complete) {
                for (int s = 0; s < nSlots; ++s) {
                    const double zPed = biasProbePed[ch][g][s];
                    const double off = biasProbeOffsetReal[ch][g][s];
                    if (std::isnan(zPed) || std::isnan(off)) { complete = false; break; }
                    const double zIdeal = off * 255.0;
                    double aK = a0, bK = b0;
                    if (s == zeroSlot) {
                        aK = a0; bK = b0;
                    } else if (hasNominal) {
                        const double mPed = biasVoltPed[ch][g][s];
                        const double offM = biasVoltOffsetReal[ch][g][s];
                        const double mIdeal = offM * 255.0 + biasVoltageTarget / gainSteps[g] * 255.0;
                        const double zIdealM = offM * 255.0;
                        // Gain at this bias, then re-anchor b on the grounded centre:
                        const double denom = mPed - zPed;
                        if (std::isnan(mPed) || std::abs(denom) < 1.0) { complete = false; break; }
                        const double aFit = (mIdeal - zIdealM) / denom;
                        if (aFit < 0.5 || aFit > 2.0) { complete = false; break; }
                        aK = aFit;
                        bK = zIdeal - aFit * zPed;
                        maxGainDev = std::max(maxGainDev, std::abs(aFit - a0));
                    } else {
                        // Grounded-only (nominal stage skipped): offset-only
                        // residual relative to the 0-div rendered zero, as v1
                        // but folded into B: B(f) = b0 - r(f), A = a0.
                        const double r0 = a0 * zPed0 + b0 - off0 * 255.0;
                        const double r = (a0 * zPed + b0 - off * 255.0) - r0;
                        aK = a0;
                        bK = b0 - r;
                    }
                    knots.append({off, aK, bK});
                }
            }
            if (complete && (int)knots.size() == nSlots) {
                std::sort(knots.begin(), knots.end(),
                          [](const DsoSettings::BiasKnot &x, const DsoSettings::BiasKnot &y) { return x.fraction < y.fraction; });
                biasDraft[ch][g] = knots;
                qDebug("calib bias knots ch %d g %d maxGainDev %.4f (a0 %.4f)", ch, g, maxGainDev, a0);
            } else {
                qDebug("calib bias knots ch %d g %d INCOMPLETE, keeping stored", ch, g);
            }
            lines.append(tr("CH%1 %2: %3, max|ΔA| %4")
                             .arg(ch + 1).arg(rangeLabel(g))
                             .arg(complete ? tr("knots solved") : tr("kept stored (incomplete)"))
                             .arg(maxGainDev, 0, 'f', 4));
        }
    }
    return lines.join("\n");
}

void CalibrationDialog::persistTable(bool currentOnly) {
    if (!settings) return;
    for (int ch = 0; ch < channels; ++ch) {
        if (currentOnly) {
            const int g = (ch < (int)currentGainIds.size()) ? currentGainIds[ch] : -1;
            if (g < 0 || g >= (int)gainSteps.size()) continue;
            settings->setGainCalibrationFor(unitKey, ch, g, table[ch][g].first, table[ch][g].second);
        } else {
            for (int g = 0; g < (int)gainSteps.size(); ++g)
                settings->setGainCalibrationFor(unitKey, ch, g, table[ch][g].first, table[ch][g].second);
        }
    }
}

void CalibrationDialog::solvePointGain() {
    // No offset measurement: rescale a about the existing zero, then
    // rebase b onto the new a. The zero anchor is the pedestal code
    // currently rendering 0 V under the stored (aOld,bOld):
    //   aOld*zeroAnchor + bOld = zIdeal
    //     => zeroAnchor = (zIdeal-bOld)/aOld
    // New gain makes the entered voltage read exactly:
    //   aNew = aOld * (mIdeal-zIdeal) / (aOld*mPed+bOld-zIdeal)
    // Rebasing b under aNew about the same anchor:
    //   bNew = zIdeal - aNew*zeroAnchor
    // keeps the rendered zero bit-identical while b itself changes.
    // Ranges without a usable deflection keep their stored (a,b).
    for (int ch = 0; ch < channels; ++ch) {
        const int g = (ch < (int)currentGainIds.size()) ? currentGainIds[ch] : -1;
        if (g < 0 || g >= (int)gainSteps.size()) continue;
        extrapolated[ch][g] = false;
        const double mPed = gainPtPed[ch][g], tgt = gainPtTarget[ch][g];
        if (std::isnan(mPed) || std::isnan(tgt)) continue;
        const double zIdeal = idealCode(ch, g, 0.0);
        const double mIdeal = idealCode(ch, g, tgt);
        const double aOld = table[ch][g].first, bOld = table[ch][g].second;
        if (aOld == 0.0) continue;
        const double renderedNow = aOld * mPed + bOld; // where the centre reads today
        const double denom = renderedNow - zIdeal;
        qDebug("calib pointgain ch %d g %d mPed %.3f tgt %.4f aOld %.4f bOld %.3f rendered %.3f ideal %.3f->%.3f",
               ch, g, mPed, tgt, aOld, bOld, renderedNow, zIdeal, mIdeal);
        if (std::abs(denom) < 1.0) continue;
        const double aNew = aOld * (mIdeal - zIdeal) / denom;
        if (aNew < 0.5 || aNew > 2.0) continue;
        qDebug("calib pointgain ch %d g %d aNew %.4f (was %.4f)", ch, g, aNew, aOld);
        const double zeroAnchor = (zIdeal - bOld) / aOld;
        table[ch][g] = qMakePair(aNew, zIdeal - aNew * zeroAnchor);
    }
}

void CalibrationDialog::beginSection(Phase section) {
    phase = section;
    gainStage = GainStage::ZeroRef;
    enteredVoltage.clear();
    skippedVoltage.clear();
    const int nG = (int)gainSteps.size();

    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < nG; ++g) {
            zeroPed[ch][g] = std::nan("");
            zeroRefPed[ch][g] = std::nan("");
            gainPtPed[ch][g] = std::nan("");
            gainPtTarget[ch][g] = std::nan("");
            pointOffsetReal[ch][g] = std::nan("");
            extrapolated[ch][g] = false;
        }
    if (phase == Phase::Bias) {
        gainStage = GainStage::Voltages;
        biasStage = BiasStage::Nominal;
        biasVoltageTarget = 0.0;
        // Nominal point: ~just below one third of the widest presented
        // range (~6.8 V for the 2150's +-20 V top range): fits the
        // 0.5-3.5 div window on the upper ranges, pruned elsewhere.
        {
            const std::vector<double> &uiSteps = settings->scope.gainSteps;
            biasNominalV = uiSteps.empty() ? 1.0 : kFullScaleFraction * 4.0 * uiSteps.back();
        }
        for (auto &byGain : biasVoltPed)
            for (auto &row : byGain) std::fill(row.begin(), row.end(), std::nan(""));
        for (auto &byGain : biasVoltOffsetReal)
            for (auto &row : byGain) std::fill(row.begin(), row.end(), std::nan(""));
        for (auto &byGain : biasProbePed)
            for (auto &row : byGain) std::fill(row.begin(), row.end(), std::nan(""));
        for (auto &byGain : biasProbeOffsetReal)
            for (auto &row : byGain) std::fill(row.begin(), row.end(), std::nan(""));
    }
    if (phase == Phase::PointGain) {
        // No offset flow in this section: straight to the single
        // shared-voltage measurement at the current ranges.
        gainStage = GainStage::Voltages;
        currentGainIds.clear();
        for (int ch = 0; ch < channels; ++ch)
            currentGainIds.append((int)settings->scope.voltage[ch].gainStepIndex);
    }
    storeButton->setEnabled(false);
    hideSectionList();
    if (phase == Phase::Reset) {
        finishReset();
        return;
    }
    buildQueue();
    presentGroup();
}

void CalibrationDialog::finishReset() {
    // Factory defaults = no host correction. The device byte is left
    // alone (it is the factory trim on the unit); only the host table
    // goes back to identity, savable like any other section.
    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < (int)gainSteps.size(); ++g)
            table[ch][g] = qMakePair(1.0, 0.0);
    installTable();
    restorePreviousMode();
    previewSaved = false;
    storeButton->setText(tr("Save factory reset (identity table)"));
    statusLabel->setText(tr("Factory reset prepared. Preview (uncorrected) is live behind "
                            "this dialog — nothing stored yet."));
    showSectionList();
}

void CalibrationDialog::onResetClicked() {
    if (state != State::Idle) return;
    if (!previewSaved) discardUnsavedDraft();
    beginSection(Phase::Reset);
}

void CalibrationDialog::onOffsetClicked() {
    if (state != State::Idle) return;
    if (!previewSaved) {
        const auto answer = QMessageBox::question(
            this, tr("Discard preview?"),
            tr("Discard the unsaved preview and start offset calibration "
               "from the stored calibration?"),
            QMessageBox::Yes | QMessageBox::Cancel);
        if (answer != QMessageBox::Yes) return;
        discardUnsavedDraft();
    }
    beginSection(Phase::Offset);
}

void CalibrationDialog::onGainClicked() {
    if (state != State::Idle) return;
    if (!previewSaved) discardUnsavedDraft();
    beginSection(Phase::Gain);
}

void CalibrationDialog::onPointGainClicked() {
    if (state != State::Idle) return;
    if (!previewSaved) discardUnsavedDraft();
    beginSection(Phase::PointGain);
}

void CalibrationDialog::onBiasClicked() {
    if (state != State::Idle) return;
    if (!previewSaved) discardUnsavedDraft();
    beginSection(Phase::Bias);
}

void CalibrationDialog::onSaveClicked() {
    if (state != State::Idle || previewSaved) return;
    if (phase == Phase::Bias) {
        persistBiasTable();
        biasTable = biasDraft;
    } else
        persistTable(phase == Phase::PointGain);
    previewSaved = true;
    const QString name = phase == Phase::Reset     ? tr("Factory reset")
                         : phase == Phase::Offset   ? tr("Offset calibration")
                         : phase == Phase::PointGain ? tr("Gain point calibration")
                         : phase == Phase::Bias      ? tr("Bias calibration")
                                                     : tr("Gain calibration");
    statusLabel->setText(tr("%1 saved for this unit.").arg(name));
    stepLabel->setText(tr("Saved. Run another section or close the dialog."));
    showSectionList();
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
        const double ped = pedBlock(centres[ch]);
        if (phase == Phase::Bias) {
            int slot = -1;
            for (int s = 0; s < (int)(sizeof(kBiasProbeDivs) / sizeof(kBiasProbeDivs[0])); ++s)
                if (kBiasProbeDivs[s] == point.biasDivs) slot = s;
            if (slot >= 0) {
                if (point.zero) {
                    biasProbePed[ch][g][slot] = ped;
                    biasProbeOffsetReal[ch][g][slot] = offsets[ch];
                } else {
                    biasVoltPed[ch][g][slot] = ped;
                    biasVoltOffsetReal[ch][g][slot] = offsets[ch];
                }
                qDebug("calib bias pt ch %d g %d biasDiv %+d %s offsetReal %.6f ped %.3f",
                       ch, g, point.biasDivs, point.zero ? "grounded" : "nominal",
                       offsets[ch], ped);
            }
        }
        else if (point.zero) {
            zeroPed[ch][g] = ped;
            if (gainStage == GainStage::ZeroRef) zeroRefPed[ch][g] = ped;
        }
        else if (phase == Phase::PointGain) {
            // Both channels are measured in every batch, each at its
            // own current range: store per channel under that range,
            // with the one shared entered voltage as the target for
            // BOTH channels. (Previously keyed by point.gainId, which
            // put the other channel's batch in the wrong slot when the
            // two current ranges differ.)
            const int gc = (ch < (int)currentGainIds.size()) ? currentGainIds[ch] : g;
            const double tgt = enteredVoltage.value(point.targetV, point.targetV);
            gainPtPed[ch][gc] = ped;
            gainPtTarget[ch][gc] = tgt;
            pointOffsetReal[ch][gc] = offsets[ch];
            qDebug("calib pointgain store ch %d slot g %d ped %.3f tgt %.4f (nominal %.4f entered %.4f)",
                   ch, gc, ped, tgt, point.targetV, tgt);
        }
        else { gainPtPed[ch][g] = ped; gainPtTarget[ch][g] = enteredVoltage[point.targetV]; }
    }
    // Bias calibration is a fully automated pass: all
    // remaining points follow back-to-back after the single OK.
    if (phase == Phase::Bias) {
        if (stepIndex < (size_t)queue.size()) { measureNextInGroup(); return; }
        presentGroup();
        return;
    }
    // Same input preparation as the point just measured? Continue the
    // sweep without prompting; only an input change prompts again.
    if (stepIndex < (size_t)queue.size()) {
        const Point &next = queue[stepIndex];
        const bool sameGroup = (point.zero == next.zero) &&
                               (point.biasDivs == next.biasDivs) &&
                               (next.zero || point.targetV == next.targetV) &&
                               (next.zero || enteredVoltage.contains(next.targetV));
        if (sameGroup) { measureNextInGroup(); return; }
    }
    presentGroup();
}

void CalibrationDialog::onFailed(const QString &message) {
    statusLabel->setText(message);
    if (!previewSaved) discardUnsavedDraft();
    showSectionList();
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
