/*
 * SPDX-FileCopyrightText: 2024-2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "RawLightNotifier"

#include "RawLightNotifier.h"

#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <android/binder_process.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "SensorNotifierUtils.h"
#include "SscCalApi.h"

#include "../udals/Capture.h"
#include "../udals/Compensation.h"
#include "../udals/Timeline.h"

static const std::string kDisplayPath =
        "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/";

// SDE_MODE_DPMS_ON
static const int kPanelPowerOn = 0;

// sensor: xiaomi.sensor.ambientlight.raw
static const uint32_t kSensorTypeAmbientlightRaw = 33171111;

// Report lux and cct values
static const uint32_t kNotifyTypeReportValue = 201;

// Match the TCS3701 calibration sampling request
static constexpr int32_t kSamplingPeriodUs = 50000;

using android::hardware::Return;
using android::hardware::Void;
using android::hardware::sensors::V1_0::Event;

namespace {

int64_t nowNs() {
    timespec time{};
    clock_gettime(CLOCK_BOOTTIME, &time);
    return time.tv_sec * 1000000000LL + time.tv_nsec;
}

void report(udals::Compensation& compensation, float lux) {
    _oem_msg msg{};
    msg.notifyType = kNotifyTypeReportValue;
    msg.value = lux;
    msg.notifyTypeFloat = msg.notifyType;
    msg.unknown1 = 2;
    msg.unknown2 = 5;
    msg.sensorType = kSensorTypeAmbientlightRaw;
    if (SscCalApiWrapper::getInstance().processMsg(&msg) == 0)
        compensation.reported(lux);
}

}  // namespace

struct RawLightNotifier::Callback : public IEventQueueCallback {
    Return<void> onEvent(const Event& e) override {
        if (static_cast<uint32_t>(e.sensorType) != kSensorTypeAmbientlightRaw || e.timestamp <= 0)
            return Void();
        udals::SensorSample sample{e.timestamp,
                                   {e.u.vec4.x, e.u.vec4.y, e.u.vec4.z, e.u.vec4.w}};
        for (double value : sample.channels) {
            if (!std::isfinite(value) || value < 0) return Void();
        }
        std::lock_guard guard(mLock);
        if (mSamples.size() == 64) mSamples.pop_front();
        mSamples.push_back(sample);
        return Void();
    }

    std::deque<udals::SensorSample> take() {
        std::deque<udals::SensorSample> samples;
        std::lock_guard guard(mLock);
        samples.swap(mSamples);
        return samples;
    }

  private:
    std::mutex mLock;
    std::deque<udals::SensorSample> mSamples;
};

RawLightNotifier::RawLightNotifier(sp<ISensorManager> manager) : SensorNotifier(manager) {
    mCallback = new Callback();
    mReady = initializeSensorQueue("xiaomi.sensor.ambientlight.factory",
             false, mCallback) == Result::OK;
}

RawLightNotifier::~RawLightNotifier() {
    deactivate();
}

void RawLightNotifier::notify() {
    if (!mReady) {
        LOG(ERROR) << "failed to initialize sensor queue";
        mActive = false;
        return;
    }

    udals::Compensation compensation;
    std::string error;
    if (!compensation.load("/vendor/etc/sensors/udals-model.json",
                           "/vendor/etc/sensors/config/lightSensorConfig.json",
                           "/mnt/vendor/persist/sensors/lightSensorCali.json", &error)) {
        LOG(ERROR) << "UDALS configuration rejected: " << error;
        mActive = false;
        return;
    }

    const std::string displayPath = kDisplayPath;
    android::base::unique_fd powerFd(
            open((displayPath + "panel_power_state").c_str(), O_RDONLY));
    android::base::unique_fd dbvFd(open((displayPath + "dbv").c_str(), O_RDONLY));
    if (powerFd.get() == -1 || dbvFd.get() == -1) {
        PLOG(ERROR) << "failed to open display state nodes";
        mActive = false;
        return;
    }
    pollfd displayPoll[] = {
            {.fd = powerFd.get(), .events = POLLERR | POLLPRI, .revents = 0},
            {.fd = dbvFd.get(), .events = POLLERR | POLLPRI, .revents = 0},
    };

    ABinderProcess_startThreadPool();
    udals::Capture capture(compensation);
    udals::Timeline timeline;
    std::optional<udals::CaptureResult> frame;
    udals::DisplayState previous{};
    bool enabled = false;
    int64_t screenOn = 0;
    int64_t lastWarning = 0;

    while (mActive) {
        const int64_t now = nowNs();
        // Reading the nodes also re-arms the next poll() notification.
        int power = 0;
        int dbv = 0;
        const bool hasPower = readInt(powerFd.get(), &power);
        const bool hasDbv = readInt(dbvFd.get(), &dbv) && dbv >= 0;
        const udals::DisplayState state{now, hasDbv ? dbv : 0,
                                        hasPower && power == kPanelPowerOn && hasDbv};

        if (state.active != enabled) {
            const auto status = state.active
                    ? mQueue->enableSensor(mSensorHandle, kSamplingPeriodUs, 0 /* latency */)
                    : mQueue->disableSensor(mSensorHandle);
            if (!status.isOk() || status != Result::OK) {
                if (now - lastWarning > 5000000000LL) {
                    LOG(ERROR) << "failed to change sensor activation";
                    lastWarning = now;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            enabled = state.active;
            screenOn = now;
            frame.reset();
            timeline.clear();
            compensation.reset();
            mCallback->take();  // Drop stale samples.
        }

        if (!previous.timestampNs || state.active != previous.active || state.dbv != previous.dbv)
            timeline.display(state);
        previous = state;

        for (const auto& sample : mCallback->take()) {
            if (sample.timestampNs >= screenOn) timeline.sensor(sample);
        }

        if (auto completed = capture.take();
            completed && completed->submittedNs >= screenOn && enabled) {
            frame = completed;
        }

        if (enabled && state.dbv > 0) {
            if (frame && now - frame->completedNs > 1000000000LL) frame.reset();
            if (frame && now - screenOn >= 300000000LL) {
                if (auto aligned = timeline.align(frame->completedNs)) {
                    const int brightness = std::min(aligned->display.dbv, 2047);
                    const auto bleed = compensation.predict(brightness, frame->rgb);
                    const auto lux = compensation.filter(
                            compensation.lux(aligned->sensor.channels, bleed));
                    if (lux) report(compensation, *lux);
                    frame.reset();
                }
            }
            if (!frame) capture.request(now);
        }

        // Wakes at once on a power or brightness change. While the panel is on, the
        // short timeout also drives captures. While it is off, only power matters.
        if (poll(displayPoll, enabled ? 2 : 1, enabled ? 20 : 500) < 0) {
            PLOG(ERROR) << "failed to poll display state";
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    if (enabled) mQueue->disableSensor(mSensorHandle);
}
