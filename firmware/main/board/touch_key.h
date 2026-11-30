#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "input/button_detector.h"

namespace info_tv {

/**
 * @brief Capacitive touch pad key driver for ESP32-S3 TP_KEY (IO5 / TOUCH5).
 */
class TouchKey {
 public:
  TouchKey() = default;

  /**
   * @brief Initialize ESP32-S3 touch sensor hardware.
   * @return True if initialized successfully or in mock mode; false on hardware error.
   */
  bool initialize();
  /** Restore the baseline, consuming a touch wake or admitting new touches after timer wake. */
  void restoreAfterWake(uint32_t baseline, bool consumeTouch = true);

  /**
   * @brief Process current touch state and return detected button events.
   * @param nowMs Current monotonic millisecond timestamp.
   * @return Detected click or long-press event.
   */
  ButtonEvent tick(uint64_t nowMs);

  /** Process one hardware-smoothed sample; zero denotes a failed read. */
  ButtonEvent updateSample(uint32_t smooth, uint64_t nowMs);

  /**
   * @brief Update touched state from ISR callback.
   * @param active True when pad is active/touched.
   */
  void setIsrTouched(bool active) {
    isrTouched_.store(active, std::memory_order_relaxed);
  }

  /**
   * @brief Update touched state from unit test or manual source.
   * @param touched True when pad is active/touched.
   */
  void setTouched(bool touched) {
    touched_.store(touched, std::memory_order_relaxed);
  }

  /**
   * @brief Return whether touch pad is currently touched.
   */
  bool isTouched() const {
    return touched_.load(std::memory_order_relaxed);
  }

  /** @brief Return last read smooth data count. */
  uint32_t lastSmooth() const { return lastSmooth_; }
  /** @brief Return last read baseline benchmark count. */
  uint32_t lastBenchmark() const { return lastBenchmark_; }
  /** @brief Return current software tracked baseline count. */
  uint32_t baseline() const { return baseline_; }
  /** @brief Return current configured active threshold. */
  uint32_t threshold() const;
#if defined(INFO_TV_TOUCH_TRACE)
  /** Format the latest touch inputs and decisions from the UI task. */
  void formatTrace(char* buffer, std::size_t capacity) const;
#endif

 private:
  /** Track idle drift and confirm downward baseline changes before applying them. */
  void trackBaseline(uint32_t filtered, uint64_t nowMs);
  /** Confirm touch edges, allowing a sustained rebound to release a shifted contact. */
  void confirmTouchEdge(uint32_t filtered, int32_t rise, uint64_t nowMs);
  /** Consume the waking contact until a stable 100 ms release has been observed. */
  bool filterWakeTouch(bool released, uint64_t nowMs);
  std::atomic<bool> isrTouched_{false};
  std::atomic<bool> touched_{false};
  bool swTouched_ = false;
  bool fallingContact_ = false;
  bool cancelledHold_ = false;
  bool pendingTouched_ = false;
  uint64_t pendingSinceMs_ = 0;
  int32_t peakTouchRise_ = 0;
  uint64_t releaseReboundSinceMs_ = 0;
  std::array<uint32_t, 3> samples_{};
  std::size_t sampleCount_ = 0;
  std::size_t sampleIndex_ = 0;
  bool baselineFalling_ = false;
  uint64_t baselineFallSinceMs_ = 0;
  uint64_t touchStartMs_ = 0;
  uint64_t lastAdaptMs_ = 0;
  ButtonDetector detector_{};
  uint32_t lastSmooth_ = 0;
  uint32_t lastBenchmark_ = 0;
  uint32_t baseline_ = 0;
  uint32_t idleJitterQ4_ = 0;
  uint32_t lastMedian_ = 0;
  bool consumeWakeTouch_ = false;
  uint64_t wakeReleaseSinceMs_ = 0;
#if defined(ESP_PLATFORM)
  void* sensHandle_ = nullptr;
  void* chanHandle_ = nullptr;
#endif
};

}  // namespace info_tv
