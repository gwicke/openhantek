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

    this->recordLengthLabel = new QLabel(tr("Record length"));
    this->recordLengthComboBox = new QComboBox();

    this->formatLabel = new QLabel(tr("Format"));
    this->formatComboBox = new QComboBox();
    for (Dso::GraphFormat format: Dso::GraphFormatEnum)
        this->formatComboBox->addItem(Dso::graphFormatString(format));

    this->frequencybaseLabel = new QLabel(tr("Frequency range"));
    this->frequencyRangeComboBox = new QComboBox();

    this->dockLayout = new QGridLayout();
    this->dockLayout->setColumnMinimumWidth(0, 64);
    this->dockLayout->setColumnStretch(1, 1);
    this->dockLayout->addWidget(this->samplerateLabel, 0, 0);
    this->dockLayout->addWidget(this->samplerateComboBox, 0, 1);
    this->dockLayout->addWidget(this->timebaseLabel, 1, 0);
    this->dockLayout->addWidget(this->timeRangeComboBox, 1, 1);
    this->dockLayout->addWidget(this->recordLengthLabel, 2, 0);
    this->dockLayout->addWidget(this->recordLengthComboBox, 2, 1);
    this->dockLayout->addWidget(this->formatLabel, 3, 0);
    this->dockLayout->addWidget(this->formatComboBox, 3, 1);
    this->dockLayout->addWidget(this->frequencybaseLabel, 4, 0);
    this->dockLayout->addWidget(this->frequencyRangeComboBox, 4, 1);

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

/// \brief Combination index whose \param values entry is nearest to \param value (-1 if empty).
/// Used only for display sync from device-reported values (settings restore,
/// non-largest buffers); user selections travel by index, never by value.
static int nearestCombination(const QList<double> &values, double value) {
    int best = -1;
    double bestDiff = 0;
    for (int i = 0; i < values.size(); ++i) {
        double diff = fabs(values[i] - value);
        if (best < 0 || diff < bestDiff) {
            best = i;
            bestDiff = diff;
        }
    }
    return best;
}

/// \brief Select the item carrying combination index \param comboIndex.
static void selectComboIndex(QComboBox *comboBox, int comboIndex) {
    for (int i = 0; i < comboBox->count(); ++i) {
        if (comboBox->itemData(i).toInt() == comboIndex) {
            comboBox->setCurrentIndex(i);
            return;
        }
    }
}

/// \brief Rebuild a drop-down from values, labelled with two significant
/// digits (via valueToString precision 2) so the unit stays visible. Item
/// data is the combination index, not the float value.
/// \param indices Combination index per entry (same order as \param values).
/// \param postfix Appended to every label (e.g. "/s" for samplerates).
/// \param currentCombo Combination index to select.
static void rebuildIndexCombo(QComboBox *comboBox, const QList<double> &values, const QList<int> &indices,
                              Unit unit, const QString &postfix, int currentCombo) {
    const QSignalBlocker blocker(comboBox);
    comboBox->clear();
    for (int i = 0; i < values.size(); ++i)
        comboBox->addItem(valueToString(values[i], unit, 2) + postfix, indices[i]);
    selectComboIndex(comboBox, currentCombo);
}

void HorizontalDock::setFrequencybase(double frequencybase) {
    const QSignalBlocker blocker(frequencyRangeComboBox);
    // Drop-down presents the full horizontal window, not the per-division step.
    selectComboIndex(frequencyRangeComboBox, nearestCombination(combinationRates, frequencybase * DIVS_TIME));
}

void HorizontalDock::setSamplerate(double samplerate) {
    const QSignalBlocker blocker(samplerateComboBox);
    selectComboIndex(samplerateComboBox, nearestCombination(combinationRates, samplerate));
}

