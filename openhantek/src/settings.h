// SPDX-License-Identifier: GPL-2.0+

#pragma once

#include <QSettings>
#include <QSize>
#include <QString>
#include <memory>

#include "exporting/exportsettings.h"
#include "post/postprocessingsettings.h"
#include "scopesettings.h"
#include "viewsettings.h"

/// \brief Holds the settings of the program.
class DsoSettings {
  public:
    explicit DsoSettings(const Dso::ControlSpecification *deviceSpecification);
    bool setFilename(const QString &filename);

    DsoSettingsExport exporting;    ///< General options of the program
    DsoSettingsScope scope;         ///< All oscilloscope related settings
    DsoSettingsView view;           ///< All view related settings
    DsoSettingsPostProcessing post; ///< All post processing related settings
    bool alwaysSave = true;         ///< Always save the settings on exit

    QByteArray mainWindowGeometry; ///< Geometry of the main window
    QByteArray mainWindowState;    ///< State of docking windows and toolbars

    /// \brief Read the settings from the last session or another file.
    void load();

    /// \brief Save the settings to the harddisk.
    void save();

    /// \brief Last calibration stored for a unit, keyed by serial number
    /// (or a labelled port-path fallback key when no serial exists).
    /// Returns -1 when nothing is stored for \a key.
    int calibrationFor(const QString &key) const;
    /// \brief Remember a calibration stored on the device for \a key.
    void setCalibrationFor(const QString &key, int value);

    /// Per-range host-side affine correction in code space,
    /// code' = a*code + b, keyed by unit/channel/gainId
    /// (docs/calibration.md §9). Returns identity (1,0) when unset.
    QPair<double, double> gainCalibrationFor(const QString &key, int channel, int gainId) const;
    void setGainCalibrationFor(const QString &key, int channel, int gainId, double a, double b);

    /// Bias-residual correction knots (docs/dc_bias_conf_and_calibration.md
    /// Proposal B): per (unit, channel, gainId) a list of
    /// (offsetReal, residualCodes) pairs, sorted by offsetReal.
    /// Empty when unset (identity correction). Residual is defined
    /// relative to DAC centre (0 residual at the 0-div knot when
    /// calibrated there).
    /// Bias knots v3: (offsetReal, A+, A-, B) quadruples; the correction
    /// at DAC fraction f selects A+ or A- by the sign of (ped - zeroCode)
    /// (asymmetric gain-at-bias) and is A*ped + B replacing the affine
    /// result (see setBiasCalibrationTable). Version key "bias3" holds
    /// v3; v2 "bias2" (symmetric A) is read with A- = A+ for backward
    /// compatibility; legacy v1 residual knots are superseded.
    struct BiasKnot { double fraction; double a; double aNeg; double b; double zero; };
    QVector<BiasKnot> biasCalibrationFor(const QString &key, int channel, int gainId) const;
    void setBiasCalibrationFor(const QString &key, int channel, int gainId,
                               const QVector<BiasKnot> &knots);
    /// Remove any stored bias knots for (unit, channel, gainId).
    void clearBiasCalibrationFor(const QString &key, int channel, int gainId);

  private:
    std::unique_ptr<QSettings> store = std::unique_ptr<QSettings>(new QSettings);
};
