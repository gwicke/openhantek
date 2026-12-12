// SPDX-License-Identifier: GPL-2.0+

#pragma once

#include <QDockWidget>
#include <QGridLayout>

#include <vector>

#include "hantekdso/enums.h"

class QLabel;
class QCheckBox;
class QComboBox;

struct DsoSettingsScope;

Q_DECLARE_METATYPE(std::vector<unsigned>)
Q_DECLARE_METATYPE(std::vector<double>)

/// \brief Dock window for the horizontal axis.
/// It contains the settings for the timebase and the display format.
class HorizontalDock : public QDockWidget {
    Q_OBJECT

  public:
    /// \brief Initializes the horizontal axis docking window.
    /// \param settings The target settings object.
    /// \param parent The parent widget.
    /// \param flags Flags for the window manager.
    HorizontalDock(DsoSettingsScope *scope, QWidget *parent, Qt::WindowFlags flags = {});

    /// \brief Changes the frequencybase.
    /// \param frequencybase The frequencybase in hertz.
    void setFrequencybase(double timebase);
    /// \brief Changes the samplerate.
    /// \param samplerate The samplerate in seconds.
    void setSamplerate(double samplerate);
    /// \brief Changes the timebase.
    /// \param timebase The timebase in seconds.
    double setTimebase(double timebase);
    /// \brief Changes the record length if the new value is supported.
    /// \param recordLength The record length in samples.
    void setRecordLength(unsigned int recordLength);
    /// \brief Changes the format if the new value is supported.
    /// \param format The format for the horizontal axis.
    /// \return Index of format-value, -1 on error.
    int setFormat(Dso::GraphFormat format);
    /// \brief Updates the available record lengths in the combo box.
    /// \param recordLengths The available record lengths for the combo box.
    void setAvailableRecordLengths(const std::vector<unsigned> &recordLengths);
    /// \brief (Retained for signal compatibility; the drop-down items
    /// themselves define the available range, so this is a no-op.)
    void setSamplerateLimits(double minimum, double maximum);
    /// \brief Rebuild the samplerate/frequency drop-downs from preset rates.
    /// \param mode Unused (kept for the fixed-device samplerateSet signal).
    /// \param steps Ascending preset samplerates in S/s.
    /// \param steps The steps value the spin box should accept.
    void setSamplerateSteps(int mode, QList<double> sampleSteps);
    /// \brief Offer the achievable samplerates as drop-down entries.
    void setSamplerateSteps(const QList<double> &sampleSteps);
    /// \brief Offer the exact time windows (recordLength/rate) as drop-down entries.
    /// \param windows Ascending full-window durations for the active buffer;
    /// empty in Roll mode (combo becomes editable for a free scale).
    void setTimeRangeSteps(const QList<double> &windows);

  protected:
    void closeEvent(QCloseEvent *event);

    QGridLayout *dockLayout;           ///< The main layout for the dock window
    QWidget *dockWidget;               ///< The main widget for the dock window
    QLabel *samplerateLabel;           ///< The label for the samplerate drop-down
    QLabel *timebaseLabel;             ///< The label for the time-range drop-down
    QLabel *frequencybaseLabel;        ///< The label for the frequency-range drop-down
    QLabel *recordLengthLabel;         ///< The label for the record length combobox
    QLabel *formatLabel;               ///< The label for the format combobox
    QComboBox *samplerateComboBox;     ///< Selects the samplerate preset
    QComboBox *timeRangeComboBox;      ///< Selects the time-range preset
    QComboBox *frequencyRangeComboBox; ///< Selects the frequency-range preset
    QComboBox *recordLengthComboBox;   ///< Selects the record length for aquisitions
    QComboBox *formatComboBox;         ///< Selects the way the sampled data is
                                       /// interpreted and shown

    DsoSettingsScope *scope; ///< The settings provided by the parent class
    QList<double> timeRangeSteps;  ///< Exact time windows for the active buffer (s)

    QStringList formatStrings; ///< Strings for the formats

  protected slots:
    void frequencybaseSelected(int index);
    void samplerateSelected(int index);
    void timebaseSelected(int index);
    void timeRangeEdited(const QString &text);
    void recordLengthSelected(int index);
    void formatSelected(int index);

  signals:
    void frequencybaseChanged(double frequencybase);      ///< The frequencybase has been changed
    void samplerateChanged(double samplerate);            ///< The samplerate has been changed
    void timebaseChanged(double timebase);                ///< The timebase has been changed
    void recordLengthChanged(unsigned long recordLength); ///< The recordd length has been changed
    void formatChanged(Dso::GraphFormat format);          ///< The viewing format has been changed
};
