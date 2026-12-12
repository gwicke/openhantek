// SPDX-License-Identifier: GPL-2.0+

#include <algorithm>
#include <assert.h>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <vector>

#include <QDebug>
#include <QEventLoop>
#include <QList>
#include <QMutex>
#include <QTimer>

#include "hantekdsocontrol.h"
#include "hantekprotocol/bulkStructs.h"
#include "hantekprotocol/controlStructs.h"
#include "models/modelDSO6022.h"
#include "usb/usbdevice.h"

using namespace Hantek;
using namespace Dso;

/// \brief Index of the largest (non-Roll) record length of the given limits.
/// Id 0 is Roll (UINT_MAX), so it must never seed the comparison.
static unsigned maxRecordLengthId(const ControlSamplerateLimits *limits) {
    unsigned largest = 1;
    for (unsigned i = 2; i < limits->recordLengths.size(); ++i)
        if (limits->recordLengths[i] != UINT_MAX && limits->recordLengths[i] > limits->recordLengths[largest])
            largest = i;
    return largest;
}

/// \brief Start sampling process.
void HantekDsoControl::enableSampling(bool enabled) {
    sampling = enabled;

    // Emit signals for initial settings
    emit availableRecordLengthsChanged(controlsettings.samplerate.limits->recordLengths);
    updateSamplerateLimits();
    emit recordLengthChanged(getRecordLength());
    if (!isRollMode()) emit recordTimeChanged((double)getRecordLength() / controlsettings.samplerate.current);
    emit samplerateChanged(controlsettings.samplerate.current);

    emit samplingStatusChanged(enabled);
}

const USBDevice *HantekDsoControl::getDevice() const { return device; }

const DSOsamples &HantekDsoControl::getLastSamples() { return result; }

HantekDsoControl::HantekDsoControl(USBDevice *device)
    : device(device), specification(device->getModel()->spec()),
      controlsettings(&(specification->samplerate.single), specification->channels) {
    if (device == nullptr) throw new std::runtime_error("No usb device for HantekDsoControl");

    qRegisterMetaType<DSOsamples *>();

    if (specification->fixedUSBinLength) device->overwriteInPacketLength(specification->fixedUSBinLength);

    // Apply special requirements by the devices model
    device->getModel()->applyRequirements(this);

    // Start from the largest finite buffer; single-channel use switches to
    // the interleaved largest via setChannelUsed().
    controlsettings.recordLengthId = maxRecordLengthId(&specification->samplerate.single);

    // Identity per-range correction until a unit's table is loaded (§9).
    controlsettings.gainCalibration.assign(
        specification->channels, std::vector<QPair<double, double>>(specification->gain.size(), qMakePair(1.0, 0.0)));
    controlsettings.biasCalibration.assign(
        specification->channels,
        std::vector<std::vector<Dso::ControlSettings::BiasKnot>>(specification->gain.size()));

    retrieveChannelLevelData();
    if (specification->supportsCalibration) retrieveCalibrationData();
}

HantekDsoControl::~HantekDsoControl() {
    while (firstBulkCommand) {
        BulkCommand *t = firstBulkCommand->next;
        delete firstBulkCommand;
        firstBulkCommand = t;
    }
    while (firstControlCommand) {
        ControlCommand *t = firstControlCommand->next;
        delete firstControlCommand;
        firstControlCommand = t;
    }
}

int HantekDsoControl::bulkCommand(const std::vector<unsigned char> *command, int attempts) const {
    if (specification->useControlNoBulk) return LIBUSB_SUCCESS;

    // Send BeginCommand control command
    int errorCode = device->controlWrite(&controlsettings.beginCommandControl);
    if (errorCode < 0) return errorCode;

    // Send bulk command
    return device->bulkWrite(command->data(), command->size(), attempts);
}

unsigned HantekDsoControl::getChannelCount() const { return specification->channels; }

const ControlSettings *HantekDsoControl::getDeviceSettings() const { return &controlsettings; }

const std::vector<unsigned> &HantekDsoControl::getAvailableRecordLengths() const { //
    return controlsettings.samplerate.limits->recordLengths;
}

double HantekDsoControl::getMinSamplerate() const {
    return (double)specification->samplerate.single.base / specification->samplerate.single.maxDownsampler;
}

double HantekDsoControl::getMaxSamplerate() const {
    if (controlsettings.usedChannels <= 1)
        return specification->samplerate.multi.max;
    else
        return specification->samplerate.single.max;
}

bool HantekDsoControl::isSampling() const { return sampling; }

/// \brief Updates the interval of the periodic thread timer.
void HantekDsoControl::updateInterval() {
    // Check the current oscilloscope state everytime 25% of the time the buffer
    // should be refilled
    if (isRollMode())
        cycleTime = (int)((double)getPacketSize() / (isFastRate() ? 1 : specification->channels) /
                          controlsettings.samplerate.current * 250);
    else
        cycleTime = (int)((double)getRecordLength() / controlsettings.samplerate.current * 250);

    // Not more often than every 10 ms though but at least once every second
    cycleTime = qBound(10, cycleTime, 1000);
}

bool HantekDsoControl::isRollMode() const {
    return controlsettings.samplerate.limits->recordLengths[controlsettings.recordLengthId] == UINT_MAX;
}

bool HantekDsoControl::isFastRate() const {
    return controlsettings.samplerate.limits == &specification->samplerate.multi;
}

unsigned HantekDsoControl::getRecordLength() const {
    return controlsettings.samplerate.limits->recordLengths[controlsettings.recordLengthId];
}

Dso::ErrorCode HantekDsoControl::retrieveChannelLevelData() {
    // Get channel level data
    int errorCode = device->controlRead(&controlsettings.cmdGetLimits);
    if (errorCode < 0) {
        qWarning() << tr("Couldn't get channel level data from oscilloscope");
        emit statusMessage(tr("Couldn't get channel level data from oscilloscope"), 0);
        emit communicationError();
        return Dso::ErrorCode::CONNECTION;
    }

    memcpy(controlsettings.offsetLimit, controlsettings.cmdGetLimits.data(),
           sizeof(OffsetsPerGainStep) * specification->channels);

    return Dso::ErrorCode::NONE;
}

unsigned char HantekDsoControl::applyCalData(unsigned char code, uint8_t cal) {
    // SDK dsoGetChannelData semantics (docs/calibration.md §3.3):
    // codes >= 0xFF pass through untouched, others are pedestal-subtracted
    // and clamped at zero.
    if (code >= 0xFF || cal == 0) return code;
    if (code <= cal) return 0;
    return (unsigned char)(code - cal);
}

Dso::ErrorCode HantekDsoControl::retrieveCalibrationData() {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;
    if (!specification->supportsCalibration) return Dso::ErrorCode::UNSUPPORTED;

    const ControlCommand *cmd = getCommand(ControlCode::CONTROL_VALUE);
    if (!cmd) return Dso::ErrorCode::UNSUPPORTED;

    ControlCalData request;
    int errorCode = device->controlRead(&request);
    if (errorCode < 0) {
        qWarning() << tr("Couldn't get calibration data from oscilloscope");
        emit statusMessage(tr("Couldn't get calibration data from oscilloscope"), 0);
        return Dso::ErrorCode::CONNECTION;
    }

    controlsettings.calData = request.getCalData();
    controlsettings.calDataValid = true;
    return Dso::ErrorCode::NONE;
}

Dso::ErrorCode HantekDsoControl::getCalData(uint8_t &cal) {
    Dso::ErrorCode rc = retrieveCalibrationData();
    if (rc == Dso::ErrorCode::NONE) cal = controlsettings.calData;
    return rc;
}

Dso::ErrorCode HantekDsoControl::setCalData(uint8_t cal) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;
    if (!specification->supportsCalibration) return Dso::ErrorCode::UNSUPPORTED;
    if (cal == 0xFF || cal > CALIBRATION_MAX_PLAUSIBLE) return Dso::ErrorCode::PARAMETER;

    ControlCalData request;
    request.setCalData(cal);
    if (device->controlWrite(&request) < 0) {
        qWarning() << tr("Couldn't set calibration data on oscilloscope");
        emit statusMessage(tr("Couldn't set calibration data on oscilloscope"), 0);
        return Dso::ErrorCode::CONNECTION;
    }

    // Read back and require equality (§6 step 6).
    uint8_t readback = 0;
    Dso::ErrorCode rc = getCalData(readback);
    if (rc != Dso::ErrorCode::NONE) return rc;
    if (readback != cal) {
        qWarning() << tr("Calibration read-back mismatch: wrote %1, read %2").arg(cal).arg(readback);
        emit statusMessage(tr("Calibration read-back mismatch"), 0);
        return Dso::ErrorCode::CONNECTION;
    }
    // Cache already updated by getCalData() via retrieveCalibrationData().
    return Dso::ErrorCode::NONE;
}

namespace {
/// Sub-LSB centre of pooled raw codes: trimmed mean (5% tails dropped).
/// With thousands of samples this resolves well below one ADC code,
/// unlike a median; the affine correction is in double code units.
/// Robust sub-LSB centre of one frame's codes: median, then a mean of
/// the samples within ±3 codes of it. The median anchor makes the
/// estimator immune to the occasional wild frame / pickup burst that
/// a plain pooled mean would smear into the centre, while the
/// windowed mean still resolves well below 1 code.
double centreOf(std::vector<uint8_t> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const double med = values[values.size() / 2];
    double sum = 0.0;
    size_t n = 0;
    for (uint8_t v : values)
        if (std::abs((double)v - med) <= 3.0) { sum += v; ++n; }
    return n ? sum / (double)n : med;
}

/// Combine per-frame centres: median of frames (burst-proof), plus the
/// standard error of the frame centres as a quality measure.
double combineFrames(const std::vector<double> &centres, double *stderrOut = nullptr) {
    if (stderrOut) *stderrOut = 0.0;
    if (centres.empty()) return 0.0;
    std::vector<double> sorted = centres;
    std::sort(sorted.begin(), sorted.end());
    const double med = sorted[sorted.size() / 2];
    double sum = 0.0;
    size_t n = 0;
    for (double v : centres)
        if (std::abs(v - med) <= 1.0) { sum += v; ++n; }
    if (stderrOut && n > 1) {
        const double mean = sum / (double)n;
        double sq = 0.0;
        for (double v : centres)
            if (std::abs(v - med) <= 1.0) sq += (v - mean) * (v - mean);
        *stderrOut = std::sqrt(sq / (double)(n - 1) / (double)n);
    }
    return n ? sum / (double)n : med;
}

double medianOf(std::vector<uint8_t> values) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    size_t n = values.size();
    return (n % 2) ? values[n / 2] : 0.5 * (values[n / 2 - 1] + values[n / 2]);
}
} // namespace

