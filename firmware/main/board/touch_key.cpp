#include "board/touch_key.h"

#include <algorithm>
#if defined(INFO_TV_TOUCH_TRACE)
#include <cinttypes>
#include <cstdio>
#endif

#include "board/board_config.h"

#if defined(ESP_PLATFORM)
#include "driver/touch_sens.h"
#include "esp_log.h"

namespace {
constexpr const char* kTag = "touch_key";

bool onTouchActive(touch_sensor_handle_t /*sensHandle*/,
                   const touch_active_event_data_t* /*event*/,
                   void* userCtx) {
  auto* self = static_cast<info_tv::TouchKey*>(userCtx);
  if (self) self->setIsrTouched(true);
  ESP_EARLY_LOGI("touch_key", "Pad ACTIVE (pressed)");
  return false;
}

bool onTouchInactive(touch_sensor_handle_t /*sensHandle*/,
                     const touch_inactive_event_data_t* /*event*/,
                     void* userCtx) {
  auto* self = static_cast<info_tv::TouchKey*>(userCtx);
  if (self) self->setIsrTouched(false);
  ESP_EARLY_LOGI("touch_key", "Pad INACTIVE (released)");
  return false;
}
}  // namespace
#endif

namespace info_tv {
namespace {
constexpr int32_t kReleaseThreshold = 18;
constexpr uint64_t kReleaseReboundMs = 120;
constexpr uint64_t kStuckTouchMs = 10000;
}  // namespace

bool TouchKey::initialize() {
#if defined(ESP_PLATFORM)
  touch_sensor_sample_config_t sampleCfg[SOC_TOUCH_SAMPLE_CFG_NUM] = {
      TOUCH_SENSOR_V2_DEFAULT_SAMPLE_CONFIG(500, TOUCH_VOLT_LIM_L_0V5, TOUCH_VOLT_LIM_H_2V2)
  };
  touch_sensor_config_t sensCfg = TOUCH_SENSOR_DEFAULT_BASIC_CONFIG(SOC_TOUCH_SAMPLE_CFG_NUM, sampleCfg);
  touch_sensor_handle_t sensHandle = nullptr;
  if (touch_sensor_new_controller(&sensCfg, &sensHandle) != ESP_OK) {
    ESP_LOGE(kTag, "Failed to create touch sensor controller");
    return false;
  }
  sensHandle_ = sensHandle;

  touch_channel_config_t chanCfg = {
      .active_thresh = { 100 },
      .charge_speed = TOUCH_CHARGE_SPEED_7,
      .init_charge_volt = TOUCH_INIT_CHARGE_VOLT_DEFAULT,
  };
  touch_channel_handle_t chanHandle = nullptr;
  if (touch_sensor_new_channel(sensHandle, board::kTouchChannel, &chanCfg, &chanHandle) != ESP_OK) {
    ESP_LOGE(kTag, "Failed to create touch channel %d", board::kTouchChannel);
    return false;
  }
  chanHandle_ = chanHandle;

  touch_sensor_filter_config_t filterCfg = TOUCH_SENSOR_DEFAULT_FILTER_CONFIG();
  touch_sensor_config_filter(sensHandle, &filterCfg);

  touch_event_callbacks_t callbacks = {
      .on_active = onTouchActive,
      .on_inactive = onTouchInactive,
      .on_measure_done = nullptr,
      .on_scan_done = nullptr,
      .on_timeout = nullptr,
      .on_proximity_meas_done = nullptr,
  };
  touch_sensor_register_callbacks(sensHandle, &callbacks, this);

  if (touch_sensor_enable(sensHandle) != ESP_OK) {
    ESP_LOGE(kTag, "Failed to enable touch sensor");
    return false;
  }
  if (touch_sensor_start_continuous_scanning(sensHandle) != ESP_OK) {
    ESP_LOGE(kTag, "Failed to start touch continuous scanning");
    return false;
  }
  ESP_LOGI(kTag, "Touch key initialized on GPIO%d (CH%d)", board::kTouchKey, board::kTouchChannel);
  return true;
#else
  return true;
#endif
}

void TouchKey::restoreAfterWake(uint32_t baseline, bool consumeTouch) {
  baseline_ = baseline;
  consumeWakeTouch_ = consumeTouch;
  wakeReleaseSinceMs_ = 0;
  swTouched_ = pendingTouched_ = false;
  fallingContact_ = cancelledHold_ = false;
  releaseReboundSinceMs_ = 0;
  baselineFalling_ = false;
  sampleCount_ = sampleIndex_ = 0;
  lastMedian_ = idleJitterQ4_ = 0;
  detector_.reset();
  touched_.store(false, std::memory_order_relaxed);
}

ButtonEvent TouchKey::tick(uint64_t nowMs) {
#if defined(ESP_PLATFORM)
  if (chanHandle_) {
    uint32_t smooth = 0;
    auto* ch = static_cast<touch_channel_handle_t>(chanHandle_);
    if (touch_channel_read_data(ch, TOUCH_CHAN_DATA_TYPE_SMOOTH, &smooth) != ESP_OK) smooth = 0;
    return updateSample(smooth, nowMs);
  }
#endif
  if (filterWakeTouch(!touched_.load(std::memory_order_relaxed), nowMs)) return ButtonEvent::kNone;
  return detector_.update(touched_.load(std::memory_order_relaxed), nowMs);
}

ButtonEvent TouchKey::updateSample(uint32_t smooth, uint64_t nowMs) {
  if (!smooth) {
    sampleCount_ = 0;
    lastMedian_ = 0;
    pendingTouched_ = swTouched_;
    releaseReboundSinceMs_ = 0;
    baselineFalling_ = false;
    wakeReleaseSinceMs_ = 0;
    return ButtonEvent::kNone;
  }
  lastSmooth_ = smooth;
  samples_[sampleIndex_] = smooth;
  sampleIndex_ = (sampleIndex_ + 1) % samples_.size();
  if (sampleCount_ < samples_.size()) ++sampleCount_;
  if (sampleCount_ < samples_.size()) return ButtonEvent::kNone;
  auto sorted = samples_;
  std::sort(sorted.begin(), sorted.end());
  const uint32_t filtered = sorted[1];
  const uint32_t previous = lastMedian_;
  lastMedian_ = filtered;
  if (baseline_ == 0) baseline_ = filtered;
  trackBaseline(filtered, nowMs);
  const int32_t rise = static_cast<int32_t>(filtered) - static_cast<int32_t>(baseline_);
  if (filterWakeTouch(rise < kReleaseThreshold, nowMs)) return ButtonEvent::kNone;
  const bool wasIdle = !swTouched_ && !pendingTouched_;
  confirmTouchEdge(filtered, rise, nowMs);
  if (previous && wasIdle && !swTouched_ && !pendingTouched_) {
    // Average successive idle median changes over about 16 polls. Bound the
    // contribution of an isolated excursion; never learn from a contact edge.
    const uint32_t step = filtered > previous ? filtered - previous : previous - filtered;
    idleJitterQ4_ = idleJitterQ4_ - (idleJitterQ4_ + 8) / 16 + std::min<uint32_t>(step, 24);
  }
  if (!swTouched_) cancelledHold_ = false;
  if (swTouched_ && !cancelledHold_ && nowMs - touchStartMs_ > kStuckTouchMs) {
    // Keep the original reference until lift so recovery cannot start an opposite press.
    cancelledHold_ = true;
    detector_.reset();
  }
  const bool pressed = swTouched_ && !cancelledHold_;
  touched_.store(pressed, std::memory_order_relaxed);
  return detector_.update(pressed, nowMs);
}

void TouchKey::trackBaseline(uint32_t filtered, uint64_t nowMs) {
  if (consumeWakeTouch_ && baseline_ > filtered + 25) {
    if (!baselineFalling_) {
      baselineFalling_ = true;
      baselineFallSinceMs_ = nowMs;
    } else if (nowMs - baselineFallSinceMs_ >= 15) {
      baseline_ = filtered;
      baselineFalling_ = false;
    }
  } else {
    baselineFalling_ = false;
  }
  // Keep tracking during wake consumption so an idle offset cannot latch the filter.
  const uint32_t distance = filtered > baseline_ ? filtered - baseline_ : baseline_ - filtered;
  const bool idleReading = distance < threshold();
  if (!swTouched_ && !pendingTouched_ && (consumeWakeTouch_ || idleReading) &&
      nowMs - lastAdaptMs_ >= 100) {
    lastAdaptMs_ = nowMs;
    if (baseline_ < filtered) ++baseline_;
    else if (baseline_ > filtered) --baseline_;
  }
}

uint32_t TouchKey::threshold() const {
  // Use twice the mean idle step plus a margin, in sensor counts.
  return std::clamp<uint32_t>(16 + idleJitterQ4_ / 8, 24, 56);
}

void TouchKey::confirmTouchEdge(uint32_t filtered, int32_t rise, uint64_t nowMs) {
  // Follow the polarity of this contact until release, including its debounce interval.
  if (!swTouched_ && (!pendingTouched_ || (rise < 0) != fallingContact_)) {
    fallingContact_ = rise < 0;
    pendingTouched_ = false;
  }
  if (fallingContact_) rise = -rise;
  if (swTouched_ && rise > peakTouchRise_) peakTouchRise_ = rise;
  const int32_t pressThreshold = static_cast<int32_t>(threshold());
  // A lifted finger can leave the idle level above the original baseline.
  // Require a sustained fall and a minimum swing so small hold jitter is ignored.
  const int32_t fall = peakTouchRise_ - rise;
  const bool rebounded = swTouched_ && ((rise < 35 && fall >= pressThreshold) ||
                         (rise <= peakTouchRise_ / 2 && fall >= kReleaseThreshold));
  if (!rebounded) releaseReboundSinceMs_ = 0;
  else if (!releaseReboundSinceMs_) releaseReboundSinceMs_ = nowMs;

  bool candidate = swTouched_;
  if (rise < kReleaseThreshold || (rebounded && nowMs - releaseReboundSinceMs_ >= kReleaseReboundMs))
    candidate = false;
  else if (rise >= pressThreshold) candidate = true;

  if (candidate == swTouched_) {
    pendingTouched_ = swTouched_;
  } else if (candidate != pendingTouched_) {
    pendingTouched_ = candidate;
    pendingSinceMs_ = nowMs;
  } else if (nowMs - pendingSinceMs_ >= 15) {
    swTouched_ = candidate;
    if (swTouched_) {
      touchStartMs_ = nowMs;
      peakTouchRise_ = rise;
    } else if (rise >= kReleaseThreshold) {
      baseline_ = filtered;
    }
  }
}

bool TouchKey::filterWakeTouch(bool released, uint64_t nowMs) {
  if (!consumeWakeTouch_) return false;
  if (!released) {
    wakeReleaseSinceMs_ = 0;
  } else if (!wakeReleaseSinceMs_) {
    wakeReleaseSinceMs_ = nowMs;
  } else if (nowMs - wakeReleaseSinceMs_ >= 100) {
    consumeWakeTouch_ = false;
    detector_.reset();
  }
  touched_.store(false, std::memory_order_relaxed);
  return true;
}

#if defined(INFO_TV_TOUCH_TRACE)
void TouchKey::formatTrace(char* buffer, std::size_t capacity) const {
  uint32_t raw = 0;
  const auto channel = static_cast<touch_channel_handle_t>(chanHandle_);
  if (channel && touch_channel_read_data(channel, TOUCH_CHAN_DATA_TYPE_RAW, &raw) != ESP_OK) raw = 0;
  const uint32_t median = sampleCount_ == samples_.size() ? lastMedian_ : 0;
  const int32_t rise = median ? static_cast<int32_t>(median) - static_cast<int32_t>(baseline_) : 0;
  std::snprintf(buffer, capacity,
                "raw=%" PRIu32 " smooth=%" PRIu32 " median=%" PRIu32 " baseline=%" PRIu32
                " rise=%" PRId32 " threshold=%" PRIu32 " peak=%" PRId32 " hw=%d pressed=%d pending=%d rebound=%d wake=%d",
                raw, sampleCount_ ? lastSmooth_ : 0, median, baseline_, rise, threshold(), peakTouchRise_,
                isrTouched_.load(std::memory_order_relaxed), isTouched(), pendingTouched_,
                releaseReboundSinceMs_ != 0, consumeWakeTouch_);
}
#endif

}  // namespace info_tv
