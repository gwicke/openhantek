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
#include "sispinbox.h"
#include "utils/printutils.h"

template<typename... Args> struct SELECT {
    template<typename C, typename R>
    static constexpr auto OVERLOAD_OF( R (C::*pmf)(Args...) ) -> decltype(pmf) {
        return pmf;
    }
};

HorizontalDock::HorizontalDock(DsoSettingsScope *scope, QWidget *parent, Qt::WindowFlags flags)
    : QDockWidget(tr("Horizontal"), parent, flags), scope(scope) {

    // Initialize elements
    this->samplerateLabel = new QLabel(tr("Samplerate"));
    this->samplerateSiSpinBox = new SiSpinBox(UNIT_SAMPLES);
    this->samplerateSiSpinBox->setMinimum(1);
    this->samplerateSiSpinBox->setMaximum(1e8);
    this->samplerateSiSpinBox->setUnitPostfix("/s");
    // Exact buffer/rate combinations produce long fractions (e.g. 436.907µs);
    // two significant digits keep the unit visible in the spinbox.
    this->samplerateSiSpinBox->setDisplayPrecision(2);

    this->timebaseLabel = new QLabel(tr("Time range"));
    this->timebaseSiSpinBox = new SiSpinBox(UNIT_SECONDS);
    // Default (Roll/free) stepping; replaced by exact buffer/rate windows via
    // setTimeRangeSteps() once the device limits are known.
    this->timebaseSiSpinBox->setSteps(QList<double>() << 1.0 << 2.0 << 4.0 << 10.0);
    this->timebaseSiSpinBox->setDisplayPrecision(2);
    this->timebaseSiSpinBox->setMinimum(1e-9);
    this->timebaseSiSpinBox->setMaximum(3.6e3);

    this->frequencybaseLabel = new QLabel(tr("Frequency range"));
    this->frequencybaseSiSpinBox = new SiSpinBox(UNIT_HERTZ);
    this->frequencybaseSiSpinBox->setDisplayPrecision(2);
    this->frequencybaseSiSpinBox->setMinimum(1.0);
    this->frequencybaseSiSpinBox->setMaximum(100e6);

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
    this->dockLayout->addWidget(this->samplerateSiSpinBox, 0, 1);
    this->dockLayout->addWidget(this->timebaseLabel, 1, 0);
    this->dockLayout->addWidget(this->timebaseSiSpinBox, 1, 1);
    this->dockLayout->addWidget(this->frequencybaseLabel, 2, 0);
    this->dockLayout->addWidget(this->frequencybaseSiSpinBox, 2, 1);
    this->dockLayout->addWidget(this->recordLengthLabel, 3, 0);
    this->dockLayout->addWidget(this->recordLengthComboBox, 3, 1);
    this->dockLayout->addWidget(this->formatLabel, 4, 0);
    this->dockLayout->addWidget(this->formatComboBox, 4, 1);

    this->dockWidget = new QWidget();
    SetupDockWidget(this, dockWidget, dockLayout);

    // Connect signals and slots
    connect(this->samplerateSiSpinBox, SELECT<double>::OVERLOAD_OF(&QDoubleSpinBox::valueChanged), this, &HorizontalDock::samplerateSelected);
    connect(this->timebaseSiSpinBox, SELECT<double>::OVERLOAD_OF(&QDoubleSpinBox::valueChanged), this, &HorizontalDock::timebaseSelected);
    connect(this->frequencybaseSiSpinBox, SELECT<double>::OVERLOAD_OF(&QDoubleSpinBox::valueChanged), this, &HorizontalDock::frequencybaseSelected);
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

void HorizontalDock::setFrequencybase(double frequencybase) {
    QSignalBlocker blocker(frequencybaseSiSpinBox);
    // Spinbox presents the full horizontal window, not the per-division step.
    frequencybaseSiSpinBox->setValue(frequencybase * DIVS_TIME);
}

void HorizontalDock::setSamplerate(double samplerate) {
    QSignalBlocker blocker(samplerateSiSpinBox);
    samplerateSiSpinBox->setValue(samplerate);
}

double HorizontalDock::setTimebase(double timebase) {
    // Spinbox presents the full horizontal window, not the per-division step.
    // The value is set exactly: callers pass recordTime/DIVS_TIME, so the full
    // capture fills the screen. (In Roll mode this remains a free scale.)
    QSignalBlocker blocker(timebaseSiSpinBox);
    double timeRange = timebase * DIVS_TIME;
    if (timeRangeSteps.isEmpty()) {
        timebaseSiSpinBox->setValue(timeRange);
    } else {
        // Show the nearest exact window for this buffer/rate combination.
        double nearest = timeRangeSteps.first();
        for (double step : timeRangeSteps)
            if (fabs(step - timeRange) < fabs(nearest - timeRange)) nearest = step;
        timebaseSiSpinBox->setValue(nearest);
    }
    return timebaseSiSpinBox->value() / DIVS_TIME;
}

void HorizontalDock::setTimeRangeSteps(const QList<double> &windows) {
    timeRangeSteps = windows;
    QSignalBlocker blocker(timebaseSiSpinBox);
    timebaseSiSpinBox->setMode(windows.isEmpty() ? 0 : 1);
    if (!windows.isEmpty()) {
        timebaseSiSpinBox->setSteps(windows);
        timebaseSiSpinBox->setMinimum(windows.first());
        timebaseSiSpinBox->setMaximum(windows.last());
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
    QSignalBlocker blocker(samplerateSiSpinBox);
    this->samplerateSiSpinBox->setMinimum(minimum);
    this->samplerateSiSpinBox->setMaximum(maximum);
}

void HorizontalDock::setSamplerateSteps(int mode, QList<double> steps) {
    QSignalBlocker samplerateBlocker(samplerateSiSpinBox);
    samplerateSiSpinBox->setMode(mode);
    samplerateSiSpinBox->setSteps(steps);
    // Spectrum full span is exactly the samplerate (N bins x rate/N), so the
    // same rates are the exact frequency-range steps.
    QSignalBlocker frequencyBlocker(frequencybaseSiSpinBox);
    frequencybaseSiSpinBox->setMode(mode);
    frequencybaseSiSpinBox->setSteps(steps);
    // Min/max are owned by setSamplerateLimits() (true device limits); the
    // step list only governs stepping, exactly as for the time range.
}

/// \brief Called when the frequencybase spinbox changes its value.
/// \param frequencybase The frequencybase in hertz.
void HorizontalDock::frequencybaseSelected(double frequencyRange) {
    double frequencybase = frequencyRange / DIVS_TIME;
    scope->horizontal.frequencybase = frequencybase;
    emit frequencybaseChanged(frequencybase);
}

/// \brief Called when the samplerate spinbox changes its value.
/// \param samplerate The samplerate in samples/second.
void HorizontalDock::samplerateSelected(double samplerate) {
    scope->horizontal.samplerate = samplerate;
    scope->horizontal.samplerateSource = DsoSettingsScopeHorizontal::Samplerrate;
    emit samplerateChanged(samplerate);
}

/// \brief Called when the timebase spinbox changes its value.
/// \param timebase The timebase in seconds.
void HorizontalDock::timebaseSelected(double timeRange) {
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