int HantekDsoControl::calibrationCandidate(double centreCh1, double centreCh2) const {
    auto ideal = [this](double centre, unsigned ch) {
        const double zero = controlsettings.voltage[ch].offsetReal * 255.0;
        return (int)std::lround(centre - zero);
    };
    int candidate = ideal(centreCh1, 0);
    if (specification->channels > 1) candidate = std::max(candidate, ideal(centreCh2, 1));
    return qBound(0, candidate, 0xFE);
}

void HantekDsoControl::calibrationCollectFrame(const std::vector<unsigned char> &rawData) {
    // Stability-gated settle. A fixed discard count is not enough
    // after a gain/offset/mode switch: captures already in flight
    // still carry the previous analog configuration for several
    // cycles. Discard at least calibrationSettleFramesLeft frames,
    // then keep discarding while consecutive frame centres (either
    // channel) jump by more than 0.25 codes, bounded so a genuinely
    // noisy input cannot stall calibration forever.
    {
        const unsigned chs = specification->channels;
        double worstJump = 0.0;
        bool haveRef = !std::isnan(calibrationLastSettleCentre[0]);
        for (unsigned ch = 0; ch < chs && ch < 2; ++ch) {
            if (rawData.size() < chs) break;
            // Per-channel frame vector, same deinterleave as pooling below.
            std::vector<uint8_t> fr;
            fr.reserve(rawData.size() / chs + 1);
            for (size_t i = chs - 1 - ch; i < rawData.size(); i += chs) fr.push_back(rawData[i]);
            const double fc = centreOf(fr);
            if (haveRef && !std::isnan(calibrationLastSettleCentre[ch]))
                worstJump = std::max(worstJump, std::abs(fc - calibrationLastSettleCentre[ch]));
            calibrationLastSettleCentre[ch] = fc;
        }
        const bool unstable = haveRef && worstJump > 0.25;
        if (calibrationSettleFramesLeft > 0 || (unstable && calibrationSettleDiscarded < 12)) {
            if (calibrationSettleFramesLeft > 0) --calibrationSettleFramesLeft;
            ++calibrationSettleDiscarded;
            return;
        }
    }
    if (calibrationFramesDone == 0) {
        for (unsigned ch = 0; ch < specification->channels && ch < 2; ++ch)
            calibrationOffsetReal[ch] = controlsettings.voltage[ch].offsetReal;
    }
    // 8-bit interleaved layout (DSO-2150 normal mode): channel c samples are
    // at rawData[channels-1-c + k*channels]. Rotation by trigger point does
    // not affect statistics, so no de-rotation here.
    const unsigned channels = specification->channels;
    if (rawData.size() < channels) return;
    for (unsigned ch = 0; ch < channels && ch < 2; ++ch) {
        std::vector<uint8_t> frame;
        frame.reserve(rawData.size() / channels + 1);
        for (size_t i = channels - 1 - ch; i < rawData.size(); i += channels)
            frame.push_back(rawData[i]);
        calibrationFrameCentres[ch].push_back(centreOf(frame));
    }
    ++calibrationFramesDone;

    const double c1 = combineFrames(calibrationFrameCentres[0]);
    const double c2 = channels > 1 ? combineFrames(calibrationFrameCentres[1]) : c1;
    const int candidate = calibrationCandidate(c1, c2);
    emit calibrationProgress(calibrationFramesDone, calibrationFramesWanted, c1, c2, candidate);

    if (calibrationFramesDone >= calibrationFramesWanted) calibrationFinish();
}

void HantekDsoControl::startCalibration(int frames) {
    if (!device->isConnected() || !specification->supportsCalibration || calibrationActive) {
        emit calibrationFailed(tr("Calibration is not available on this device."));
        return;
    }
    if (frames < 1) frames = 1;

    // Snapshot user settings; they are restored verbatim afterwards.
    calSaved.wasSampling = sampling;
    calibrationWasSampling = sampling;

    calSaved.recordLengthId = controlsettings.recordLengthId;
    calSaved.triggerMode = controlsettings.trigger.mode;

    // Refresh the applied byte so the user sees the true current value.
    uint8_t current = 0;
    if (getCalData(current) != Dso::ErrorCode::NONE) {
        emit calibrationFailed(tr("Couldn't read the current calibration from the oscilloscope."));
        return;
    }

    // Measure at the user's current gain/offset/coupling: the ADC zero in
    // raw codes depends on the analog configuration, so transferring a
    // centre measured elsewhere (e.g. forcing 0.08 V/div, offset 0.5)
    // introduces a config-dependent error of several codes. Only the
    // trigger mode (forced frames without a real edge) and the record
    // length (smallest non-roll, for frame rate) are changed — and both
    // are restored in calibrationFinish()/cancelCalibration().
    enableSampling(false);
    for (unsigned ch = 0; ch < specification->channels; ++ch) setChannelUsed(ch, true);
    setRecordLength(1); // smallest non-roll record length
    setTriggerMode(Dso::TriggerMode::WAIT_FORCE);

    calibrationRawCodes[0].clear();
    calibrationRawCodes[1].clear();
    calibrationFrameCentres[0].clear();
    calibrationFrameCentres[1].clear();
    calibrationFramesDone = 0;
    calibrationFramesWanted = frames;
    calibrationSettleFramesLeft = 2;
    calibrationSettleDiscarded = 0;
    calibrationLastSettleCentre[0] = calibrationLastSettleCentre[1] = std::nan("");
    calibrationActive = true;

    enableSampling(true);
}

void HantekDsoControl::measureCalibrationPoint(int frames) {
    if (!device->isConnected() || !specification->supportsCalibration || calibrationActive) {
        emit calibrationFailed(tr("Calibration is not available on this device."));
        return;
    }
    if (frames < 1) frames = 1;
    calSaved.wasSampling = sampling;
    calibrationWasSampling = sampling;
    calSaved.recordLengthId = controlsettings.recordLengthId;
    calSaved.triggerMode = controlsettings.trigger.mode;

    enableSampling(false);
    for (unsigned ch = 0; ch < specification->channels; ++ch) setChannelUsed(ch, true);
    setRecordLength(1);
    setTriggerMode(Dso::TriggerMode::WAIT_FORCE);

    calibrationRawCodes[0].clear();
    calibrationRawCodes[1].clear();
    calibrationFrameCentres[0].clear();
    calibrationFrameCentres[1].clear();
    calibrationFramesDone = 0;
    calibrationFramesWanted = frames;
    calibrationSettleFramesLeft = 2;
    calibrationSettleDiscarded = 0;
    calibrationLastSettleCentre[0] = calibrationLastSettleCentre[1] = std::nan("");
    calibrationActive = true;
    enableSampling(true);
}

void HantekDsoControl::setGainCalibrationTable(const std::vector<std::vector<QPair<double, double>>> &table) {
    if (table.size() == specification->channels) controlsettings.gainCalibration = table;
}

void HantekDsoControl::setBiasCalibrationTable(
    const std::vector<std::vector<std::vector<Dso::ControlSettings::BiasKnot>>> &table) {
    if (table.size() == specification->channels) controlsettings.biasCalibration = table;
}

namespace {
/// Interpolated (A+, A-, B+, zeroCode) at DAC fraction f from sorted
/// bias knots; clamps outside the tabulated range. Returns false
/// when no knots. B+ is the positive-side intercept; the negative
/// intercept follows from continuity at zeroCode.
bool biasABAt(const std::vector<Dso::ControlSettings::BiasKnot> &knots, double f,
              double &aPosOut, double &aNegOut, double &bOut, double &zeroOut) {
    if (knots.empty()) return false;
    if (f <= knots.front().fraction) {
        aPosOut = knots.front().a; aNegOut = knots.front().aNeg; bOut = knots.front().b; zeroOut = knots.front().zero; return true;
    }
    if (f >= knots.back().fraction) {
        aPosOut = knots.back().a; aNegOut = knots.back().aNeg; bOut = knots.back().b; zeroOut = knots.back().zero; return true;
    }
    for (size_t k = 1; k < knots.size(); ++k) {
        if (f <= knots[k].fraction) {
            const double f0 = knots[k - 1].fraction, f1 = knots[k].fraction;
            if (f1 == f0) { aPosOut = knots[k].a; aNegOut = knots[k].aNeg; bOut = knots[k].b; zeroOut = knots[k].zero; return true; }
            const double w = (f - f0) / (f1 - f0);
            aPosOut = knots[k - 1].a + (knots[k].a - knots[k - 1].a) * w;
            aNegOut = knots[k - 1].aNeg + (knots[k].aNeg - knots[k - 1].aNeg) * w;
            bOut = knots[k - 1].b + (knots[k].b - knots[k - 1].b) * w;
            zeroOut = knots[k - 1].zero + (knots[k].zero - knots[k - 1].zero) * w;
            return true;
        }
    }
    aPosOut = knots.back().a; aNegOut = knots.back().aNeg; bOut = knots.back().b; zeroOut = knots.back().zero;
    return true;
}
} // namespace

void HantekDsoControl::calibrationFinish() {
    calibrationActive = false;

    double se1 = 0.0, se2 = 0.0;
    const double c1 = combineFrames(calibrationFrameCentres[0], &se1);
    const double c2 = specification->channels > 1 ? combineFrames(calibrationFrameCentres[1], &se2) : c1;
    if (se1 > 0.05 || se2 > 0.05)
        emit statusMessage(tr("Calibration point centre uncertain (±%1 codes) — check input stability.")
                               .arg(std::max(se1, se2), 0, 'f', 2),
                           0);
    const int oldCal = controlsettings.calDataValid ? controlsettings.calData : 0;
    const int candidate = calibrationCandidate(c1, c2);

    // Restore only what startCalibration changed (record length, trigger
    // mode); gain/offset/coupling were never touched.
    enableSampling(false);
    setRecordLength(calSaved.recordLengthId);
    setTriggerMode(calSaved.triggerMode);
    if (calibrationWasSampling) enableSampling(true);

    emit calibrationFinished(candidate, oldCal, c1, c2, calibrationOffsetReal[0], calibrationOffsetReal[1]);
}

