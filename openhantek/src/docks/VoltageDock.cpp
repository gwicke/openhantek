// SPDX-License-Identifier: GPL-2.0+

#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDockWidget>
#include <QLabel>
#include <QSignalBlocker>

#include <algorithm>
#include <cmath>

#include "VoltageDock.h"
#include "dockwindows.h"

#include "settings.h"
#include "utils/printutils.h"
#include "viewconstants.h"

template<typename... Args> struct SELECT {
    template<typename C, typename R>
    static constexpr auto OVERLOAD_OF( R (C::*pmf)(Args...) ) -> decltype(pmf) {
        return pmf;
    }
};

VoltageDock::VoltageDock(DsoSettingsScope *scope, const Dso::ControlSpecification *spec, QWidget *parent, Qt::WindowFlags flags)
    : QDockWidget(tr("Voltage"), parent, flags), scope(scope), spec(spec) {

    // Initialize lists for comboboxes
    for (Dso::Coupling c: spec->couplings)
        couplingStrings.append(Dso::couplingString(c));

    for( auto e: Dso::MathModeEnum ) {
        modeStrings.append(Dso::mathModeString(e));
    }

    for (double gainStep: scope->gainSteps) {
        double halfScale = gainStep * DIVS_VOLTAGE / 2;
        gainStrings << tr("±%1").arg(valueToString(halfScale, UNIT_VOLTS, 0));
    }

    dockLayout = new QGridLayout();
    dockLayout->setColumnMinimumWidth(0, 64);
    dockLayout->setColumnStretch(1, 1);

    // Initialize elements
    for (ChannelID channel = 0; channel < scope->voltage.size(); ++channel) {
        ChannelBlock b;

        b.miscComboBox=(new QComboBox());
        b.gainComboBox=(new QComboBox());
        b.invertCheckBox=(new QCheckBox(tr("Invert")));
        b.dcBiasComboBox = new QComboBox();
        b.dcBiasComboBox->setToolTip(tr("DC bias: shifts the analog input window "
            "by this amount (in volts at the current range). \u00b10 div is the "
            "centred DAC; larger magnitudes are unreliable near the DAC extremes."));
        b.usedCheckBox=(new QCheckBox(scope->voltage[channel].name));

        channelBlocks.push_back(std::move(b));

        if (channel < spec->channels)
            b.miscComboBox->addItems(couplingStrings);
        else
            b.miscComboBox->addItems(modeStrings);

        b.gainComboBox->addItems(gainStrings);

        dockLayout->addWidget(b.usedCheckBox, (int)channel * 4, 0);
        dockLayout->addWidget(b.gainComboBox, (int)channel * 4, 1);
        dockLayout->addWidget(b.miscComboBox, (int)channel * 4 + 1, 1);
        if (channel < spec->channels)
            dockLayout->addWidget(b.dcBiasComboBox, (int)channel * 4 + 2, 1);
        dockLayout->addWidget(b.invertCheckBox, (int)channel * 4 + 3, 1);

        if (channel < spec->channels)
            setCoupling(channel, scope->voltage[channel].couplingOrMathIndex);
        else
            setMode(scope->voltage[channel].couplingOrMathIndex);
        setGain(channel, scope->voltage[channel].gainStepIndex);
        setUsed(channel, scope->voltage[channel].used);
        if (channel < spec->channels)
            setDcBias(channel, scope->voltage[channel].dcBiasDivs);

        connect(b.gainComboBox, SELECT<int>::OVERLOAD_OF(&QComboBox::currentIndexChanged), [this,channel](int index) {
            this->scope->voltage[channel].gainStepIndex = (unsigned)index;
            if (channel < this->spec->channels)
                refreshDcBiasComboBox(channel);
            emit gainChanged(channel, this->scope->gain(channel));
        });
        connect(b.dcBiasComboBox,
                static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
                [this, channel](int index) {
                    if (channel >= this->spec->channels || index < 0) return;
                    const double divs = this->channelBlocks[channel].dcBiasComboBox->itemData(index).toDouble();
                    this->scope->voltage[channel].dcBiasDivs = divs;
                    emit dcBiasChanged(channel, 0.5 + divs / DIVS_VOLTAGE);
                });
        connect(b.invertCheckBox, &QAbstractButton::toggled, [this,channel](bool checked) {
            this->scope->voltage[channel].inverted = checked;
        });
        connect(b.miscComboBox, SELECT<int>::OVERLOAD_OF(&QComboBox::currentIndexChanged), [this,channel,spec,scope](int index){
            this->scope->voltage[channel].couplingOrMathIndex = (unsigned)index;
            if (channel < spec->channels) {
                updateDcBiasEnabled(channel);
                emit couplingChanged(channel, scope->coupling(channel, spec));
            } else {
                emit modeChanged(Dso::getMathMode(this->scope->voltage[channel]));
            }
        });
        connect(b.usedCheckBox, &QAbstractButton::toggled, [this,channel](bool checked) {
            this->scope->voltage[channel].used = checked;
            emit usedChanged(channel, checked);
        });
    }

    dockWidget = new QWidget();
    SetupDockWidget(this, dockWidget, dockLayout);
}

