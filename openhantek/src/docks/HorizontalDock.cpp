// SPDX-License-Identifier: GPL-2.0+

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDockWidget>
#include <QLabel>
#include <QSignalBlocker>
#include <QCoreApplication>

#include <cmath>

#include "HorizontalDock.h"
#include "dockwindows.h"

#include "scopesettings.h"
#include "viewconstants.h"
#include "utils/printutils.h"

template<typename... Args> struct SELECT {
    template<typename C, typename R>
    static constexpr auto OVERLOAD_OF( R (C::*pmf)(Args...) ) -> decltype(pmf) {
        return pmf;
    }
};

HorizontalDock::HorizontalDock(DsoSettingsScope *scope, QWidget *parent, Qt::WindowFlags flags)
    : QDockWidget(tr("Horizontal"), parent, flags), scope(scope) {

    // Initialize elements. Rate/window/frequency are drop-downs over the
    // exact hardware preset combinations (no free typing except the Roll
    // time range): faster to pick than stepping, and the short two-digit
    // labels keep the unit visible at narrow dock widths.
    this->samplerateLabel = new QLabel(tr("Samplerate"));
    this->samplerateComboBox = new QComboBox();

    this->timebaseLabel = new QLabel(tr("Time range"));
    this->timeRangeComboBox = new QComboBox();

    this->frequencybaseLabel = new QLabel(tr("Frequency range"));
    this->frequencyRangeComboBox = new QComboBox();

    this->recordLengthLabel = new QLabel(tr("Record length"));
    this->recordLengthComboBox = new QComboBox();

    this->formatLabel = new QLabel(tr("Format"));
    this->formatComboBox = new QComboBox();
    for (Dso::GraphFormat format: Dso::GraphFormatEnum)
        this->formatComboBox->addItem(Dso::graphFormatString(format));

    this->dockLayout = new QGridLayout();
    this->dockLayout->setColumnMinimumWidth(0, 64);
    this->dockLayout->setColumnStretch(1, 1);
    this->dockLayout->addWidget(this->samplerateLabel, 0, 0);
    this->dockLayout->addWidget(this->samplerateComboBox, 0, 1);
    this->dockLayout->addWidget(this->timebaseLabel, 1, 0);
    this->dockLayout->addWidget(this->timeRangeComboBox, 1, 1);
    this->dockLayout->addWidget(this->frequencybaseLabel, 2, 0);
    this->dockLayout->addWidget(this->frequencyRangeComboBox, 2, 1);
    this->dockLayout->addWidget(this->recordLengthLabel, 3, 0);
    this->dockLayout->addWidget(this->recordLengthComboBox, 3, 1);
    this->dockLayout->addWidget(this->formatLabel, 4, 0);
    this->dockLayout->addWidget(this->formatComboBox, 4, 1);

    this->dockWidget = new QWidget();
    SetupDockWidget(this, dockWidget, dockLayout);

    // Connect signals and slots
    connect(this->samplerateComboBox, SELECT<int>::OVERLOAD_OF(&QComboBox::currentIndexChanged), this, &HorizontalDock::samplerateSelected);
    connect(this->timeRangeComboBox, SELECT<int>::OVERLOAD_OF(&QComboBox::currentIndexChanged), this, &HorizontalDock::timebaseSelected);
    connect(this->timeRangeComboBox, SELECT<const QString &>::OVERLOAD_OF(&QComboBox::activated), this, &HorizontalDock::timeRangeEdited);
    connect(this->frequencyRangeComboBox, SELECT<int>::OVERLOAD_OF(&QComboBox::currentIndexChanged), this, &HorizontalDock::frequencybaseSelected);
    connect(this->recordLengthComboBox, SELECT<int>::OVERLOAD_OF(&QComboBox::currentIndexChanged), this, &HorizontalDock::recordLengthSelected);
    connect(this->formatComboBox, SELECT<int>::OVERLOAD_OF(&QComboBox::currentIndexChanged), this, &HorizontalDock::formatSelected);

    // Set values
    this->setSamplerate(scope->horizontal.samplerate);
    this->setTimebase(scope->horizontal.timebase);
    this->setFrequencybase(scope->horizontal.frequencybase);
    // this->setRecordLength(scope->horizontal.recordLength);
    this->setFormat(scope->horizontal.format);
}