void HantekDsoControl::cancelCalibration() {
    if (!calibrationActive) return;
    calibrationActive = false;
    enableSampling(false);
    setRecordLength(calSaved.recordLengthId);
    setTriggerMode(calSaved.triggerMode);
    if (calibrationWasSampling) enableSampling(true);
}

unsigned HantekDsoControl::calculateTriggerPoint(unsigned value) {
    unsigned result = value;

    // Each set bit inverts all bits with a lower value
    for (unsigned bitValue = 1; bitValue; bitValue <<= 1)
        if (result & bitValue) result ^= bitValue - 1;

    return result;
}

std::pair<int, unsigned> HantekDsoControl::getCaptureState() const {
    int errorCode;

    if (!specification->supportsCaptureState) return std::make_pair(CAPTURE_READY, 0);

    errorCode = bulkCommand(getCommand(BulkCode::GETCAPTURESTATE), 1);
    if (errorCode < 0) {
        qWarning() << "Getting capture state failed: " << libUsbErrorString(errorCode);
        return std::make_pair(CAPTURE_ERROR, 0);
    }

    BulkResponseGetCaptureState response;
    errorCode = device->bulkRead(&response);
    if (errorCode < 0) {
        qWarning() << "Getting capture state failed: " << libUsbErrorString(errorCode);
        return std::make_pair(CAPTURE_ERROR, 0);
    }

    return std::make_pair((int)response.getCaptureState(), response.getTriggerPoint());
}

std::vector<unsigned char> HantekDsoControl::getSamples(unsigned &previousSampleCount) const {
    int errorCode;
    if (!specification->useControlNoBulk) {
        // Request data
        errorCode = bulkCommand(getCommand(BulkCode::GETDATA), 1);
    } else {
        errorCode = device->controlWrite(getCommand(ControlCode::CONTROL_ACQUIIRE_HARD_DATA));
    }
    if (errorCode < 0) {
        qWarning() << "Getting sample data failed: " << libUsbErrorString(errorCode);
        emit communicationError();
        return std::vector<unsigned char>();
    }

    unsigned totalSampleCount = this->getSampleCount();

    // To make sure no samples will remain in the scope buffer, also check the
    // sample count before the last sampling started
    if (totalSampleCount < previousSampleCount) {
        std::swap(totalSampleCount, previousSampleCount);
    } else {
        previousSampleCount = totalSampleCount;
    }

    unsigned dataLength = (specification->sampleSize > 8) ? totalSampleCount * 2 : totalSampleCount;

    // Save raw data to temporary buffer
    std::vector<unsigned char> data(dataLength);
    int errorcode = device->bulkReadMulti(data.data(), dataLength);
    if (errorcode < 0) {
        qWarning() << "Getting sample data failed: " << libUsbErrorString(errorcode);
        return std::vector<unsigned char>();
    }
    data.resize((size_t)errorcode);

    // static unsigned id = 0;
    // ++id;
    // timestampDebug(QString("Received packet %1").arg(id));

    return data;
}

void HantekDsoControl::convertRawDataToSamples(const std::vector<unsigned char> &rawData) {
    const size_t totalSampleCount = (specification->sampleSize > 8) ? rawData.size() / 2 : rawData.size();

    // TEMPORARY diagnostic for fast-rate trigger alignment: log the device
    // trigger point and the configured pretrigger in interleaved samples.
    // In steady triggering, (trigger index - rotation) must equal the
    // pretrigger count; comparing point against totalSampleCount/local rate
    // across mode switches identifies the firmware's counting units.
    if (isFastRate()) {
        static int diagCount = 0;
        if (++diagCount <= 30 || diagCount % 60 == 0) {
            double preInterleaved = controlsettings.trigger.position * controlsettings.samplerate.current;
            qWarning() << "FASTRATE-DIAG point=" << controlsettings.trigger.point
                       << "total=" << totalSampleCount << "rate=" << controlsettings.samplerate.current
                       << "recLen=" << getRecordLength() << "posSec=" << controlsettings.trigger.position
                       << "preInterleaved=" << preInterleaved << "rawBytes=" << rawData.size();
        }
    }

    QWriteLocker locker(&result.lock);
    result.samplerate = controlsettings.samplerate.current;
    result.append = isRollMode();
    // Prepare result buffers
    result.data.resize(specification->channels);
    for (ChannelID channelCounter = 0; channelCounter < specification->channels; ++channelCounter)
        result.data[channelCounter].clear();

    const unsigned extraBitsSize = specification->sampleSize - 8;            // Number of extra bits
    const unsigned short extraBitsMask = (0x00ff << extraBitsSize) & 0xff00; // Mask for extra bits extraction

    // Convert channel data
    if (isFastRate()) {
        // Fast rate mode, one channel is using all buffers
        ChannelID channel = 0;
        for (; channel < specification->channels; ++channel) {
            if (controlsettings.voltage[channel].used) break;
        }

        if (channel >= specification->channels) return;

        // Resize sample vector
        result.data[channel].resize(totalSampleCount);

        const unsigned gainID = controlsettings.voltage[channel].gain;
        const unsigned short limit = specification->voltageLimit[channel][gainID];
        const double offset = controlsettings.voltage[channel].offsetReal;
        const double gainStep = specification->gain[gainID].gainSteps;

        // Convert data from the oscilloscope and write it into the sample buffer.
        // In fast-rate mode the device trigger point counts interleaved
        // samples (the units of the full record length), unlike normal mode
        // where it counts per-channel samples and the byte offset is point*2.
        unsigned bufferPosition = controlsettings.trigger.point;
        if (specification->sampleSize > 8) {
            for (unsigned pos = 0; pos < totalSampleCount; ++pos, ++bufferPosition) {
                if (bufferPosition >= totalSampleCount) bufferPosition %= totalSampleCount;

                const unsigned short low = rawData[bufferPosition];
                const unsigned extraBitsPosition = bufferPosition % specification->channels;
                const unsigned shift = (8 - (specification->channels - 1 - extraBitsPosition) * extraBitsSize);
                const unsigned short high =
                    ((unsigned short int)rawData[totalSampleCount + bufferPosition - extraBitsPosition] << shift) &
                    extraBitsMask;

                result.data[channel][pos] = ((double)(low + high) / limit - offset) * gainStep;
            }
        } else {
            for (unsigned pos = 0; pos < totalSampleCount; ++pos, ++bufferPosition) {
                if (bufferPosition >= totalSampleCount) bufferPosition %= totalSampleCount;

                double dataBuf = (double)((int)rawData[bufferPosition]);
                result.data[channel][pos] = (dataBuf / limit - offset) * gainStep;
            }
        }
    } else {
        // Normal mode, channels are using their separate buffers
        for (ChannelID channel = 0; channel < specification->channels; ++channel) {
            result.data[channel].resize(totalSampleCount / specification->channels);

            const unsigned gainID = controlsettings.voltage[channel].gain;
            const unsigned short limit = specification->voltageLimit[channel][gainID];
            const double offset = controlsettings.voltage[channel].offsetReal;
            const double gainStep = specification->gain[gainID].gainSteps;
            int shiftDataBuf = 0;

            // Convert data from the oscilloscope and write it into the sample buffer
            unsigned bufferPosition = controlsettings.trigger.point * 2;
            if (specification->sampleSize > 8) {
                // Additional most significant bits after the normal data
                unsigned extraBitsIndex = 8 - channel * 2; // Bit position offset for extra bits extraction

                for (unsigned realPosition = 0; realPosition < result.data[channel].size();
                     ++realPosition, bufferPosition += specification->channels) {
                    if (bufferPosition >= totalSampleCount) bufferPosition %= totalSampleCount;

                    const unsigned short low = rawData[bufferPosition + specification->channels - 1 - channel];
                    const unsigned short high =
                        ((unsigned short int)rawData[totalSampleCount + bufferPosition] << extraBitsIndex) &
                        extraBitsMask;

                    result.data[channel][realPosition] = ((double)(low + high) / limit - offset) * gainStep;
                }
            } else if (device->getModel()->ID == ModelDSO6022BE::ID) {
                // if device is 6022BE, drop heading & trailing samples
                const unsigned DROP_DSO6022_HEAD = 0x410;
                const unsigned DROP_DSO6022_TAIL = 0x3F0;
                if (!isRollMode()) {
                    result.data[channel].resize(result.data[channel].size() - (DROP_DSO6022_HEAD + DROP_DSO6022_TAIL));
                    // if device is 6022BE, offset DROP_DSO6022_HEAD incrementally
                    bufferPosition += DROP_DSO6022_HEAD * 2;
                }
                bufferPosition += channel;
                shiftDataBuf = 0x83;
            } else {
                bufferPosition += specification->channels - 1 - channel;
            }
            for (unsigned pos = 0; pos < result.data[channel].size();
                 ++pos, bufferPosition += specification->channels) {
                if (bufferPosition >= totalSampleCount) bufferPosition %= totalSampleCount;
                unsigned char code = rawData[bufferPosition];
                // DSO-2150 zero-offset pedestal, applied host-side (§8.3).
                if (specification->supportsCalibration && controlsettings.calDataValid)
                    code = applyCalData(code, controlsettings.calData);
                double dataBuf = (double)((int)code);
                // Per-range host-side affine correction in code space (§9),
                // before offsetReal/gainStep conversion. Identity if unmeasured.
                if (specification->supportsCalibration && channel < controlsettings.gainCalibration.size() &&
                    gainID < controlsettings.gainCalibration[channel].size()) {
                    const auto &[a, b] = controlsettings.gainCalibration[channel][gainID];
                    // Bias knots v2 (Proposal B): at off-centre DAC the
                    // effective affine itself changes (gain-at-bias);
                    // replace (a, b) by the interpolated (A(f), B(f)).
                    // The 0-div knot carries (a, b), so centre behaviour
                    // is unchanged. No knots = plain affine as before.
                    double aEff = a, bEff = b;
                    if (channel < controlsettings.biasCalibration.size() &&
                        gainID < controlsettings.biasCalibration[channel].size()) {
                        double aPos = a, aNeg = a, bBias = b, zeroCode = offset * 255.0;
                        if (biasABAt(controlsettings.biasCalibration[channel][gainID], offset, aPos, aNeg, bBias, zeroCode)) {
                            // Asymmetric gain-at-bias: sign is taken about
                            // this knot's grounded zero code. B+ is the
                            // positive-side intercept; the negative-side
                            // intercept follows from continuity at zeroCode
                            // (both half-lines render zero volts there).
                            if (dataBuf >= zeroCode) {
                                aEff = aPos;
                                bEff = bBias;
                            } else {
                                aEff = aNeg;
                                bEff = bBias + (aPos - aNeg) * zeroCode;
                            }
                        }
                    }
                    dataBuf = aEff * dataBuf + bEff;
                }
                dataBuf -= shiftDataBuf;
                result.data[channel][pos] = (dataBuf / limit - offset) * gainStep;
            }
        }
    }
}

