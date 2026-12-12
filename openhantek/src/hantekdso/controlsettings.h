#pragma once

#include <QPair>

#include "enums.h"
#include "hantekprotocol/types.h"
#include "hantekprotocol/bulkcode.h"
#include "hantekprotocol/controlStructs.h"

namespace Hantek {
struct OffsetsPerGainStep;
}

namespace Dso {

struct ControlSamplerateLimits;

/// \brief Stores the target samplerate settings of the device.
struct ControlSettingsSamplerateTarget {
    double samplerate = 1e8; ///< The target samplerate set via setSamplerate
    double duration = 0.0;   ///< The target record time set via setRecordTime
    enum SamplerrateSet { Duration, Samplerrate } samplerateSet = Samplerrate;
};

/// \brief Stores the current samplerate settings of the device.
struct ControlSettingsSamplerate {
    ControlSettingsSamplerateTarget target; ///< The target samplerate values
    const ControlSamplerateLimits * limits;        ///< The samplerate limits
    unsigned int downsampler = 1;           ///< The variable downsampling factor
    double current = 1e8;                   ///< The current samplerate
};

/// \brief Stores the current trigger settings of the device.
struct ControlSettingsTrigger {
    std::vector<double> level;                                   ///< The trigger level for each channel in V
    double position = 0.0;                                       ///< The current pretrigger position
    unsigned int point = 0;                                      ///< The trigger position in Hantek coding
    Dso::TriggerMode mode = Dso::TriggerMode::HARDWARE_SOFTWARE; ///< The trigger mode
    Dso::Slope slope = Dso::Slope::Positive;                     ///< The trigger slope
    bool special = false;                                        ///< true, if the trigger source is special
    unsigned int source = 0;                                     ///< The trigger source
};

/// \brief Stores the current amplification settings of the device.
struct ControlSettingsVoltage {
    double offset = 0.0;     ///< The screen offset for each channel
    double offsetReal = 0.0; ///< The real offset for each channel (Due to quantization)
    unsigned gain = 0;       ///< The gain id
    bool used = false;       ///< true, if the channel is used
};

/// \brief Stores the current settings of the device.
struct ControlSettings {
    ControlSettings(const ControlSamplerateLimits *limits, size_t channelCount);
    ~ControlSettings();
    ControlSettingsSamplerate samplerate;        ///< The samplerate settings
    std::vector<ControlSettingsVoltage> voltage; ///< The amplification settings
    ControlSettingsTrigger trigger;              ///< The trigger settings
    RecordLengthID recordLengthId = 1;           ///< The id in the record length array
    unsigned usedChannels = 0;                   ///< Number of activated channels
    unsigned swSampleMargin = 2000;              ///< Software trigger, sample margin
    Hantek::OffsetsPerGainStep *offsetLimit;     ///< Calibration data for the channel offsets


    Hantek::ControlBeginCommand beginCommandControl;
    Hantek::ControlGetLimits cmdGetLimits;
    /// ADC zero-offset pedestal byte cached from the device (DSO-2150).
    /// Applied host-side in convertRawDataToSamples; see docs/calibration.md §8.3.
    uint8_t calData = 0;
    bool calDataValid = false;
    /// Per-(channel,gainId) code-space affine correction (§9):
    /// code' = a*code + b. Identity (1,0) by default / when unmeasured.
    /// Indexed [channel][gainId], sized to the specification.
    std::vector<std::vector<QPair<double, double>>> gainCalibration;
    /// Bias knots v3 (dc_bias_conf_and_calibration.md Proposal B):
    /// per (channel,gainId), sorted (offsetReal, A+, A-, B) quadruples.
    /// At DAC fraction f the affine result is replaced by
    /// A_sign(f)*ped + B(f), A_sign selected by the sign of
    /// (ped - zeroCode) (asymmetric gain-at-bias), interpolated
    /// between knots and clamped outside; the 0-div knot carries the
    /// stored (a, b) so DAC-centre behaviour is unchanged.
    /// Empty = no bias correction. Indexed [channel][gainId].
    struct BiasKnot { double fraction; double a; double aNeg; double b; double zero; };
    std::vector<std::vector<std::vector<BiasKnot>>> biasCalibration;
};
}