/// \brief Don't close the dock, just hide it.
/// \param event The close event that should be handled.
void HorizontalDock::closeEvent(QCloseEvent *event) {
    this->hide();

    event->accept();
}

/// \brief Index of the item whose value is nearest to \param value (-1 if empty).
static int nearestComboIndex(const QComboBox *comboBox, double value) {
    int best = -1;
    double bestDiff = 0;
    for (int i = 0; i < comboBox->count(); ++i) {
        double diff = fabs(comboBox->itemData(i).toDouble() - value);
        if (best < 0 || diff < bestDiff) {
            best = i;
            bestDiff = diff;
        }
    }
    return best;
}

/// \brief Rebuild a drop-down from values, labelled with two significant
/// digits (via valueToString precision 2) so the unit stays visible.
/// \param postfix Appended to every label (e.g. "/s" for samplerates).
/// \param currentValue Value whose nearest item becomes current.
static void rebuildValueCombo(QComboBox *comboBox, const QList<double> &values, Unit unit,
                              const QString &postfix, double currentValue) {
    const QSignalBlocker blocker(comboBox);
    comboBox->clear();
    for (double value : values)
        comboBox->addItem(valueToString(value, unit, 2) + postfix, value);
    int index = nearestComboIndex(comboBox, currentValue);
    if (index >= 0) comboBox->setCurrentIndex(index);
}

void HorizontalDock::setFrequencybase(double frequencybase) {
    const QSignalBlocker blocker(frequencyRangeComboBox);
    // Drop-down presents the full horizontal window, not the per-division step.
    int index = nearestComboIndex(frequencyRangeComboBox, frequencybase * DIVS_TIME);
    if (index >= 0) frequencyRangeComboBox->setCurrentIndex(index);
}

void HorizontalDock::setSamplerate(double samplerate) {
    const QSignalBlocker blocker(samplerateComboBox);
    int index = nearestComboIndex(samplerateComboBox, samplerate);
    if (index >= 0) samplerateComboBox->setCurrentIndex(index);
}

double HorizontalDock::setTimebase(double timebase) {
    // Drop-down presents the full horizontal window, not the per-division step.
    // The return value is always exact (callers pass recordTime/DIVS_TIME, so
    // the full capture fills the screen); the drop-down just selects the
    // nearest combination for display. In Roll mode (no preset windows) the
    // combo is editable and shows the exact free-scale value as text.
    const QSignalBlocker blocker(timeRangeComboBox);
    double timeRange = timebase * DIVS_TIME;
    if (timeRangeSteps.isEmpty()) {
        timeRangeComboBox->setCurrentText(valueToString(timeRange, UNIT_SECONDS, 2));
    } else {
        int index = nearestComboIndex(timeRangeComboBox, timeRange);
        if (index >= 0) timeRangeComboBox->setCurrentIndex(index);
    }
    return timebase;
}

void HorizontalDock::setTimeRangeSteps(const QList<double> &windows) {
    timeRangeSteps = windows;
    // Roll mode: no finite windows - keep the combo editable for a free scale.
    timeRangeComboBox->setEditable(windows.isEmpty());
    if (!windows.isEmpty()) {
        rebuildValueCombo(timeRangeComboBox, windows, UNIT_SECONDS, QString(),
                          scope->horizontal.timebase * DIVS_TIME);
    } else {
        setTimebase(scope->horizontal.timebase);
    }
}

int addRecordLength(QComboBox *recordLengthComboBox, unsigned recordLength) {
    recordLengthComboBox->addItem(
        recordLength == UINT_MAX ? QCoreApplication::translate("HorizontalDock","Roll") : valueToString(recordLength, UNIT_SAMPLES, 3), recordLength);
    return recordLengthComboBox->count()-1;
}

void HorizontalDock::setRecordLength(unsigned int recordLength) {
    QSignalBlocker blocker(recordLengthComboBox);
    int index = recordLengthComboBox->findData(recordLength);
    scope->horizontal.recordLength = recordLength;

    if (index == -1) {
        index = addRecordLength(recordLengthComboBox, recordLength);
    }
    recordLengthComboBox->setCurrentIndex(index);
}

int HorizontalDock::setFormat(Dso::GraphFormat format) {
    QSignalBlocker blocker(formatComboBox);
    if (format >= Dso::GraphFormat::TY && format <= Dso::GraphFormat::XY) {
        formatComboBox->setCurrentIndex(format);
        return format;
    }

    return -1;
}