/// \brief Samplerate presets of the given limits, ascending: the raw physical
/// rates (maximum and the samplerate-ID rates base, base/2, base/5 - i.e.
/// downsampler encodings 0, 1, 2 and 5), followed by coarse 1-2-5-per-decade
/// downsampler steps (10, 20, 50, 100, ...) down to the model's maximum
/// downsampler, so the full rate/window range stays reachable without the
/// thousands of interpolated micro-steps every-integer downsampling caused.
/// All steps are exact hardware combinations; selection only ever snaps to
/// this list. Derived only from the model's ControlSpecification, never
/// per-model values. The device does not report these; they are hard-coded
/// per model in models/model*.cpp. Rates are returned without the buffer
/// divider applied; the caller divides by bufferDividers[recordLengthId].
static QList<double> presetSamplerates(const Dso::ControlSpecification *specification,
                                       const ControlSamplerateLimits *limits) {
    QList<double> rates;
    if (specification->isFixedSamplerateDevice) {
        for (auto &v : specification->fixedSampleRates) rates << v.samplerate;
    } else {
        rates << limits->base / 5.0 << limits->base / 2.0 << limits->base << limits->max;
        // Coarse downsampler decades below base/5 (all even, as the
        // SETTRIGGERANDSAMPLERATE encoding requires >= 6 even values).
        for (unsigned d = 10; d <= limits->maxDownsampler; d *= 10) {
            rates << limits->base / d;
            if (d * 2 <= limits->maxDownsampler) rates << limits->base / (d * 2.0);
            if (d * 5 <= limits->maxDownsampler) rates << limits->base / (d * 5.0);
        }
        if (limits->maxDownsampler >= 6)
            rates << limits->base / limits->maxDownsampler;
    }
    std::sort(rates.begin(), rates.end());
    rates.erase(std::unique(rates.begin(), rates.end()), rates.end());
    return rates;
}

/// \brief Downsampler encoding a preset rate: 0=max, otherwise base/rate
/// (1=base, 2=base/2, 5=base/5, 10, 20, 50, ... for the coarse steps).
static unsigned presetDownsampler(const ControlSamplerateLimits *limits, double rate) {
    if (rate >= limits->max) return 0;
    return (unsigned)llround(limits->base / rate);
}

double HantekDsoControl::getBestSamplerate(double samplerate, bool fastRate, bool maximum,
                                           unsigned *downsampler) const {
    // Abort if the input value is invalid
    if (samplerate <= 0.0) return 0.0;

    // Get samplerate specifications for this mode and model
    const ControlSamplerateLimits *limits;
    if (fastRate)
        limits = &(specification->samplerate.multi);
    else
        limits = &(specification->samplerate.single);

    // Snap to the preset list only (raw rates plus coarse downsampler
    // decades at the current buffer divider) - never interpolate.
    // maximum=false: smallest preset >= requested (never slower than asked);
    // maximum=true: largest preset <= requested (never faster than the window
    // allows), clamped to the preset range at both ends.
    double divider = specification->bufferDividers[controlsettings.recordLengthId];
    QList<double> presets = presetSamplerates(specification, limits);
    double bestSamplerate = presets.first() / divider;
    if (maximum) {
        for (double preset : presets)
            if (preset / divider <= samplerate) bestSamplerate = preset / divider;
    } else {
        bestSamplerate = presets.last() / divider;
        for (double preset : presets) {
            if (preset / divider >= samplerate) {
                bestSamplerate = preset / divider;
                break;
            }
        }
    }

    if (downsampler) *downsampler = presetDownsampler(limits, bestSamplerate * divider);
    return bestSamplerate;
}

unsigned HantekDsoControl::getSampleCount() const {
    if (isRollMode()) {
        // TODO handle libusb error
        return getPacketSize();
    } else {
        if (isFastRate())
            return getRecordLength();
        else
            return getRecordLength() * specification->channels;
    }
}

unsigned HantekDsoControl::updateRecordLength(RecordLengthID index) {
    if (index >= controlsettings.samplerate.limits->recordLengths.size()) return 0;

    switch (specification->cmdSetRecordLength) {
    case BulkCode::SETTRIGGERANDSAMPLERATE:
        modifyCommand<BulkSetTriggerAndSamplerate>(BulkCode::SETTRIGGERANDSAMPLERATE)->setRecordLength(index);
        break;

    case BulkCode::DSETBUFFER:
        if (specification->cmdSetPretrigger == BulkCode::FSETBUFFER) {
            modifyCommand<BulkSetRecordLength2250>(BulkCode::DSETBUFFER)->setRecordLength(index);
        } else {
            // SetBuffer5200 bulk command for record length
            BulkSetBuffer5200 *commandSetBuffer5200 = modifyCommand<BulkSetBuffer5200>(BulkCode::DSETBUFFER);

            commandSetBuffer5200->setUsedPre(DTriggerPositionUsed::ON);
            commandSetBuffer5200->setUsedPost(DTriggerPositionUsed::ON);
            commandSetBuffer5200->setRecordLength(index);
        }

        break;

    default:
        return 0;
    }

    // Check if the divider has changed and adapt samplerate limits accordingly
    bool bDividerChanged =
        specification->bufferDividers[index] != specification->bufferDividers[controlsettings.recordLengthId];

    controlsettings.recordLengthId = index;

    if (bDividerChanged) {
        this->updateSamplerateLimits();

        // Samplerate dividers changed, recalculate it
        this->restoreTargets();
    } else {
        // Buffer changed at constant divider (e.g. explicit samplerate/time
        // forcing the largest buffer): the exact rate/window step lists are
        // per-buffer, so refresh them here too - every path that changes the
        // record length goes through this function.
        this->updateSamplerateLimits();
    }

    return controlsettings.samplerate.limits->recordLengths[index];
}

unsigned HantekDsoControl::updateSamplerate(unsigned downsampler, bool fastRate) {
    // Get samplerate limits
    const ControlSamplerateLimits *limits =
        fastRate ? &specification->samplerate.multi : &specification->samplerate.single;

    // Set the calculated samplerate
    switch (specification->cmdSetSamplerate) {
    case BulkCode::SETTRIGGERANDSAMPLERATE: {
        short int downsamplerValue = 0;
        unsigned char samplerateId = 0;
        bool downsampling = false;

        if (downsampler <= 5) {
            // All dividers up to 5 are done using the special samplerate IDs
            if (downsampler == 0 && limits->base >= limits->max)
                samplerateId = 1;
            else if (downsampler <= 2)
                samplerateId = downsampler;
            else { // Downsampling factors 3 and 4 are not supported
                samplerateId = 3;
                downsampler = 5;
                downsamplerValue = (short int)0xffff;
            }
        } else {
            // For any dividers above the downsampling factor can be set directly
            downsampler &= ~0x0001; // Only even values possible
            downsamplerValue = (short int)(0x10001 - (downsampler >> 1));

            downsampling = true;
        }

        // Pointers to needed commands
        BulkSetTriggerAndSamplerate *commandSetTriggerAndSamplerate =
            modifyCommand<BulkSetTriggerAndSamplerate>(BulkCode::SETTRIGGERANDSAMPLERATE);

        // Store if samplerate ID or downsampling factor is used
        commandSetTriggerAndSamplerate->setDownsamplingMode(downsampling);
        // Store samplerate ID
        commandSetTriggerAndSamplerate->setSamplerateId(samplerateId);
        // Store downsampling factor
        commandSetTriggerAndSamplerate->setDownsampler(downsamplerValue);
        // Set fast rate when used
        commandSetTriggerAndSamplerate->setFastRate(fastRate);

        break;
    }
    case BulkCode::CSETTRIGGERORSAMPLERATE: {
        // Split the resulting divider into the values understood by the device
        // The fast value is kept at 4 (or 3) for slow sample rates
        long int valueSlow = qMax(((long int)downsampler - 3) / 2, (long int)0);
        unsigned char valueFast = downsampler - valueSlow * 2;

        // Pointers to needed commands
        BulkSetSamplerate5200 *commandSetSamplerate5200 =
            modifyCommand<BulkSetSamplerate5200>(BulkCode::CSETTRIGGERORSAMPLERATE);
        BulkSetTrigger5200 *commandSetTrigger5200 =
            modifyCommand<BulkSetTrigger5200>(BulkCode::ESETTRIGGERORSAMPLERATE);

        // Store samplerate fast value
        commandSetSamplerate5200->setSamplerateFast(4 - valueFast);
        // Store samplerate slow value (two's complement)
        commandSetSamplerate5200->setSamplerateSlow(valueSlow == 0 ? 0 : 0xffff - valueSlow);
        // Set fast rate when used
        commandSetTrigger5200->setFastRate(fastRate);

        break;
    }
    case BulkCode::ESETTRIGGERORSAMPLERATE: {
        // Pointers to needed commands
        BulkSetSamplerate2250 *commandSetSamplerate2250 =
            modifyCommand<BulkSetSamplerate2250>(BulkCode::ESETTRIGGERORSAMPLERATE);

        bool downsampling = downsampler > 1;
        // Store downsampler state value
        commandSetSamplerate2250->setDownsampling(downsampling);
        // Store samplerate value
        commandSetSamplerate2250->setSamplerate(downsampling ? 0x10001 - downsampler : 0);
        // Set fast rate when used
        commandSetSamplerate2250->setFastRate(fastRate);

        break;
    }
    default:
        return UINT_MAX;
    }

    // Update settings
    bool fastRateChanged = fastRate != (controlsettings.samplerate.limits == &specification->samplerate.multi);
    if (fastRateChanged) { controlsettings.samplerate.limits = limits; }

    controlsettings.samplerate.downsampler = downsampler;
    if (downsampler)
        controlsettings.samplerate.current = controlsettings.samplerate.limits->base /
                                             specification->bufferDividers[controlsettings.recordLengthId] /
                                             downsampler;
    else
        controlsettings.samplerate.current =
            controlsettings.samplerate.limits->max / specification->bufferDividers[controlsettings.recordLengthId];

    // Update dependencies
    this->setPretriggerPosition(controlsettings.trigger.position);

    // Emit signals for changed settings
    if (fastRateChanged) {
        emit availableRecordLengthsChanged(controlsettings.samplerate.limits->recordLengths);
        // Limits changed: refresh samplerate min/max and the exact rate/window
        // step lists for the new limits (otherwise the spinboxes keep the old
        // limits' range, e.g. topping out at the single-channel max).
        updateSamplerateLimits();
        emit recordLengthChanged(getRecordLength());
    }

    // Check for Roll mode
    if (!isRollMode()) emit recordTimeChanged((double)getRecordLength() / controlsettings.samplerate.current);
    emit samplerateChanged(controlsettings.samplerate.current);

    return downsampler;
}