/// \brief Don't close the dock, just hide it
/// \param event The close event that should be handled.
void VoltageDock::closeEvent(QCloseEvent *event) {
    hide();
    event->accept();
}

void VoltageDock::setCoupling(ChannelID channel, unsigned couplingIndex) {
    if (channel >= spec->channels) return;
    if (couplingIndex >= spec->couplings.size()) return;
    QSignalBlocker blocker(channelBlocks[channel].miscComboBox);
    channelBlocks[channel].miscComboBox->setCurrentIndex((int)couplingIndex);
    updateDcBiasEnabled(channel);
}

void VoltageDock::setGain(ChannelID channel, unsigned gainStepIndex) {
    if (channel >= scope->voltage.size()) return;
    if (gainStepIndex >= scope->gainSteps.size()) return;
    QSignalBlocker blocker(channelBlocks[channel].gainComboBox);
    channelBlocks[channel].gainComboBox->setCurrentIndex((unsigned)gainStepIndex);
}

void VoltageDock::setMode(unsigned mathModeIndex) {
    QSignalBlocker blocker(channelBlocks[spec->channels].miscComboBox);
    channelBlocks[spec->channels].miscComboBox->setCurrentIndex((int)mathModeIndex);
}

void VoltageDock::setDcBias(ChannelID channel, double dcBiasDivs) {
    if (channel >= spec->channels) return;
    scope->voltage[channel].dcBiasDivs = std::clamp(dcBiasDivs, -3.0, 3.0);
    refreshDcBiasComboBox(channel);
}

void VoltageDock::refreshDcBiasComboBox(ChannelID channel) {
    // Entries: bias in whole divs from centre, -3..+3, labelled in
    // volts at the channel's current gain. The +-4 div extremes are
    // dropped: the offset DAC centre sits too close to the rails there
    // for reliable measurement. The 0 entry reads just "Bias" (the
    // tooltip carries the explanation). Formatting is consistent
    // within one combo: a single unit (mV below 1 V full bias,
    // otherwise V) chosen from the largest entry, values as plain
    // numbers without trailing zeros -- valueToString(..., 0) both
    // rounds 1.5 V to "2 V" and switches units mid-list.
    // A dropdown (not a spinbox): SiSpinBox is built for strictly
    // positive exponential values and cannot step through zero or
    // negatives. Finer bias than 1 div is not useful at GUI level;
    // calibration handles the sub-div residual.
    if (channel >= spec->channels) return;
    const double gain = scope->gain(channel); // V/div
    QComboBox *comboBox = channelBlocks[channel].dcBiasComboBox;
    const QSignalBlocker blocker(comboBox);
    comboBox->clear();
    const int halfDivs = 3;
    const double maxAbs = halfDivs * gain; // largest bias magnitude, V
    const double scale = (maxAbs < 1.0) ? 1e3 : 1.0;
    const QString unit = (scale == 1e3) ? tr("mV") : tr("V");
    for (int divs = -halfDivs; divs <= halfDivs; ++divs) {
        const QString label = (divs == 0)
            ? tr("Bias")
            : QStringLiteral("%1 %2").arg(QString::number(divs * gain * scale, 'g', 6), unit);
        comboBox->addItem(label, divs);
    }
    const int index = comboBox->findData((int)std::lround(
        std::clamp(scope->voltage[channel].dcBiasDivs, -3.0, 3.0)));
    comboBox->setCurrentIndex(index < 0 ? halfDivs : index);
}
void VoltageDock::updateDcBiasEnabled(ChannelID channel) {
    if (channel >= spec->channels) return;
    const unsigned idx = scope->voltage[channel].couplingOrMathIndex;
    const bool ac = idx < spec->couplings.size() &&
                    spec->couplings[idx] == Dso::Coupling::AC;
    channelBlocks[channel].dcBiasComboBox->setEnabled(!ac);
}

void VoltageDock::setUsed(ChannelID channel, bool used) {
    if (channel >= scope->voltage.size()) return;
    QSignalBlocker blocker(channelBlocks[channel].usedCheckBox);
    channelBlocks[channel].usedCheckBox->setChecked(used);
}