void HorizontalDock::setAvailableRecordLengths(const std::vector<unsigned> &recordLengths) {
    QSignalBlocker blocker(recordLengthComboBox);

    recordLengthComboBox->clear();
    for (auto recordLength : recordLengths) {
        addRecordLength(recordLengthComboBox, recordLength);
    }

    // Show the device's current record length (kept in scope by
    // recordLengthChanged from the control). Defaulting-to-largest is the
    // control layer's job on explicit rate/time-range changes; doing it here
    // would only change the display while the device stayed e.g. in Roll
    // (divider 1000), leaving samplerate limits at 1/1000 of their range.
    setRecordLength(scope->horizontal.recordLength);
}

void HorizontalDock::setSamplerateSteps(const QList<double> &sampleSteps) {
    if (sampleSteps.isEmpty()) return;
    setSamplerateSteps(1, sampleSteps);
}

void HorizontalDock::setSamplerateLimits(double minimum, double maximum) {
    Q_UNUSED(minimum);
    Q_UNUSED(maximum);
    // No-op: the drop-down entries themselves define the available range.
}

void HorizontalDock::setSamplerateSteps(int mode, QList<double> steps) {
    Q_UNUSED(mode);
    // Preset samplerates in S/s. The spectrum's full span is exactly the
    // samplerate (N bins x rate/N), so the same values are its presets.
    rebuildValueCombo(samplerateComboBox, steps, UNIT_SAMPLES, tr("/s"), scope->horizontal.samplerate);
    rebuildValueCombo(frequencyRangeComboBox, steps, UNIT_HERTZ, QString(),
                      scope->horizontal.frequencybase * DIVS_TIME);
}

/// \brief Called when the frequencybase spinbox changes its value.
/// \param frequencybase The frequencybase in hertz.
void HorizontalDock::frequencybaseSelected(int index) {
    if (index < 0) return;
    double frequencybase = frequencyRangeComboBox->itemData(index).toDouble() / DIVS_TIME;
    scope->horizontal.frequencybase = frequencybase;
    emit frequencybaseChanged(frequencybase);
}

/// \brief Called when the samplerate spinbox changes its value.
/// \param samplerate The samplerate in samples/second.
void HorizontalDock::samplerateSelected(int index) {
    if (index < 0) return;
    double samplerate = samplerateComboBox->itemData(index).toDouble();
    scope->horizontal.samplerate = samplerate;
    scope->horizontal.samplerateSource = DsoSettingsScopeHorizontal::Samplerrate;
    emit samplerateChanged(samplerate);
}

/// \brief Called when the timebase spinbox changes its value.
/// \param timebase The timebase in seconds.
void HorizontalDock::timebaseSelected(int index) {
    if (index < 0 || timeRangeSteps.isEmpty()) return;
    double timebase = timeRangeComboBox->itemData(index).toDouble() / DIVS_TIME;
    scope->horizontal.timebase = timebase;
    scope->horizontal.samplerateSource = DsoSettingsScopeHorizontal::Duration;
    emit timebaseChanged(timebase);
}

/// \brief Called when the editable (Roll) time-range drop-down is confirmed.
void HorizontalDock::timeRangeEdited(const QString &text) {
    if (!timeRangeSteps.isEmpty()) return;
    bool ok = false;
    double timeRange = stringToValue(text, UNIT_SECONDS, &ok);
    if (!ok || timeRange <= 0) return;
    double timebase = timeRange / DIVS_TIME;
    scope->horizontal.timebase = timebase;
    scope->horizontal.samplerateSource = DsoSettingsScopeHorizontal::Duration;
    emit timebaseChanged(timebase);
}

/// \brief Called when the record length combo box changes its value.
/// \param index The index of the combo box item.
void HorizontalDock::recordLengthSelected(int index) {
    scope->horizontal.recordLength = this->recordLengthComboBox->itemData(index).toUInt();
    emit recordLengthChanged(index);
}

/// \brief Called when the format combo box changes its value.
/// \param index The index of the combo box item.
void HorizontalDock::formatSelected(int index) {
    scope->horizontal.format = (Dso::GraphFormat)index;
    emit formatChanged(scope->horizontal.format);
}