void HantekDsoControl::restoreTargets() {
    if (controlsettings.samplerate.target.samplerateSet == ControlSettingsSamplerateTarget::Samplerrate)
        this->setSamplerate();
    else
        this->setRecordTime();
}


/// \brief One selectable (rate, window) combination for a buffer: rate_i with
/// window_i = recordLength/rate_i. Both horizontal selectors walk this single
/// ordered list (rates ascending = windows descending), so stepping either
/// one moves exactly one combination, with the paired value following.
struct RateWindowCombination {
    const ControlSamplerateLimits *limits;
    unsigned recordLengthId;
    unsigned recordLength;
    double rate;
    double window;
};

/// \brief All combinations for the active limits at their largest buffer -
/// the buffer explicit rate/window selections default to. In single-channel
/// use both limit sets are relevant, but combinations are deduplicated by
/// window (keeping the faster rate): e.g. on the DSO-2150 every single-channel
/// window equals a multi-channel one at twice the rate and half the buffer,
/// so single-only rates like 25MS/s must not appear as extra steps.
static QList<RateWindowCombination> rateWindowCombinations(const Dso::ControlSpecification *specification,
                                                           const ControlSamplerateLimits *single,
                                                           const ControlSamplerateLimits *multi, bool bothLimits) {
    QList<RateWindowCombination> combos;
    auto addLimits = [&](const ControlSamplerateLimits *limits) {
        unsigned bufferId = maxRecordLengthId(limits);
        double divider = specification->bufferDividers[bufferId];
        unsigned recLen = limits->recordLengths[bufferId];
        if (recLen == UINT_MAX) return;
        for (double preset : presetSamplerates(specification, limits)) {
            double rate = preset / divider;
            combos.append({limits, bufferId, recLen, rate, recLen / rate});
        }
    };
    if (bothLimits) {
        addLimits(multi); // first: wins window ties (faster rate, interleaved)
        addLimits(single);
    } else {
        addLimits(single);
    }
    // Dedupe by window, keeping the highest rate for each window: sort by
    // rate descending so the fastest combination is kept first, then
    // restore ascending order for the returned list.
    std::sort(combos.begin(), combos.end(),
              [](const RateWindowCombination &a, const RateWindowCombination &b) { return a.rate > b.rate; });
    QList<RateWindowCombination> deduped;
    for (auto &combo : combos) {
        bool duplicate = false;
        for (auto &kept : deduped)
            if (fabs(kept.window - combo.window) <= 1e-12 * combo.window) duplicate = true;
        if (!duplicate) deduped.append(combo);
    }
    std::sort(deduped.begin(), deduped.end(),
              [](const RateWindowCombination &a, const RateWindowCombination &b) { return a.rate < b.rate; });
    return deduped;
}

/// \brief Apply the largest available record length (the default buffer size).
void HantekDsoControl::useLargestRecordLength() {
    // Id 0 is Roll mode (buffer divider 1000 on all models); the longest
    // triggered capture is the largest finite record length.
    unsigned largest = maxRecordLengthId(controlsettings.samplerate.limits);
    if (largest != controlsettings.recordLengthId) {
        this->updateRecordLength(largest);
    }
}

void HantekDsoControl::updateSamplerateLimits() {
    if (specification->isFixedSamplerateDevice) {
        QList<double> sampleSteps;
        for (auto &v : specification->fixedSampleRates) { sampleSteps << v.samplerate; }
        emit samplerateSet(1, sampleSteps);

        // Exact time windows for the (single) finite buffer: recordLength/rate.
        QList<double> windows;
        unsigned recordLength = getRecordLength();
        if (recordLength != UINT_MAX) {
            for (double rate : sampleSteps) windows << recordLength / rate;
            std::sort(windows.begin(), windows.end());
        }
        emit timeRangeStepsChanged(windows);
        emit samplerateStepsChanged(sampleSteps);
    } else {
        // Works only if the minimum samplerate for normal mode is lower than for fast
        // rate mode, which is the case for all models
        // Both selectors walk one shared combination list for the active
        // buffer(s): rates ascending, windows descending, strictly paired.
        QList<RateWindowCombination> combos = rateWindowCombinations(
            specification, &specification->samplerate.single, &specification->samplerate.multi,
            controlsettings.usedChannels <= 1);
        QList<double> steps;
        QList<double> windows;
        steps.reserve(combos.size());
        windows.reserve(combos.size());
        for (auto &combo : combos) {
            steps << combo.rate;
            windows << combo.window;
        }
        std::sort(windows.begin(), windows.end());
        if (getRecordLength() == UINT_MAX) windows.clear(); // Roll: free scale
        emit samplerateLimitsChanged(steps.first(), steps.last());
        emit samplerateStepsChanged(steps);
        emit timeRangeStepsChanged(windows);
    }
}

Dso::ErrorCode HantekDsoControl::setRecordLength(unsigned index) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    if (!updateRecordLength(index)) return Dso::ErrorCode::PARAMETER;

    restoreTargets();
    setPretriggerPosition(controlsettings.trigger.position);

    emit recordLengthChanged(getRecordLength());
    return Dso::ErrorCode::NONE;
}

Dso::ErrorCode HantekDsoControl::setSamplerate(double samplerate) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    bool explicitValue = samplerate != 0.0;
    if (samplerate == 0.0) {
        samplerate = controlsettings.samplerate.target.samplerate;
    } else {
        controlsettings.samplerate.target.samplerate = samplerate;
        controlsettings.samplerate.target.samplerateSet = ControlSettingsSamplerateTarget::Samplerrate;
    }

    if (!specification->isSoftwareTriggerDevice) {
        if (!explicitValue) {
            // Restore at the current buffer: keep the rate, adjust only the
            // downsampler (buffer was changed explicitly via setRecordLength).
            // Maintain the active limit set across restores (buffer changes
            // must not silently drop e.g. interleaved multi limits at slow
            // rates); only a rate above single.max forces multi.
            bool fastRate = (controlsettings.usedChannels <= 1) &&
                            (controlsettings.samplerate.limits == &specification->samplerate.multi ||
                             samplerate > specification->samplerate.single.max);
            unsigned downsampler = 0;
            getBestSamplerate(samplerate, fastRate, false, &(downsampler));
            if (this->updateSamplerate(downsampler, fastRate) == UINT_MAX)
                return Dso::ErrorCode::PARAMETER;
            emit recordLengthChanged(getRecordLength());
            return Dso::ErrorCode::NONE;
        }

        // Walk the shared combination list: smallest rate >= requested
        // (clamped to the fastest combination), applied wholesale - its
        // limits, its (largest) buffer and its exact rate.
        QList<RateWindowCombination> combos = rateWindowCombinations(
            specification, &specification->samplerate.single, &specification->samplerate.multi,
            controlsettings.usedChannels <= 1);
        const auto *combo = &combos.last();
        for (auto &candidate : combos) {
            if (candidate.rate >= samplerate) {
                combo = &candidate;
                break;
            }
        }
        if (controlsettings.samplerate.limits != combo->limits) controlsettings.samplerate.limits = combo->limits;
        if (controlsettings.recordLengthId != combo->recordLengthId) updateRecordLength(combo->recordLengthId);
        assert(!isRollMode()); // explicit rate/window changes default to the longest buffer

        bool fastRate = combo->limits == &specification->samplerate.multi;
        unsigned downsampler = presetDownsampler(combo->limits, combo->rate *
                                   specification->bufferDividers[combo->recordLengthId]);
        if (this->updateSamplerate(downsampler, fastRate) == UINT_MAX)
            return Dso::ErrorCode::PARAMETER;
        emit recordLengthChanged(getRecordLength());
        return Dso::ErrorCode::NONE;
    } else {
        unsigned sampleId = specification->fixedSampleRates.size() - 1;
        for (unsigned id = 0; id < specification->fixedSampleRates.size(); ++id) {
            if (specification->fixedSampleRates[id].samplerate >= samplerate) {
                sampleId = id;
                break;
            }
        }
        samplerate = specification->fixedSampleRates[sampleId].samplerate;
        modifyCommand<ControlSetTimeDIV>(ControlCode::CONTROL_SETTIMEDIV)
            ->setDiv(specification->fixedSampleRates[sampleId].id);
        controlsettings.samplerate.current = samplerate;

        // Check for Roll mode
        if (!isRollMode())
            emit recordTimeChanged((double)(getRecordLength() - controlsettings.swSampleMargin) /
                                   controlsettings.samplerate.current);
        emit samplerateChanged(controlsettings.samplerate.current);

        return Dso::ErrorCode::NONE;
    }
}