double HorizontalDock::setTimebase(double timebase) {
    // Drop-down presents the full horizontal window, not the per-division step.
    // The return value is always exact (callers pass recordTime/DIVS_TIME, so
    // the full capture fills the screen); the drop-down just selects the
    // nearest combination for display. In Roll mode (no preset windows) the
    // combo is editable and shows the exact free-scale value as text.
    const QSignalBlocker blocker(timeRangeComboBox);
    if (combinationWindows.isEmpty()) {
        timeRangeComboBox->setCurrentText(valueToString(timebase * DIVS_TIME, UNIT_SECONDS, 2));
    } else {
        selectComboIndex(timeRangeComboBox, nearestCombination(combinationWindows, timebase * DIVS_TIME));
    }
    return timebase;
}

void HorizontalDock::setCombinations(const QList<double> &rates, const QList<double> &windows) {
    combinationRates = rates;
    combinationWindows = windows;

    QList<int> indices;
    for (int i = 0; i < rates.size(); ++i) indices << i;
    rebuildIndexCombo(samplerateComboBox, rates, indices, UNIT_SAMPLES, tr("/s"),
                      nearestCombination(rates, scope->horizontal.samplerate));
    // Spectrum full span is exactly the samplerate (N bins x rate/N), so the
    // same rates are the exact frequency-range presets.
    rebuildIndexCombo(frequencyRangeComboBox, rates, indices, UNIT_HERTZ, QString(),
                      nearestCombination(rates, scope->horizontal.frequencybase * DIVS_TIME));

    // Time drop-down lists windows ascending; combination indices descend.
    timeRangeComboBox->setEditable(windows.isEmpty()); // Roll: editable free scale
    if (!windows.isEmpty()) {
        QList<double> ascendingWindows = windows;
        QList<int> descendingIndices;
        std::sort(ascendingWindows.begin(), ascendingWindows.end());
        for (double window : ascendingWindows) descendingIndices << windows.indexOf(window);
        rebuildIndexCombo(timeRangeComboBox, ascendingWindows, descendingIndices, UNIT_SECONDS, QString(),
                          nearestCombination(windows, scope->horizontal.timebase * DIVS_TIME));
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

/// \brief Called when the frequencybase spinbox changes its value.
/// \param frequencybase The frequencybase in hertz.
void HorizontalDock::frequencybaseSelected(int item) {
    if (item < 0) return;
    int index = frequencyRangeComboBox->itemData(item).toInt();
    if (index < 0 || index >= combinationRates.size()) return;
    double frequencybase = combinationRates[index] / DIVS_TIME;
    scope->horizontal.frequencybase = frequencybase;
    emit frequencybaseChanged(frequencybase);
}

/// \brief Called when the samplerate drop-down changes its selection.
void HorizontalDock::samplerateSelected(int item) {
    if (item < 0) return;
    int index = samplerateComboBox->itemData(item).toInt();
    if (index < 0 || index >= combinationRates.size()) return;
    scope->horizontal.samplerate = combinationRates[index];
    scope->horizontal.combination = index;
    scope->horizontal.samplerateSource = DsoSettingsScopeHorizontal::Samplerrate;
    emit combinationSelected(index, false);
}

/// \brief Called when the time-range drop-down changes its selection.
void HorizontalDock::timebaseSelected(int item) {
    if (item < 0 || combinationWindows.isEmpty()) return;
    int index = timeRangeComboBox->itemData(item).toInt();
    if (index < 0 || index >= combinationWindows.size()) return;
    scope->horizontal.timebase = combinationWindows[index] / DIVS_TIME;
    scope->horizontal.combination = index;
    scope->horizontal.samplerateSource = DsoSettingsScopeHorizontal::Duration;
    emit combinationSelected(index, true);
}

/// \brief Called when the editable (Roll) time-range drop-down is confirmed.
void HorizontalDock::timeRangeEdited(const QString &text) {
    if (!combinationWindows.isEmpty()) return;
    bool ok = false;
    double timeRange = stringToValue(text, UNIT_SECONDS, &ok);
    if (!ok || timeRange <= 0) return;
    double timebase = timeRange / DIVS_TIME;
    scope->horizontal.timebase = timebase;
    scope->horizontal.combination = -1; // free scale: no preset combination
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
