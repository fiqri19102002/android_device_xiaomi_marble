/*
 * Copyright (C) 2024 The LineageOS Project
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "RawLightNotifier"

#include "RawLightNotifier.h"

#include <android-base/logging.h>
#include <android-base/unique_fd.h>
#include <fcntl.h>
#include <poll.h>

#include "SensorNotifierUtils.h"
#include "SscCalApi.h"

static const std::string kPanelPowerState =
        "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/panel_power_state";

static const std::string kPanelDbv =
        "/sys/devices/platform/soc/soc:qcom,dsi-display-primary/dbv";

// SDE_MODE_DPMS_ON
static const int kPanelPowerOn = 0;

// sensor: xiaomi.sensor.ambientlight.raw
static const uint32_t kSensorTypeAmbientlightRaw = 33171111;

// Report lux and cct values
static const uint32_t kNotifyTypeReportValue = 201;

// Report current display brightness value to SSC/SLPI
static const uint32_t kNotifyTypeBrightness = 17;

// Match the TCS3701 calibration sampling request
static constexpr int32_t kSamplingPeriodUs = 50000;

using android::hardware::Return;
using android::hardware::Void;
using android::hardware::sensors::V1_0::Event;

namespace {

class RawLightSensorCallback : public IEventQueueCallback {
  public:
    Return<void> onEvent(const Event& e) {
        _oem_msg msg{};
        msg.notifyType = kNotifyTypeReportValue;
        msg.value = e.u.vec4.y;
        msg.notifyTypeFloat = msg.notifyType;
        msg.unknown1 = 2;
        msg.unknown2 = 5;
        msg.sensorType = kSensorTypeAmbientlightRaw;

        SscCalApiWrapper::getInstance().processMsg(&msg);

        return Void();
    }
};

void sendBrightness(int dbv) {
    _oem_msg msg{};
    msg.notifyType = kNotifyTypeBrightness;
    msg.value = dbv;
    msg.notifyTypeFloat = msg.notifyType;
    msg.unknown1 = 1;
    msg.unknown2 = 5;
    msg.sensorType = kSensorTypeAmbientlightRaw;

    SscCalApiWrapper::getInstance().processMsg(&msg);
}

}  // namespace

RawLightNotifier::RawLightNotifier(sp<ISensorManager> manager) : SensorNotifier(manager) {
    initializeSensorQueue("xiaomi.sensor.ambientlight.factory", false,
                          new RawLightSensorCallback());
}

RawLightNotifier::~RawLightNotifier() {
    deactivate();
}

void RawLightNotifier::notify() {
    Result res;

    if (mQueue == nullptr) {
        LOG(ERROR) << "failed to initialize sensor queue";
        mActive = false;
        return;
    }

    android::base::unique_fd fd(open(kPanelPowerState.c_str(), O_RDONLY));
    if (fd.get() == -1) {
        PLOG(ERROR) << "failed to open " << kPanelPowerState;
        mActive = false;
        return;
    }

    android::base::unique_fd dbvFd(open(kPanelDbv.c_str(), O_RDONLY));
    if (dbvFd.get() == -1) {
        PLOG(WARNING) << "failed to open " << kPanelDbv;
    }

    struct pollfd pollfds[2] = {
            {.fd = fd.get(), .events = POLLERR | POLLPRI, .revents = POLLPRI},
            {.fd = dbvFd.get(), .events = POLLERR | POLLPRI, .revents = POLLPRI},
    };

    while (mActive) {
        if (dbvFd.get() != -1 && (pollfds[1].revents & (POLLERR | POLLPRI))) {
            int dbv;
            if (readInt(dbvFd.get(), &dbv)) {
                sendBrightness(dbv);
            }
        }
        if (pollfds[0].revents & (POLLERR | POLLPRI)) {
            int value;
            if (readInt(fd.get(), &value)) {
                if (value == kPanelPowerOn) {
                    res = mQueue->enableSensor(mSensorHandle,
                                               kSamplingPeriodUs,
                                               0 /* latency */);
                    if (res != Result::OK) {
                        LOG(ERROR) << "failed to enable sensor";
                    }
                } else {
                    res = mQueue->disableSensor(mSensorHandle);
                    if (res != Result::OK) {
                        LOG(ERROR) << "failed to disable sensor";
                    }
                }
            }
        }

        if (poll(pollfds, 2, 500) < 0) {
            PLOG(ERROR) << "failed to poll display sysfs nodes";
        }
    }
}