Dso::ErrorCode HantekDsoControl::setRecordTime(double duration) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    bool explicitValue = duration != 0.0;
    if (duration == 0.0) {
        duration = controlsettings.samplerate.target.duration;
    } else {
        controlsettings.samplerate.target.duration = duration;
        controlsettings.samplerate.target.samplerateSet = ControlSettingsSamplerateTarget::Duration;
    }

    if (!specification->isFixedSamplerateDevice) {
        if (!explicitValue) {
            // Restore at the current buffer (see setSamplerate()): keep the
            // requested duration as closely as this buffer allows.
            bool fastRate = controlsettings.usedChannels <= 1;
            const auto *limits = fastRate ? &specification->samplerate.multi : &specification->samplerate.single;
            if (controlsettings.samplerate.limits != limits) controlsettings.samplerate.limits = limits;
            unsigned recordLength = limits->recordLengths[controlsettings.recordLengthId];
            double maxSamplerate = (recordLength == UINT_MAX) ? limits->max : (double)recordLength / duration;
            unsigned downsampler = 1;
            getBestSamplerate(maxSamplerate, fastRate, true, &(downsampler));
            if (this->updateSamplerate(downsampler, fastRate) == UINT_MAX)
                return Dso::ErrorCode::PARAMETER;
            emit recordLengthChanged(getRecordLength());
            return Dso::ErrorCode::NONE;
        }

        // Walk the shared combination list: the shortest window >= requested
        // (clamped to the longest combination), applied wholesale - its
        // limits, its (largest) buffer and its exact paired rate. Stepping
        // the window up/down therefore moves exactly one combination.
        QList<RateWindowCombination> combos = rateWindowCombinations(
            specification, &specification->samplerate.single, &specification->samplerate.multi,
            controlsettings.usedChannels <= 1);
        // Combos are ordered by rate ascending (window descending): start
        // from the longest window (clamp target) and keep the shortest
        // window that is still >= the requested one.
        // The dock round-trips the window through timebase = window/DIVS_TIME
        // and back (xDIVS), which can land a rounding step above the exact
        // list value; a 1e-9 relative tolerance (far below the >= 20% spacing
        // between combinations) keeps an exact pick from snapping up one
        // combination - which made shortening the window by one step a no-op.
        const auto *combo = &combos.first();
        for (auto &candidate : combos) {
            if (candidate.window >= duration * (1.0 - 1e-9) && candidate.window < combo->window) combo = &candidate;
        }
        if (controlsettings.samplerate.limits != combo->limits) controlsettings.samplerate.limits = combo->limits;
        if (controlsettings.recordLengthId != combo->recordLengthId) updateRecordLength(combo->recordLengthId);
        assert(!isRollMode()); // explicit rate/window changes default to the longest buffer

        bool fastRate = combo->limits == &specification->samplerate.multi;
        unsigned downsampler = presetDownsampler(combo->limits, combo->rate *
                                   specification->bufferDividers[combo->recordLengthId]);
        if (this->updateSamplerate(downsampler, fastRate) == UINT_MAX)
            return Dso::ErrorCode::PARAMETER;
        emit recordLengthChanged(getRecordLength());
        return Dso::ErrorCode::NONE;
    } else {
        // For now - we go for the 10240 size sampling - the other seems not to be supported
        // Find highest samplerate using less than 10240 samples to obtain our duration.
        unsigned sampleCount = 10240;
        // Ensure that at least 1/2 of remaining samples are available for SW trigger algorithm
        if (specification->isSoftwareTriggerDevice) {
            sampleCount = (sampleCount - controlsettings.swSampleMargin) / 2;
        }
        unsigned sampleId = 0;
        for (unsigned id = 0; id < specification->fixedSampleRates.size(); ++id) {
            if (specification->fixedSampleRates[id].samplerate * duration < sampleCount) sampleId = id;
        }
        // Usable sample value
        modifyCommand<ControlSetTimeDIV>(ControlCode::CONTROL_SETTIMEDIV)
            ->setDiv(specification->fixedSampleRates[sampleId].id);
        controlsettings.samplerate.current = specification->fixedSampleRates[sampleId].samplerate;

        // Report the exact resulting window, as the non-fixed path does via
        // updateSamplerate(), so the dock scale follows the snapped rate.
        if (!isRollMode())
            emit recordTimeChanged((double)(getRecordLength() - controlsettings.swSampleMargin) /
                                   controlsettings.samplerate.current);
        emit samplerateChanged(controlsettings.samplerate.current);
        return Dso::ErrorCode::NONE;
    }
}

Dso::ErrorCode HantekDsoControl::setChannelUsed(ChannelID channel, bool used) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    if (channel >= specification->channels) return Dso::ErrorCode::PARAMETER;

    // Update settings
    controlsettings.voltage[channel].used = used;
    ChannelID channelCount = 0;
    for (unsigned c = 0; c < specification->channels; ++c) {
        if (controlsettings.voltage[c].used) ++channelCount;
    }

    // Calculate the UsedChannels field for the command
    UsedChannels usedChannels = UsedChannels::USED_CH1;

    if (controlsettings.voltage[1].used) {
        if (controlsettings.voltage[0].used) {
            usedChannels = UsedChannels::USED_CH1CH2;
        } else {
            // DSO-2250 uses a different value for channel 2
            if (specification->cmdSetChannels == BulkCode::BSETCHANNELS)
                usedChannels = UsedChannels::BUSED_CH2;
            else
                usedChannels = UsedChannels::USED_CH2;
        }
    }

    switch (specification->cmdSetChannels) {
    case BulkCode::SETTRIGGERANDSAMPLERATE: {
        // SetTriggerAndSamplerate bulk command for trigger source
        modifyCommand<BulkSetTriggerAndSamplerate>(BulkCode::SETTRIGGERANDSAMPLERATE)
            ->setUsedChannels((uint8_t)usedChannels);
        break;
    }
    case BulkCode::BSETCHANNELS: {
        // SetChannels2250 bulk command for active channels
        modifyCommand<BulkSetChannels2250>(BulkCode::BSETCHANNELS)->setUsedChannels((uint8_t)usedChannels);
        break;
    }
    case BulkCode::ESETTRIGGERORSAMPLERATE: {
        // SetTrigger5200s bulk command for trigger source
        modifyCommand<BulkSetTrigger5200>(BulkCode::ESETTRIGGERORSAMPLERATE)->setUsedChannels((uint8_t)usedChannels);
        break;
    }
    default:
        break;
    }

    // Check if fast rate mode availability changed
    bool fastRateChanged = (controlsettings.usedChannels <= 1) != (channelCount <= 1);
    controlsettings.usedChannels = channelCount;

    if (fastRateChanged) {
        // Preserve the time window (and with it the trigger position in
        // seconds) across the mode switch: the buffer doubles/halves with
        // the limit set, so preserving the samplerate instead would
        // double/halve the window and the timebase. Only in Roll mode
        // (no finite window) is the rate target kept.
        bool wasRoll = isRollMode();
        double duration = wasRoll ? 0.0 : (double)getRecordLength() / controlsettings.samplerate.current;
        if (!wasRoll && duration > 0) {
            controlsettings.samplerate.target.duration = duration;
            controlsettings.samplerate.target.samplerateSet = ControlSettingsSamplerateTarget::Duration;
        }

        // Switch to the new limit set at its largest buffer (e.g. 64k
        // interleaved in single-channel use): the offered rate/window
        // combinations are built on the largest buffers, so the active
        // buffer must actually be that large. Then re-apply the target
        // (the duration, per above) under the new limits.
        const auto *limits = (controlsettings.usedChannels <= 1) ? &specification->samplerate.multi
                                                                  : &specification->samplerate.single;
        if (controlsettings.samplerate.limits != limits) controlsettings.samplerate.limits = limits;
        updateRecordLength(maxRecordLengthId(limits));
        this->restoreTargets();
        this->updateSamplerateLimits();
    }

    return Dso::ErrorCode::NONE;
}

Dso::ErrorCode HantekDsoControl::setCoupling(ChannelID channel, Dso::Coupling coupling) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    if (channel >= specification->channels) return Dso::ErrorCode::PARAMETER;

    // SetRelays control command for coupling relays
    if (specification->supportsCouplingRelays) {
        modifyCommand<ControlSetRelays>(ControlCode::CONTROL_SETRELAYS)
            ->setCoupling(channel, coupling != Dso::Coupling::AC);
    }

    return Dso::ErrorCode::NONE;
}

Dso::ErrorCode HantekDsoControl::setGain(ChannelID channel, double gain) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    if (channel >= specification->channels) return Dso::ErrorCode::PARAMETER;

    // Find lowest gain voltage thats at least as high as the requested
    unsigned gainID;
    for (gainID = 0; gainID < specification->gain.size() - 1; ++gainID)
        if (specification->gain[gainID].gainSteps >= gain) break;

    if (specification->useControlNoBulk) {
        if (channel == 0) {
            modifyCommand<ControlSetVoltDIV_CH1>(ControlCode::CONTROL_SETVOLTDIV_CH1)
                ->setDiv(specification->gain[gainID].gainIndex);
        } else if (channel == 1) {
            modifyCommand<ControlSetVoltDIV_CH2>(ControlCode::CONTROL_SETVOLTDIV_CH2)
                ->setDiv(specification->gain[gainID].gainIndex);
        } else
            qDebug("%s: Unsuported channel: %i\n", __func__, channel);
    } else {
        // SetGain bulk command for gain
        modifyCommand<BulkSetGain>(BulkCode::SETGAIN)->setGain(channel, specification->gain[gainID].gainIndex);

        // SetRelays control command for gain relays
        ControlSetRelays *controlSetRelays = modifyCommand<ControlSetRelays>(ControlCode::CONTROL_SETRELAYS);
        controlSetRelays->setBelow1V(channel, gainID < 3);
        controlSetRelays->setBelow100mV(channel, gainID < 6);
    }

    controlsettings.voltage[channel].gain = gainID;

    this->setOffset(channel, controlsettings.voltage[channel].offset);

    return Dso::ErrorCode::NONE;
}

