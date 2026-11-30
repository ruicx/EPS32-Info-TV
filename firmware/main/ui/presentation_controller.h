#pragma once

#include <cstdint>

#include "input/button_detector.h"
#include "protocol/model.h"
#include "ui/display_state.h"

namespace info_tv {
/** Apply commands and arbitrate presentation without LVGL or RTOS dependencies. */
class PresentationController {
 public:
  /** Create an empty UI-owned presentation controller. */
  explicit PresentationController(DisplayState& state) : state_(state) {}
  /** Apply one command and produce its UI acceptance or rejection. */
  bool handleCommand(const DisplayCommand& command, uint64_t nowMs, Feedback& feedback);
  /** Advance local timers and return the current render request. */
  const RenderModel& tick(uint64_t nowMs);
  /** Dismiss the currently active notification, restoring overview immediately. */
  bool dismissActiveNotification(uint64_t nowMs);
  /** Handle a local gesture; return true only when a visible switch prompt is confirmed. */
  bool handleButton(ButtonEvent event, uint64_t nowMs, bool screenOn);
  /** Report actual first-frame completion for a still-current render generation. */
  bool onFramePresented(uint32_t generation, uint64_t nowMs, Feedback& feedback);

 private:
  /** Populate a feedback identity from the command without serializing it. */
  void identify(const Envelope& envelope, Feedback& feedback) const;
  /** Order attention, running, and completed cards, preserving arrival ties. */
  void orderCards();
  /** Reveal the related card and grant its overview a full rotation interval. */
  void restoreOverview(uint64_t nowMs);
  DisplayState& state_;
  RenderModel render_{};
  NotificationSlot active_{};
  bool hasActive_ = false;
  uint64_t transportPromptUntilMs_ = 0;
  bool transportPromptPresented_ = false;
  bool connected_ = false;
  uint64_t activeUntilMs_ = 0;
  uint64_t nextRotationMs_ = 0;
  info_tv_v1_Weather weather_{};
  uint64_t weatherExpiresAtMs_ = 0;
  info_tv_v1_WeatherAlert weatherAlert_{};
  uint64_t alertExpiresAtMs_ = 0;
  size_t pageIndex_ = 0;
  std::array<size_t, policy::kMaxCards> order_{};
};
}  // namespace info_tv
