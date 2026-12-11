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
/// Frames pooled per point. 32 frames: with the robust estimator the
/// standard error of a centre is ~0.01-0.02 codes, and the longer
/// unified pass (hundreds of points) keeps total run time sane.
constexpr int kFrames = 32;
/// A range "supports" a voltage when the deflection is between these
/// bounds (divisions): enough signal to fit gain, not on the rails
/// (half-screen = 4 divs).
constexpr double kMinDeflectionDiv = 0.5;
constexpr double kMaxDeflectionDiv = 3.5;
/// Rail margin in the unified pass. A nominal point is queued only
/// when signal and bias do not push the same way: positive voltages
/// at bias <= 0, negative at bias >= 0 (0-div knot measures both).
/// Same-sign combinations move toward the ADC rail / pedestal-clamp
/// region and their centre estimates are unreliable, however small
/// the total deflection. Applied identically in buildQueue and in
/// the entered-value pruning.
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
    // Positive covering set only for now: reversing polarity at the
    // divider (e.g. 34 mV) injects too much switching noise into the
    // capture to fit reliably. Negative-polarity gains are mirrored
    // from the positive fits in solveUnified (A- := A+), and every
    // bias knot off-centre inherits its mirror-side slope likewise.
    // (The data model stays sign-split, so negative points can be
    // re-enabled by re-adding signed anchors here.)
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
    biasRefPed = biasProbePed;
    biasRefOffsetReal = biasProbePed;
    biasVoltPed = QVector<QVector<QVector<QVector<double>>>>(
        channels, QVector<QVector<QVector<double>>>(
                      nG, QVector<QVector<double>>(nBiasSlots,
                                                    QVector<double>(coveringVoltages.size(), std::nan("")))));
    biasVoltTargets = QVector<double>(coveringVoltages.size(), std::nan(""));
    biasTable = QVector<QVector<QVector<DsoSettings::BiasKnot>>>(
        channels, QVector<QVector<DsoSettings::BiasKnot>>(nG));
    biasDraft = biasTable;
    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < nG; ++g) {
            biasTable[ch][g] = settings ? settings->biasCalibrationFor(unitKey, ch, g) : QVector<DsoSettings::BiasKnot>{};
            biasDraft[ch][g] = biasTable[ch][g];
        }
    table = QVector<QVector<QPair<double, double>>>(channels, QVector<QPair<double, double>>(nG, qMakePair(1.0, 0.0)));
    centredPos = QVector<QVector<double>>(channels, QVector<double>(nG, 1.0));
    centredNeg = centredPos;
    extrapolated = QVector<QVector<bool>>(channels, QVector<bool>(nG, false));
    for (int ch = 0; ch < channels; ++ch)
        for (int g = 0; g < nG; ++g)
            table[ch][g] = settings ? settings->gainCalibrationFor(unitKey, ch, g) : qMakePair(1.0, 0.0);

    auto *layout = new QVBoxLayout(this);
    auto *prompt = new QLabel(
        tr("Per-range host-side calibration: a full unified pass (offset + gain + bias) plus independent helper sections. "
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
    repeatButton = new QPushButton(tr("Repeat last point"), this);
    repeatButton->setEnabled(false);
    stepColumn->addWidget(stepOkButton);
    stepColumn->addWidget(stepSkipButton);
    stepColumn->addWidget(repeatButton);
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
    pointGainButton = new QPushButton(tr("2) Gain point (current range)"), this);
    unifiedButton = new QPushButton(tr("3) Full calibration (offset + gain + bias)"), this);
    sectionColumn->addWidget(resetButton);
    sectionColumn->addWidget(pointGainButton);
    sectionColumn->addWidget(unifiedButton);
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
    connect(pointGainButton, &QPushButton::clicked, this, &CalibrationDialog::onPointGainClicked);
    connect(unifiedButton, &QPushButton::clicked, this, &CalibrationDialog::onUnifiedClicked);
    connect(stepOkButton, &QPushButton::clicked, this, &CalibrationDialog::onStepOk);
    connect(stepSkipButton, &QPushButton::clicked, this, &CalibrationDialog::onStepSkip);
    connect(repeatButton, &QPushButton::clicked, this, &CalibrationDialog::onStepRepeat);
    connect(restoreButton, &QPushButton::clicked, this, &CalibrationDialog::onRestoreClicked);
    connect(storeButton, &QPushButton::clicked, this, &CalibrationDialog::onSaveClicked);
    connect(closeButton, &QPushButton::clicked, this, &CalibrationDialog::onCloseClicked);

    // Open on the section list: per-step controls appear only while a
    // section is running.
    stepOkButton->hide();
    stepSkipButton->hide();
    repeatButton->hide();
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
    pointGainButton->setEnabled(enabled);
    unifiedButton->setEnabled(enabled);
}

void CalibrationDialog::hideSectionList() {
    sectionWidget->hide();
    storeButton->hide();
    stepLabel->clear();
    resultLabel->clear();
    stepOkButton->show();
    stepSkipButton->show();
    repeatButton->show();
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
    repeatButton->hide();
    voltageEdit->hide();
    progressBar->hide();
    resultLabel->clear();
    stepLabel->setText(tr("Choose a section: the full unified pass, gain point for the currently selected range, or reset to factory defaults."));
    storeButton->setVisible(!previewSaved);
    storeButton->setEnabled(!previewSaved);
    resultLabel->setText(summaryText());
    unifiedButton->setFocus();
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
    const std::vector<double> &uiSteps = settings->scope.gainSteps;
    if (phase == Phase::Unified) {
        // One unified pass produces offset + gain + bias at once, in
        // convergence order: GroundedRef (slope anchor) -> Voltages
        // (per covering voltage, prompted once, skippable; every
        // range it fits x every bias knot; 0-div knot doubles as the
        // centred gain point) -> Grounded (zero re-anchor; 0-div
        // knot doubles as the centred zero).
        if (unifiedStage == UnifiedStage::Voltages) {
            // Positive magnitudes ascending; each is its own prompt
            // (input change stops the chain in onFinished).
            for (size_t sgi = 0; sgi < coveringVoltages.size(); ++sgi) {
                {
                    const double v = coveringVoltages[sgi];
                    if (skippedVoltage.contains(v)) continue;
                    const double effV = enteredVoltage.value(v, v);
                    const int voltSlot = (int)sgi;
                    const int anchor = (int)(sgi % (size_t)nG);
                    // 1) Anchor range: full asymmetric bias sweep
                    //    (sign rule), while deflection is in window.
                    if (anchor >= 0 && anchor < nG && anchor < (int)uiSteps.size()) {
                        const double divs = std::abs(effV) / uiSteps[anchor];
                        if (divs >= kMinDeflectionDiv && divs <= kMaxDeflectionDiv) {
                            for (int d : kBiasProbeDivs) {
                                if ((v > 0.0 && d > 0) || (v < 0.0 && d < 0)) continue;
                                queue.append({anchor, v, false, d, voltSlot});
                            }
                        }
                    }
                    // 2) Wider ranges: centred (0-div bias) points only,
                    //    while the deflection is still order one div
                    //    (>= kMinDeflectionDiv), stopping below that.
                    for (int g = anchor + 1; g < nG && g < (int)uiSteps.size(); ++g) {
                        const double divs = std::abs(effV) / uiSteps[g];
                        if (divs < kMinDeflectionDiv) break;
                        if (divs > kMaxDeflectionDiv) continue;
                        queue.append({g, v, false, 0, voltSlot});
                    }
                }
            }
        } else { // GroundedRef and Grounded share the same queue shape
            for (int g = 0; g < nG; ++g)
                for (int d : kBiasProbeDivs) queue.append({g, 0.0, true, d, -1});
        }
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
                dsoControl->setOffset(ch, phase == Phase::Unified
                                              ? 0.5 + point.biasDivs / DIVS_VOLTAGE
                                              : 0.5);
                dsoControl->setCoupling(ch, Dso::Coupling::DC);
            }
        },
        Qt::BlockingQueuedConnection);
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
    repeatButton->setEnabled(false);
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
        if (phase == Phase::Unified && q.voltSlot != point.voltSlot) break;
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

    if (phase == Phase::Unified) {
        if (unifiedStage == UnifiedStage::GroundedRef) {
            stepLabel->setText(
                tr("Full calibration (offset + gain + bias), stage 1 of 3 — grounded reference:\n"
                   "Prepare: disconnect both inputs (or fit GND leads), coupling DC, "
                   "and leave them alone.\n"
                   "Press OK once: every range is swept at DC bias -3..+3 div "
                   "(%1 points per channel) with no further prompts. This grounded "
                   "reference anchors the gain slopes measured next. "
                   "Do not touch the inputs while it runs; close the dialog to abort.")
                    .arg((int)gainSteps.size() * 7));
        } else if (unifiedStage == UnifiedStage::Voltages) {
            stepLabel->setText(
                tr("Full calibration, stage 2 of 3 — nominal voltages:\n"
                   "Prepare: dial in approx. %1 DC on both channels (check it on your "
                   "multimeter at the scope input), coupling DC, and leave it alone.\n"
                   "Enter the exact voltage below, then press OK once: the scope sweeps "
                   "its own range (%2) at DC bias -3..+3 div (the 0-div knot there "
                   "is also the centred gain point), then centred points on wider "
                   "ranges while the deflection is still order one div, with no "
                   "further prompts, then stops for the next voltage. Positive "
                   "voltages only; negative gains are mirrored from these. Skip a "
                   "voltage to omit it. Do not touch the inputs while a sweep runs; "
                   "close to abort.")
                    .arg(formatVolts(point.targetV))
                    .arg(rangeLabel(point.gainId)));
            voltageEdit->setValue(point.targetV);
            voltageEdit->show();
            stepSkipButton->setEnabled(true);
        } else {
            stepLabel->setText(
                tr("Full calibration, stage 3 of 3 — grounded:\n"
                   "Prepare: disconnect both inputs (or fit GND leads), coupling DC, "
                   "and leave them alone.\n"
                   "Press OK once: every range is re-swept at DC bias -3..+3 div "
                   "(%1 points per channel; the 0-div knot is the centred zero) "
                   "with no further prompts. Do not touch the inputs while it runs; "
                   "close the dialog to abort.")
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
    stepOkButton->setText(tr("OK — measure"));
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
    repeatButton->setEnabled(true);
    voltageEdit->hide();
    statusLabel->setText(phase == Phase::Unified
                             ? tr("Full calibration: %1, bias %2 div…").arg(rangeLabel(point.gainId))
                                   .arg(point.biasDivs >= 0 ? QStringLiteral("+") + QString::number(point.biasDivs)
                                                            : QString::number(point.biasDivs))
                             : tr("Measuring %1…").arg(rangeLabel(point.gainId)));
    QMetaObject::invokeMethod(dsoControl, "measureCalibrationPoint", Qt::QueuedConnection, Q_ARG(int, kFrames));
}

void CalibrationDialog::onStepOk() {
    if (state == State::Done) {
        // Continue after a repeat: present the next group (which may
        // be the in-flight group's remaining points or the next
        // preparation). presentGroup restores the OK label.
        state = State::AwaitingOk;
        presentGroup();
        return;
    }
    if (state != State::AwaitingOk || stepIndex >= (size_t)queue.size()) return;
    Point point = queue[stepIndex];

    if (!point.zero && !enteredVoltage.contains(point.targetV)) {
        const double v = voltageEdit->value();
        enteredVoltage[point.targetV] = v;
        if (phase == Phase::Unified && unifiedStage == UnifiedStage::Voltages &&
            point.voltSlot >= 0 && point.voltSlot < (int)biasVoltTargets.size())
            biasVoltTargets[point.voltSlot] = v;
        // Only run ranges whose deflection window supports the exact value.
        const std::vector<double> &uiSteps = settings->scope.gainSteps;
        const int nG = (int)gainSteps.size();
        QVector<Point> kept;
        for (size_t i = stepIndex; i < queue.size(); ++i) {
            const Point &q = queue[i];
            if (!q.zero && q.targetV == point.targetV) {
                const double step = q.gainId < (int)uiSteps.size() ? uiSteps[q.gainId] : gainSteps[q.gainId];
                const double divs = std::abs(v) / step;
                if (divs < kMinDeflectionDiv || divs > kMaxDeflectionDiv) continue;
                // Unified bias points: same sign rule as buildQueue,
                // re-evaluated against the entered value.
                if (phase == Phase::Unified &&
                    ((v > 0.0 && q.biasDivs > 0) || (v < 0.0 && q.biasDivs < 0)))
                    continue;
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

void CalibrationDialog::onStepRepeat() {
    // Re-measure the last completed point without disturbing the rest
    // of the pass: same input preparation is still applied on the
    // device, so just re-run the measurement; onFinished overwrites
    // the stored centre for that (range, bias, voltage) slot.
    if (!hasLastPoint) return;
    if (state == State::Measuring) {
        // Abort the in-flight collection; its calibrationFinished (if
        // emitted after cancel) is dropped by the state check below
        // via `repeating` -- here we simply cancel and re-measure the
        // current queue point instead.
        dsoControl->cancelCalibration();
        repeatButton->setEnabled(false);
        if (stepIndex < (size_t)queue.size())
            measureNextInGroup();
        return;
    }
    if (state != State::Done) return;
    repeatButton->setEnabled(false);
    configureForPoint(lastPoint);
    repeating_ = true;
    state = State::Measuring;
    stepOkButton->setEnabled(false);
    stepSkipButton->setEnabled(false);
    repeatButton->setEnabled(true);
    statusLabel->setText(tr("Repeating %1, bias %2 div…")
                             .arg(rangeLabel(lastPoint.gainId))
                             .arg(lastPoint.biasDivs >= 0 ? QStringLiteral("+") + QString::number(lastPoint.biasDivs)
                                                          : QString::number(lastPoint.biasDivs)));
    QMetaObject::invokeMethod(dsoControl, "measureCalibrationPoint", Qt::QueuedConnection, Q_ARG(int, kFrames));
}

void CalibrationDialog::onStepSkip() {
    if (state != State::AwaitingOk || stepIndex >= (size_t)queue.size()) return;
    const Point &point = queue[stepIndex];
    if (point.zero) return;
    skippedVoltage.insert(point.targetV);
    if (phase == Phase::Unified && unifiedStage == UnifiedStage::Voltages &&
        point.voltSlot >= 0 && point.voltSlot < (int)biasVoltTargets.size())
        biasVoltTargets[point.voltSlot] = std::nan("");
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
    if (phase == Phase::Unified && unifiedStage == UnifiedStage::GroundedRef) {
        unifiedStage = UnifiedStage::Voltages;
        buildQueue();
        statusLabel->setText(tr("Grounded reference captured. Now the nominal voltages."));
        presentGroup();
        return;
    }
    if (phase == Phase::Unified && unifiedStage == UnifiedStage::Voltages) {
        unifiedStage = UnifiedStage::Grounded;
        buildQueue();
        statusLabel->setText(tr("Voltages captured. Now the final grounded sweep."));
        presentGroup();
        return;
    }
    if (phase == Phase::Unified) {
        const QString report = solveUnified();
        installTable();
        installBiasTable();
        restorePreviousMode();
        previewSaved = false;
        storeButton->setText(tr("Save full calibration (offset + gain + bias)"));
        statusLabel->setText(tr("Full calibration measured. Preview at your previous "
                                "settings (including DC bias) is live behind this "
                                "dialog — nothing stored yet."));
        showSectionList();
        resultLabel->setText(report);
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
    installTable();
    restorePreviousMode();
    previewSaved = false;
    storeButton->setText(phase == Phase::Reset     ? tr("Save factory reset (identity table)")
                                                     : tr("Save gain point (current range only)"));
    statusLabel->setText(tr("%1 measured. Preview at your previous settings is live behind "
                            "this dialog — nothing stored yet.")
                             .arg(phase == Phase::Reset     ? tr("Factory reset")
                                                              : tr("Gain point calibration")));
    showSectionList();
}

void CalibrationDialog::installBiasTable() {
    std::vector<std::vector<std::vector<Dso::ControlSettings::BiasKnot>>> t;
    for (int ch = 0; ch < channels; ++ch) {
        std::vector<std::vector<Dso::ControlSettings::BiasKnot>> row;
        for (int g = 0; g < (int)gainSteps.size(); ++g) {
            std::vector<Dso::ControlSettings::BiasKnot> knots;
            for (const auto &k : biasDraft[ch][g]) knots.push_back({k.fraction, k.a, k.aNeg, k.b, k.zero});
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

namespace {
/// Grounded-anchored least-squares slope over the voltage points at
/// one (channel, range, bias knot) whose entered target has the
/// requested sign (sign > 0: positive targets only, < 0: negative
/// only, == 0: any). Points are (dm = mPed - zAnchor, dIdeal).
/// Returns false when no usable point exists.
bool anchoredSlope(const QVector<QPair<double, double>> &points, int sign, double &aOut) {
    double sxy = 0.0, sxx = 0.0;
    for (const auto &pt : points) {
        if (sign > 0 && pt.second <= 0.0) continue;
        if (sign < 0 && pt.second >= 0.0) continue;
        if (std::abs(pt.first) < 1.0) continue;
        sxy += pt.first * pt.second;
        sxx += pt.first * pt.first;
    }
    if (sxx <= 0.0) return false;
    aOut = sxy / sxx;
    return aOut > 0.5 && aOut < 2.0;
}
} // namespace

QString CalibrationDialog::solveUnified() {
    // One dataset, three outputs:
    //  1. centred affine table[gain] from the 0-div knots (grounded
    //     zero + anchored gain fit over all entered voltages),
    //     extrapolated downward from the next larger measured range
    //     when a range got no usable voltage point;
    //  2. bias knots A(f), B(f) per (channel, range), anchored on that
    //     centred affine: grounded centre pins B(f), and A(f) is a
    //     grounded-anchored least-squares slope over every entered
    //     voltage measured at that knot (slope anchored on the
    //     stage-1 grounded reference centre of the same knot):
    //        A(f) = sum( dm * dIdeal ) / sum( dm^2 ),
    //        dm = mPed(f,k) - zPed(f),  dIdeal = V_k * 255 / gainStep
    //     (the ideal code difference is DAC-independent, so no
    //     offsetReal snapshot is needed for the voltage points);
    //  3. B(f) = zIdeal(f) - A(f)*zPed(f), rebasing the grounded
    //     zero under the gain-at-bias.
    // Ranges/knots without a complete grounded sweep keep their
    // stored knots; ranges without any usable voltage point keep
    // their stored centred gain with b re-anchored.
    const int nSlots = (int)(sizeof(kBiasProbeDivs) / sizeof(kBiasProbeDivs[0]));
    const int nV = (int)coveringVoltages.size();
    int zeroSlot = -1;
    for (int s = 0; s < nSlots; ++s)
        if (kBiasProbeDivs[s] == 0) zeroSlot = s;

    QStringList lines;
    for (int ch = 0; ch < channels; ++ch) {
        QVector<bool> hasGain(gainSteps.size(), false);
        // ---- centred affine from the 0-div knots ----
        // Slope anchored on the grounded REFERENCE zero (stage 1,
        // closest before the voltage sweeps); b re-anchored on the
        // final grounded zero (stage 3) under the new a.
        for (int g = 0; g < (int)gainSteps.size(); ++g) {
            extrapolated[ch][g] = false;
            const double zPedFin = (zeroSlot >= 0) ? biasProbePed[ch][g][zeroSlot] : std::nan("");
            const double off0 = (zeroSlot >= 0) ? biasProbeOffsetReal[ch][g][zeroSlot] : std::nan("");
            const double zPedRef = (zeroSlot >= 0) ? biasRefPed[ch][g][zeroSlot] : std::nan("");
            const double zAnchor = std::isnan(zPedRef) ? zPedFin : zPedRef;
            if (std::isnan(zPedFin) || std::isnan(off0) || std::isnan(zAnchor)) continue;
            const double zIdeal0 = off0 * 255.0;
            double a = table[ch][g].first;
            // Anchored LS slope over all voltages at the 0-div knot,
            // split by sign of deflection (asymmetric centred gain):
            // positive targets fit A+, negative fit A-; a side without
            // points falls back to the symmetric slope, then to stored.
            QVector<QPair<double, double>> pts;
            for (int k = 0; k < nV; ++k) {
                const double tgt = (k < (int)biasVoltTargets.size()) ? biasVoltTargets[k] : std::nan("");
                if (std::isnan(tgt)) continue;
                const double mPed = biasVoltPed[ch][g][zeroSlot][k];
                if (std::isnan(mPed)) continue;
                pts.append(qMakePair(mPed - zAnchor, tgt / gainSteps[g] * 255.0));
            }
            double aPos = std::nan(""), aNeg = std::nan(""), aSym = std::nan("");
            anchoredSlope(pts, +1, aPos);
            anchoredSlope(pts, -1, aNeg);
            anchoredSlope(pts, 0, aSym);
            if (std::isnan(aSym) && !std::isnan(aPos)) aSym = aPos;
            if (std::isnan(aSym) && !std::isnan(aNeg)) aSym = aNeg;
            if (!std::isnan(aSym)) hasGain[g] = true;
            if (!std::isnan(aPos) || !std::isnan(aNeg)) {
                a = std::isnan(aSym) ? table[ch][g].first : aSym;
            }
            table[ch][g] = qMakePair(a, zIdeal0 - a * zPedFin);
            centredPos[ch][g] = std::isnan(aPos) ? a : aPos;
            // Negative polarity not measured (see ctor): mirror the
            // positive fit. (aNeg would only exist if signed anchors
            // are re-enabled.)
            centredNeg[ch][g] = std::isnan(aNeg) ? centredPos[ch][g] : aNeg;
        }
        int nextMeasured = -1;
        for (int g = (int)gainSteps.size() - 1; g >= 0; --g) {
            if (hasGain[g]) nextMeasured = g;
            else if (nextMeasured >= 0 && zeroSlot >= 0 &&
                     !std::isnan(biasProbePed[ch][g][zeroSlot])) {
                const double aExtrap = table[ch][nextMeasured].first;
                const double zPed = biasProbePed[ch][g][zeroSlot];
                const double off0 = biasProbeOffsetReal[ch][g][zeroSlot];
                table[ch][g].first = aExtrap;
                table[ch][g].second = off0 * 255.0 - aExtrap * zPed;
                extrapolated[ch][g] = true;
                qDebug("calib unified extrapolate ch %d g %d a %.4f from g %d", ch, g, aExtrap, nextMeasured);
            }
        }
        // ---- bias knots anchored on the centred affine ----
        for (int g = 0; g < (int)gainSteps.size(); ++g) {
            const double a0 = table[ch][g].first, b0 = table[ch][g].second;
            bool complete = zeroSlot >= 0 && !std::isnan(biasProbeOffsetReal[ch][g][zeroSlot]);
            QVector<DsoSettings::BiasKnot> knots;
            double maxGainDev = 0.0;
            if (complete) {
                for (int s = 0; s < nSlots && complete; ++s) {
                    const double zPed = biasProbePed[ch][g][s];
                    const double off = biasProbeOffsetReal[ch][g][s];
                    if (std::isnan(zPed) || std::isnan(off)) { complete = false; break; }
                    const double zIdeal = off * 255.0;
                    double aK = a0, aKn = a0, bK = b0;
                    const double zeroCode = zPed; // final grounded centre: render-zero pivot
                    if (s == zeroSlot) {
                        // 0-div knot: sign-split centred gains, pivoting
                        // on the final grounded centre.
                        aK = centredPos[ch][g];
                        aKn = centredNeg[ch][g];
                        bK = zIdeal - aK * zPed;
                    } else {
                        // Slope anchored on this knot's grounded
                        // REFERENCE centre (stage 1); B(f) below anchors
                        // on its final grounded centre (stage 3). Each
                        // sign fits only the voltages measured on its
                        // side of the ADC window at this bias (positive
                        // voltages only at non-positive bias and vice
                        // versa); a missing side falls back to the
                        // symmetric slope of this knot, then to a0.
                        const double zRef = biasRefPed[ch][g][s];
                        const double zAnchorKnot = std::isnan(zRef) ? zPed : zRef;
                        QVector<QPair<double, double>> pts;
                        for (int k = 0; k < nV; ++k) {
                            const double tgt = (k < (int)biasVoltTargets.size()) ? biasVoltTargets[k] : std::nan("");
                            if (std::isnan(tgt)) continue;
                            const double mPed = biasVoltPed[ch][g][s][k];
                            if (std::isnan(mPed)) continue;
                            pts.append(qMakePair(mPed - zAnchorKnot, tgt / gainSteps[g] * 255.0));
                        }
                        double aPos = std::nan(""), aNeg = std::nan(""), aSym = std::nan("");
                        anchoredSlope(pts, +1, aPos);
                        anchoredSlope(pts, -1, aNeg);
                        anchoredSlope(pts, 0, aSym);
                        if (std::isnan(aSym) && !std::isnan(aPos)) aSym = aPos;
                        if (std::isnan(aSym) && !std::isnan(aNeg)) aSym = aNeg;
                        if (!std::isnan(aSym) || !std::isnan(aPos) || !std::isnan(aNeg)) {
                            aK = std::isnan(aPos) ? (std::isnan(aSym) ? a0 : aSym) : aPos;
                            // Mirror: no negative points are measured, so
                            // the negative half-line reuses the positive
                            // slope of this knot.
                            aKn = std::isnan(aNeg) ? aK : aNeg;
                            bK = zIdeal - aK * zPed;
                            maxGainDev = std::max({maxGainDev, std::abs(aK - a0), std::abs(aKn - a0)});
                        } else {
                            // No usable voltage at this knot: offset-only
                            // knot (gain unchanged, zero re-anchored).
                            aK = a0; aKn = a0;
                            bK = zIdeal - a0 * zPed;
                        }
                    }
                    knots.append({off, aK, aKn, bK, zeroCode});
                }
            }
            if (complete && (int)knots.size() == nSlots) {
                std::sort(knots.begin(), knots.end(),
                          [](const DsoSettings::BiasKnot &x, const DsoSettings::BiasKnot &y) { return x.fraction < y.fraction; });
                biasDraft[ch][g] = knots;
                qDebug("calib unified bias knots ch %d g %d maxGainDev %.4f (a0 %.4f)", ch, g, maxGainDev, a0);
            } else {
                qDebug("calib unified bias knots ch %d g %d INCOMPLETE, keeping stored", ch, g);
            }
            lines.append(tr("CH%1 %2: a=%3 b=%4%5, bias %6, max|ΔA| %7")
                             .arg(ch + 1).arg(rangeLabel(g))
                             .arg(a0, 0, 'f', 4).arg(b0, 0, 'f', 2)
                             .arg(extrapolated[ch][g] ? tr(" (extrapolated)") : QString())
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
    if (phase == Phase::Unified) {
        unifiedStage = UnifiedStage::GroundedRef;
        std::fill(biasVoltTargets.begin(), biasVoltTargets.end(), std::nan(""));
        for (auto &byGain : biasVoltPed)
            for (auto &row : byGain)
                for (auto &cell : row) std::fill(cell.begin(), cell.end(), std::nan(""));
        for (auto &byGain : biasProbePed)
            for (auto &row : byGain) std::fill(row.begin(), row.end(), std::nan(""));
        for (auto &byGain : biasProbeOffsetReal)
            for (auto &row : byGain) std::fill(row.begin(), row.end(), std::nan(""));
        for (auto &byGain : biasRefPed)
            for (auto &row : byGain) std::fill(row.begin(), row.end(), std::nan(""));
        for (auto &byGain : biasRefOffsetReal)
            for (auto &row : byGain) std::fill(row.begin(), row.end(), std::nan(""));
    }
    if (phase == Phase::PointGain) {
        // No offset flow in this section: straight to the single
        // shared-voltage measurement at the current ranges.
        currentGainIds.clear();
        for (int ch = 0; ch < channels; ++ch)
            currentGainIds.append((int)settings->scope.voltage[ch].gainStepIndex);
    }
    hasLastPoint = false;
    repeating_ = false;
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

void CalibrationDialog::onUnifiedClicked() {
    if (state != State::Idle) return;
    if (!previewSaved) discardUnsavedDraft();
    beginSection(Phase::Unified);
}

void CalibrationDialog::onPointGainClicked() {
    if (state != State::Idle) return;
    if (!previewSaved) discardUnsavedDraft();
    beginSection(Phase::PointGain);
}

void CalibrationDialog::onSaveClicked() {
    if (state != State::Idle || previewSaved) return;
    if (phase == Phase::Unified) {
        persistTable(false);
        persistBiasTable();
        biasTable = biasDraft;
    } else
        persistTable(phase == Phase::PointGain);
    previewSaved = true;
    const QString name = phase == Phase::Reset     ? tr("Factory reset")
                         : phase == Phase::PointGain ? tr("Gain point calibration")
                                                     : tr("Full calibration");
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
    // A repeat re-measures lastPoint without consuming the queue:
    // route the result into the same storage slots, then stop.
    const bool isRepeat = repeating_;
    const Point point = isRepeat ? lastPoint : queue[stepIndex++];
    const int g = point.gainId;
    const double centres[2] = {centreCh1, centreCh2};
    const double offsets[2] = {offsetRealCh1, offsetRealCh2};
    for (int ch = 0; ch < channels; ++ch) pointOffsetReal[ch][g] = offsets[ch];
    // Point completed and stored: it can be repeated from Done state
    // (same input preparation still applied; nothing reconfigured
    // until the next point or group boundary).
    lastPoint = point;
    hasLastPoint = true;
    state = State::Done;
    repeatButton->setEnabled(true);
    for (int ch = 0; ch < channels; ++ch) {
        const double ped = pedBlock(centres[ch]);
        if (phase == Phase::Unified) {
            int slot = -1;
            for (int s = 0; s < (int)(sizeof(kBiasProbeDivs) / sizeof(kBiasProbeDivs[0])); ++s)
                if (kBiasProbeDivs[s] == point.biasDivs) slot = s;
            if (slot >= 0) {
                if (point.zero) {
                    if (unifiedStage == UnifiedStage::GroundedRef) {
                        biasRefPed[ch][g][slot] = ped;
                        biasRefOffsetReal[ch][g][slot] = offsets[ch];
                    } else {
                        biasProbePed[ch][g][slot] = ped;
                        biasProbeOffsetReal[ch][g][slot] = offsets[ch];
                        if (point.biasDivs == 0) {
                            zeroPed[ch][g] = ped;
                            pointOffsetReal[ch][g] = offsets[ch];
                        }
                    }
                } else if (point.voltSlot >= 0) {
                    biasVoltPed[ch][g][slot][point.voltSlot] = ped;
                    if (point.biasDivs == 0) {
                        gainPtPed[ch][g] = ped;
                        gainPtTarget[ch][g] = enteredVoltage.value(point.targetV, point.targetV);
                        pointOffsetReal[ch][g] = offsets[ch];
                    }
                }
                qDebug("calib unified pt ch %d g %d biasDiv %+d %s offsetReal %.6f ped %.3f",
                       ch, g, point.biasDivs, point.zero ? "grounded" : "nominal",
                       offsets[ch], ped);
            }
        }
        else if (point.zero) {
            zeroPed[ch][g] = ped;
            if (false) zeroRefPed[ch][g] = ped;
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
    if (isRepeat) {
        // Repeat complete: slot overwritten, stay parked on this point
        // (Done) so it can be repeated again or OK'd past. The queue
        // was not consumed; presenting the next group resumes the pass
        // exactly where it left off -- but presentGroup would re-show
        // instructions for the *next* point. Instead, park in Done with
        // the pass state intact: the user presses OK (stepOk) to move
        // on -- handled in onStepOk for Done state.
        repeating_ = false;
        state = State::Done;
        stepOkButton->setEnabled(true);
        stepOkButton->setText(tr("OK — continue"));
        stepOkButton->setFocus();
        statusLabel->setText(tr("Repeated %1, bias %2 div. Press OK to continue the pass.")
                                 .arg(rangeLabel(point.gainId))
                                 .arg(point.biasDivs >= 0 ? QStringLiteral("+") + QString::number(point.biasDivs)
                                                          : QString::number(point.biasDivs)));
        return;
    }
    // Unified calibration chains back-to-back only within one input
    // preparation. Any input change -- a different voltage, a polarity
    // change, or the transition to grounded -- stops and presents the
    // next group's instructions for an explicit OK.
    if (phase == Phase::Unified) {
        if (stepIndex < (size_t)queue.size()) {
            const Point &next = queue[stepIndex];
            const bool sameInput = (point.zero == next.zero) &&
                                   (point.voltSlot == next.voltSlot) &&
                                   (next.zero || point.targetV == next.targetV) &&
                                   ((point.targetV >= 0.0) == (next.targetV >= 0.0));
            if (sameInput) { measureNextInGroup(); return; }
        }
        presentGroup();
        return;
    }
    // Same input preparation as the point just measured? Continue the
    // sweep without prompting; only an input change prompts again.
    if (stepIndex < (size_t)queue.size()) {
        const Point &next = queue[stepIndex];
        const bool sameGroup = (point.zero == next.zero) &&
                               (point.biasDivs == next.biasDivs) &&
                               (point.voltSlot == next.voltSlot) &&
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