Dso::ErrorCode HantekDsoControl::setOffset(ChannelID channel, const double offset) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    if (channel >= specification->channels) return Dso::ErrorCode::PARAMETER;

    if (specification->supportsOffset) {
        Offset &channelOffLimit = controlsettings.offsetLimit[channel].step[controlsettings.voltage[channel].gain];
        // Calculate the offset value
        // The range is given by the calibration data (convert from big endian)
        unsigned short int minimum = ((unsigned short int)*((unsigned char *)&(channelOffLimit.start)) << 8) +
                                     *((unsigned char *)&(channelOffLimit.start) + 1);
        unsigned short int maximum = ((unsigned short int)*((unsigned char *)&(channelOffLimit.end)) << 8) +
                                     *((unsigned char *)&(channelOffLimit.end) + 1);
        unsigned short int offsetValue = offset * (maximum - minimum) + minimum + 0.5;
        double offsetReal = (double)(offsetValue - minimum) / (maximum - minimum);

        modifyCommand<ControlSetOffset>(ControlCode::CONTROL_SETOFFSET)->setChannel(channel, offsetValue);
        controlsettings.voltage[channel].offsetReal = offsetReal;
    }

    controlsettings.voltage[channel].offset = offset;

    this->setTriggerLevel(channel, controlsettings.trigger.level[channel]);

    return Dso::ErrorCode::NONE;
}

Dso::ErrorCode HantekDsoControl::setTriggerMode(Dso::TriggerMode mode) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    controlsettings.trigger.mode = mode;
    return Dso::ErrorCode::NONE;
}

Dso::ErrorCode HantekDsoControl::setTriggerSource(bool special, unsigned id) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;
    if (specification->isSoftwareTriggerDevice) return Dso::ErrorCode::UNSUPPORTED;

    if (!special && id >= specification->channels) return Dso::ErrorCode::PARAMETER;

    if (special && id >= specification->specialTriggerChannels.size()) return Dso::ErrorCode::PARAMETER;

    int hardwareID = special ? specification->specialTriggerChannels[id].hardwareID : (int)id;

    switch (specification->cmdSetTrigger) {
    case BulkCode::SETTRIGGERANDSAMPLERATE:
        // SetTriggerAndSamplerate bulk command for trigger source
        modifyCommand<BulkSetTriggerAndSamplerate>(BulkCode::SETTRIGGERANDSAMPLERATE)->setTriggerSource(1 - hardwareID);
        break;

    case BulkCode::CSETTRIGGERORSAMPLERATE:
        // SetTrigger2250 bulk command for trigger source
        modifyCommand<BulkSetTrigger2250>(BulkCode::CSETTRIGGERORSAMPLERATE)->setTriggerSource(2 + hardwareID);
        break;

    case BulkCode::ESETTRIGGERORSAMPLERATE:
        // SetTrigger5200 bulk command for trigger source
        modifyCommand<BulkSetTrigger5200>(BulkCode::ESETTRIGGERORSAMPLERATE)->setTriggerSource(1 - hardwareID);
        break;

    default:
        return Dso::ErrorCode::UNSUPPORTED;
    }

    // SetRelays control command for external trigger relay
    modifyCommand<ControlSetRelays>(ControlCode::CONTROL_SETRELAYS)->setTrigger(special);

    controlsettings.trigger.special = special;
    controlsettings.trigger.source = id;

    // Apply trigger level of the new source
    if (special) {
        // SetOffset control command for changed trigger level
        modifyCommand<ControlSetOffset>(ControlCode::CONTROL_SETOFFSET)->setTrigger(0x7f);
    } else
        this->setTriggerLevel(id, controlsettings.trigger.level[id]);

    return Dso::ErrorCode::NONE;
}

Dso::ErrorCode HantekDsoControl::setTriggerLevel(ChannelID channel, double level) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    if (channel >= specification->channels) return Dso::ErrorCode::PARAMETER;

    controlsettings.trigger.level[channel] = level;
    if (!specification->supportsOffset) return Dso::ErrorCode::UNSUPPORTED;

    // Calculate the trigger level value
    unsigned short minimum, maximum;
    if (specification->sampleSize > 8) {
        Offset &offsetLimit = controlsettings.offsetLimit[channel].step[controlsettings.voltage[channel].gain];
        // The range is the same as used for the offsets for 10 bit models
        minimum = ((unsigned short)*((unsigned char *)&(offsetLimit.start)) << 8) +
                  *((unsigned char *)&(offsetLimit.start) + 1);
        maximum =
            ((unsigned short)*((unsigned char *)&(offsetLimit.end)) << 8) + *((unsigned char *)&(offsetLimit.end) + 1);
    } else {
        // It's from 0x00 to 0xfd for the 8 bit models
        minimum = 0x00;
        maximum = 0xfd;
    }

    // Never get out of the limits
    const unsigned gainID = controlsettings.voltage[channel].gain;
    const double offsetReal = controlsettings.voltage[channel].offsetReal;
    const double gainStep = specification->gain[gainID].gainSteps;
    const unsigned short levelValue = qBound(
        minimum, (unsigned short)(((offsetReal + level / gainStep) * (maximum - minimum) + 0.5) + minimum), maximum);

    // Check if the set channel is the trigger source
    if (!controlsettings.trigger.special && channel == controlsettings.trigger.source) {
        // SetOffset control command for trigger level
        modifyCommand<ControlSetOffset>(ControlCode::CONTROL_SETOFFSET)->setTrigger(levelValue);
    }

    /// \todo Get alternating trigger in here

    return Dso::ErrorCode::NONE;
}

Dso::ErrorCode HantekDsoControl::setTriggerSlope(Dso::Slope slope) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    switch (specification->cmdSetTrigger) {
    case BulkCode::SETTRIGGERANDSAMPLERATE: {
        // SetTriggerAndSamplerate bulk command for trigger slope
        modifyCommand<BulkSetTriggerAndSamplerate>(BulkCode::SETTRIGGERANDSAMPLERATE)->setTriggerSlope((uint8_t)slope);
        break;
    }
    case BulkCode::CSETTRIGGERORSAMPLERATE: {
        // SetTrigger2250 bulk command for trigger slope
        modifyCommand<BulkSetTrigger2250>(BulkCode::CSETTRIGGERORSAMPLERATE)->setTriggerSlope((uint8_t)slope);
        break;
    }
    case BulkCode::ESETTRIGGERORSAMPLERATE: {
        // SetTrigger5200 bulk command for trigger slope
        modifyCommand<BulkSetTrigger5200>(BulkCode::ESETTRIGGERORSAMPLERATE)->setTriggerSlope((uint8_t)slope);
        break;
    }
    default:
        return Dso::ErrorCode::UNSUPPORTED;
    }

    controlsettings.trigger.slope = slope;
    return Dso::ErrorCode::NONE;
}

void HantekDsoControl::forceTrigger() { modifyCommand<BulkCommand>(BulkCode::FORCETRIGGER); }

Dso::ErrorCode HantekDsoControl::setPretriggerPosition(double position) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    // All trigger positions are measured in samples. In fast-rate mode the
    // samplerate is the interleaved rate and the record length counts
    // interleaved samples, so positionSamples (seconds * interleaved rate)
    // is already in the field's units - dividing by the channel count
    // would mix units with the recordLength term below.
    double positionSamples = position * controlsettings.samplerate.current;
    unsigned recordLength = getRecordLength();
    if (isFastRate()) {
        static int diagCount = 0;
        if (++diagCount <= 15)
            qWarning() << "FASTRATE-DIAG-ENC posSec=" << position << "posSamples=" << positionSamples
                       << "recordLength=" << recordLength << "rate=" << controlsettings.samplerate.current;
    }

    switch (specification->cmdSetPretrigger) {
    case BulkCode::SETTRIGGERANDSAMPLERATE: {
        // Calculate the position value (Start point depending on record length)
        unsigned triggerPosition = isRollMode() ? 0x1 : 0x7ffff - recordLength + (unsigned)positionSamples;

        // SetTriggerAndSamplerate bulk command for trigger position
        modifyCommand<BulkSetTriggerAndSamplerate>(BulkCode::SETTRIGGERANDSAMPLERATE)
            ->setTriggerPosition(triggerPosition);
        break;
    }
    case BulkCode::FSETBUFFER: {
        // Calculate the position values (Inverse, maximum is 0x7ffff)
        unsigned positionPre = 0x7ffff - recordLength + (unsigned)positionSamples;
        unsigned positionPost = 0x7ffff - (unsigned)positionSamples;

        // SetBuffer2250 bulk command for trigger position
        BulkSetBuffer2250 *commandSetBuffer2250 = modifyCommand<BulkSetBuffer2250>(BulkCode::FSETBUFFER);
        commandSetBuffer2250->setTriggerPositionPre(positionPre);
        commandSetBuffer2250->setTriggerPositionPost(positionPost);
        break;
    }
    case BulkCode::ESETTRIGGERORSAMPLERATE: {
        // Calculate the position values (Inverse, maximum is 0xffff)
        unsigned positionPre = 0xffff - recordLength + (unsigned)positionSamples;
        unsigned positionPost = 0xffff - (unsigned)positionSamples;

        // SetBuffer5200 bulk command for trigger position
        BulkSetBuffer5200 *commandSetBuffer5200 = modifyCommand<BulkSetBuffer5200>(BulkCode::DSETBUFFER);
        commandSetBuffer5200->setTriggerPositionPre((unsigned short)positionPre);
        commandSetBuffer5200->setTriggerPositionPost((unsigned short)positionPost);
        break;
    }
    default:
        return Dso::ErrorCode::UNSUPPORTED;
    }

    controlsettings.trigger.position = position;
    return Dso::ErrorCode::NONE;
}

Dso::ErrorCode HantekDsoControl::stringCommand(const QString &commandString) {
    if (!device->isConnected()) return Dso::ErrorCode::CONNECTION;

    QStringList commandParts = commandString.split(' ', Qt::SkipEmptyParts);

    if (commandParts.count() < 1) return Dso::ErrorCode::PARAMETER;
    if (commandParts[0] != "send") return Dso::ErrorCode::UNSUPPORTED;
    if (commandParts.count() < 2) return Dso::ErrorCode::PARAMETER;

    uint8_t codeIndex = 0;
    hexParse(commandParts[2], &codeIndex, 1);
    QString data = commandString.section(' ', 2, -1, QString::SectionSkipEmpty);

    if (commandParts[1] == "bulk") {
        if (!command[codeIndex]) return Dso::ErrorCode::UNSUPPORTED;

        BulkCommand *c = modifyCommand<BulkCommand>((BulkCode)codeIndex);
        hexParse(data, c->data(), c->size());
        return Dso::ErrorCode::NONE;
    } else if (commandParts[1] == "control") {
        if (!control[codeIndex]) return Dso::ErrorCode::UNSUPPORTED;

        ControlCommand *c = modifyCommand<ControlCommand>((ControlCode)codeIndex);
        hexParse(data, c->data(), c->size());
        return Dso::ErrorCode::NONE;
    } else
        return Dso::ErrorCode::UNSUPPORTED;
}

void HantekDsoControl::addCommand(BulkCommand *newCommand, bool pending) {
    newCommand->pending = pending;
    command[(uint8_t)newCommand->code] = newCommand;
    newCommand->next = firstBulkCommand;
    firstBulkCommand = newCommand;
}

const BulkCommand *HantekDsoControl::getCommand(BulkCode code) const { return command[(uint8_t)code]; }

void HantekDsoControl::addCommand(ControlCommand *newCommand, bool pending) {
    newCommand->pending = pending;
    control[newCommand->code] = newCommand;
    newCommand->next = firstControlCommand;
    firstControlCommand = newCommand;
}

const ControlCommand *HantekDsoControl::getCommand(ControlCode code) const { return control[(uint8_t)code]; }

void HantekDsoControl::run() {
    int errorCode = 0;

    // Send all pending bulk commands
    BulkCommand *command = firstBulkCommand;
    while (command) {
        if (command->pending) {
            timestampDebug(QString("Sending bulk command:%1").arg(hexDump(command->data(), command->size())));

            errorCode = bulkCommand(command);
            if (errorCode < 0) {
                qWarning() << "Sending bulk command failed: " << libUsbErrorString(errorCode);
                emit communicationError();
                return;
            } else
                command->pending = false;
        }
        command = command->next;
    }

    // Send all pending control commands
    ControlCommand *controlCommand = firstControlCommand;
    while (controlCommand) {
        if (controlCommand->pending) {
            timestampDebug(QString("Sending control command %1:%2")
                               .arg(QString::number(controlCommand->code, 16),
                                    hexDump(controlCommand->data(), controlCommand->size())));

            errorCode = device->controlWrite(controlCommand);
            if (errorCode < 0) {
                qWarning("Sending control command %2x failed: %s", (uint8_t)controlCommand->code,
                         libUsbErrorString(errorCode).toLocal8Bit().data());

                if (errorCode == LIBUSB_ERROR_NO_DEVICE) {
                    emit communicationError();
                    return;
                }
            } else
                controlCommand->pending = false;
        }
        controlCommand = controlCommand->next;
    }

    // While paused, no new samples are fetched or emitted. Skip the capture
    // state machine entirely (it would still poll the device for its state)
    // and keep a slow idle tick so pending settings and a resume still work.
    if (!this->sampling) {
        QTimer::singleShot(100, this, &HantekDsoControl::run);
        return;
    }

    // State machine for the device communication
    if (isRollMode()) {
        // Roll mode
        this->captureState = CAPTURE_WAITING;
        bool toNextState = true;

        switch (this->rollState) {
        case RollState::STARTSAMPLING:
            // Don't iterate through roll mode steps when stopped
            if (!this->sampling) {
                toNextState = false;
                break;
            }

            // Sampling hasn't started, update the expected sample count
            expectedSampleCount = this->getSampleCount();

            errorCode = bulkCommand(getCommand(BulkCode::STARTSAMPLING));
            if (errorCode < 0) {
                if (errorCode == LIBUSB_ERROR_NO_DEVICE) {
                    emit communicationError();
                    return;
                }
                break;
            }

            timestampDebug("Starting to capture");

            this->_samplingStarted = true;

            break;

        case RollState::ENABLETRIGGER:
            errorCode = bulkCommand(getCommand(BulkCode::ENABLETRIGGER));
            if (errorCode < 0) {
                if (errorCode == LIBUSB_ERROR_NO_DEVICE) {
                    emit communicationError();
                    return;
                }
                break;
            }

            timestampDebug("Enabling trigger");

            break;

        case RollState::FORCETRIGGER:
            errorCode = bulkCommand(getCommand(BulkCode::FORCETRIGGER));
            if (errorCode < 0) {
                if (errorCode == LIBUSB_ERROR_NO_DEVICE) {
                    emit communicationError();
                    return;
                }
                break;
            }

            timestampDebug("Forcing trigger");

            break;

        case RollState::GETDATA: {
            std::vector<unsigned char> rawData = this->getSamples(expectedSampleCount);
            if (calibrationActive) {
                calibrationCollectFrame(rawData);
            } else if (this->_samplingStarted) {
                convertRawDataToSamples(rawData);
                emit samplesAvailable(&result);
            }
        }

            // Check if we're in single trigger mode
            if (controlsettings.trigger.mode == Dso::TriggerMode::SINGLE && this->_samplingStarted)
                this->enableSampling(false);

            // Sampling completed, restart it when necessary
            this->_samplingStarted = false;

            break;

        default:
            timestampDebug("Roll mode state unknown");
            break;
        }

        // Go to next state, or restart if last state was reached
        if (toNextState) this->rollState = (RollState)(((int)rollState + 1) % (int)RollState::_COUNT);
    } else {
        // Standard mode
        this->rollState = RollState::STARTSAMPLING;

        const int lastCaptureState = this->captureState;
        unsigned triggerPoint;
        std::tie(captureState, triggerPoint) = this->getCaptureState();
        controlsettings.trigger.point = calculateTriggerPoint(triggerPoint);
        if (this->captureState < 0) {
            qWarning() << tr("Getting capture state failed: %1").arg(libUsbErrorString(this->captureState));
            emit statusMessage(tr("Getting capture state failed: %1").arg(libUsbErrorString(this->captureState)), 0);
        } else if (this->captureState != lastCaptureState)
            timestampDebug(QString("Capture state changed to %1").arg(this->captureState));

        switch (this->captureState) {
        case CAPTURE_READY:
        case CAPTURE_READY2250:
        case CAPTURE_READY5200: {
            std::vector<unsigned char> rawData = this->getSamples(expectedSampleCount);
            if (calibrationActive) {
                calibrationCollectFrame(rawData);
            } else if (this->_samplingStarted) {
                convertRawDataToSamples(rawData);
                emit samplesAvailable(&result);
            }
        }

            // Check if we're in single trigger mode
            if (controlsettings.trigger.mode == Dso::TriggerMode::SINGLE && this->_samplingStarted)
                this->enableSampling(false);

            // Sampling completed, restart it when necessary
            this->_samplingStarted = false;

            // Start next capture if necessary by leaving out the break statement

            if (!this->sampling) break;
#ifdef __has_cpp_attribute
    #if __has_cpp_attribute(clang::fallthrough)
    #define FALLTHROUGH [[clang::fallthrough]];
    #elif __has_cpp_attribute(fallthrough)
    #define FALLTHROUGH [[fallthrough]];
    #else
    #define FALLTHROUGH
    #endif
#else
#define FALLTHROUGH
#endif
            else {
                FALLTHROUGH
            }
        case CAPTURE_WAITING:
            // Sampling hasn't started, update the expected sample count
            expectedSampleCount = this->getSampleCount();

            if (_samplingStarted && lastTriggerMode == controlsettings.trigger.mode) {
                ++this->cycleCounter;

                if (this->cycleCounter == this->startCycle && !isRollMode()) {
                    // Buffer refilled completely since start of sampling, enable the
                    // trigger now
                    errorCode = bulkCommand(getCommand(BulkCode::ENABLETRIGGER));
                    if (errorCode < 0) {
                        if (errorCode == LIBUSB_ERROR_NO_DEVICE) {
                            emit communicationError();
                            return;
                        }
                        break;
                    }

                    timestampDebug("Enabling trigger");
                } else if (cycleCounter >= 8 + this->startCycle &&
                           controlsettings.trigger.mode == Dso::TriggerMode::WAIT_FORCE) {
                    // Force triggering
                    errorCode = bulkCommand(getCommand(BulkCode::FORCETRIGGER));
                    if (errorCode < 0) {
                        if (errorCode == LIBUSB_ERROR_NO_DEVICE) {
                            emit communicationError();
                            return;
                        }
                        break;
                    }

                    timestampDebug("Forcing trigger");
                }

                if (this->cycleCounter < 20 || this->cycleCounter < 4000 / cycleTime) break;
            }

            // Start capturing
            errorCode = bulkCommand(getCommand(BulkCode::STARTSAMPLING));
            if (errorCode < 0) {
                if (errorCode == LIBUSB_ERROR_NO_DEVICE) {
                    emit communicationError();
                    return;
                }
                break;
            }

            timestampDebug("Starting to capture");

            this->_samplingStarted = true;
            this->cycleCounter = 0;
            this->startCycle = int(controlsettings.trigger.position * 1000.0 / cycleTime + 1.0);
            this->lastTriggerMode = controlsettings.trigger.mode;
            break;

        case CAPTURE_SAMPLING:
            break;
        default:
            break;
        }
    }

    this->updateInterval();
#if (QT_VERSION >= QT_VERSION_CHECK(5, 4, 0))
    QTimer::singleShot(cycleTime, this, &HantekDsoControl::run);
#else
    QTimer::singleShot(cycleTime, this, SLOT(run()));
#endif
}

int HantekDsoControl::getConnectionSpeed() const {
    int errorCode;
    ControlGetSpeed response;
    errorCode = device->controlRead(&response);
    if (errorCode < 0) return errorCode;

    return response.getSpeed();
}

int HantekDsoControl::getPacketSize() const {
    const int s = getConnectionSpeed();
    if (s == CONNECTION_FULLSPEED)
        return 64;
    else if (s == CONNECTION_HIGHSPEED)
        return 512;
    else if (s > CONNECTION_HIGHSPEED) {
        qWarning() << "Unknown USB speed. Please correct source code in USBDevice::getPacketSize()";
        throw new std::runtime_error("Unknown USB speed");
    } else if (s < 0)
        return s;
    return 0;
}
