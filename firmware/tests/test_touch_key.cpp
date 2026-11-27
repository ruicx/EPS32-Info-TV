#include "board/touch_key.h"

#include "test_support.h"

namespace {
/** Replay regular five-millisecond samples and count externally visible edges/clicks. */
struct Replay {
  info_tv::TouchKey key;
  uint64_t nowMs = 0;
  unsigned presses = 0;
  unsigned releases = 0;
  unsigned singles = 0;
  unsigned doubles = 0;
  unsigned longPresses = 0;

  /** Feed one sample and record only changes of the confirmed touch state. */
  void sample(uint32_t value) {
    const bool previous = key.isTouched();
    const auto event = key.updateSample(value, nowMs);
    if (!previous && key.isTouched()) ++presses;
    if (previous && !key.isTouched()) ++releases;
    if (event == info_tv::ButtonEvent::kSingleClick) ++singles;
    if (event == info_tv::ButtonEvent::kDoubleClick) ++doubles;
    if (event == info_tv::ButtonEvent::kLongPress) ++longPresses;
    nowMs += 5;
  }

  /** Hold one input value for a duration aligned to the polling interval. */
  void hold(uint32_t value, uint64_t durationMs) {
    const uint64_t endMs = nowMs + durationMs;
    while (nowMs < endMs) sample(value);
  }
};

/** Reject isolated and short noise bursts on both press and release. */
void checkNoise() {
  Replay replay;
  replay.hold(16500, 100);
  replay.sample(17000);
  CHECK(!replay.key.isTouched());
  replay.hold(16500, 50);
  replay.hold(16600, 10);
  replay.hold(16500, 400);
  CHECK(replay.presses == 0 && replay.singles == 0 && replay.doubles == 0);
  replay.hold(16600, 60);
  CHECK(replay.key.isTouched());
  replay.sample(16500);
  CHECK(replay.key.isTouched());
  replay.hold(16600, 50);
  replay.hold(16500, 10);
  replay.hold(16600, 50);
  CHECK(replay.releases == 0);
  replay.hold(16500, 400);
  CHECK(replay.presses == 1 && replay.releases == 1 && replay.singles == 1);

  Replay downward;
  downward.hold(16500, 100);
  downward.hold(16000, 10);
  downward.hold(16500, 400);
  CHECK(downward.presses == 0 && downward.singles == 0);
  downward.hold(16600, 60);
  downward.hold(16000, 10);
  downward.hold(16600, 50);
  CHECK(downward.releases == 0);
  downward.hold(16500, 400);
  CHECK(downward.releases == 1 && downward.singles == 1);
}

/** Preserve one click per tap and one double-click for two distinct contacts. */
void checkClicks() {
  Replay replay;
  replay.hold(16500, 100);
  replay.hold(16600, 80);
  replay.hold(16500, 500);
  CHECK(replay.singles == 1 && replay.doubles == 0);
  replay.hold(16600, 80);
  replay.hold(16500, 80);
  replay.hold(16600, 80);
  replay.hold(16500, 500);
  CHECK(replay.presses == 3 && replay.releases == 3);
  CHECK(replay.singles == 1 && replay.doubles == 1);
}

/** Keep the documented press/release thresholds exact while freezing a pending contact. */
void checkThresholdBoundaries() {
  Replay replay;
  replay.hold(16500, 95);  // Cross the threshold on the 100 ms baseline-update tick.
  replay.hold(16535, 25);
  CHECK(replay.key.isTouched());  // Exactly 35 counts above baseline is a press.
  replay.hold(16518, 150);
  CHECK(replay.key.isTouched());  // Exactly 18 counts above baseline is not release.
  replay.hold(16517, 25);
  CHECK(!replay.key.isTouched());
  replay.hold(16500, 400);
  CHECK(replay.presses == 1 && replay.releases == 1 && replay.singles == 1);
}

/** Release a tap after a sustained fall to an idle reading above the old baseline. */
void checkReleaseWithIdleOffset() {
  Replay replay;
  replay.hold(16500, 100);
  replay.hold(16600, 80);
  CHECK(replay.key.isTouched());
  replay.hold(16525, 150);
  CHECK(!replay.key.isTouched() && replay.releases == 1);
  replay.hold(16525, 500);
  CHECK(replay.presses == 1 && replay.singles == 1 && replay.longPresses == 0);

  Replay interrupted;
  interrupted.hold(16500, 100);
  interrupted.hold(16600, 80);
  interrupted.hold(16525, 100);
  interrupted.hold(16600, 40);
  interrupted.hold(16525, 100);
  CHECK(interrupted.key.isTouched() && interrupted.releases == 0);
  interrupted.hold(16500, 25);
  CHECK(!interrupted.key.isTouched() && interrupted.releases == 1);
}

/** Reproduce a short tap and shifted idle level from the hardware trace. */
void checkMeasuredTap() {
  Replay replay;
  replay.hold(16187, 100);
  // Replay the recorded rise, plateau, and return to a slightly higher idle level.
  for (uint32_t sample : {16350U, 16388U, 16460U, 16522U}) replay.hold(sample, 25);
  replay.hold(16525, 75);
  CHECK(replay.key.isTouched() && replay.presses == 1);
  replay.hold(16372, 25);
  replay.hold(16288, 25);
  replay.hold(16260, 25);
  replay.hold(16231, 150);
  CHECK(!replay.key.isTouched() && replay.releases == 1);
  replay.hold(16231, 500);
  CHECK(replay.presses == 1 && replay.singles == 1 && replay.longPresses == 0);
}

/** Recognize slow contact, hold through the hysteresis band, and track idle drift. */
void checkSlowPressAndDrift() {
  Replay replay;
  replay.hold(16500, 100);
  for (uint32_t value = 16500; value <= 16600; ++value) replay.sample(value);
  CHECK(replay.key.isTouched());
  replay.hold(16525, 100);
  CHECK(replay.key.isTouched() && replay.presses == 1);
  replay.hold(16500, 400);
  CHECK(replay.releases == 1 && replay.singles == 0);  // The slow press is a hold.
  for (uint32_t value = 16500; value <= 16550; ++value) replay.hold(value, 200);
  CHECK(replay.presses == 1 && !replay.key.isTouched());
}

/** Recover a shifted wake baseline without turning the waking contact into a click. */
void checkWakeRecovery() {
  Replay shifted;
  shifted.key.restoreAfterWake(16541);
  shifted.hold(16576, 3000);
  shifted.hold(16676, 80);
  CHECK(shifted.key.isTouched());
  shifted.hold(16576, 500);
  CHECK(shifted.singles == 1 && shifted.doubles == 0);

  Replay held;
  held.key.restoreAfterWake(16500);
  held.hold(16600, 2000);
  CHECK(held.presses == 0 && held.singles == 0);
  held.hold(16500, 200);
  held.hold(16600, 80);
  held.hold(16500, 500);
  CHECK(held.presses == 1 && held.singles == 1);
}

/** Ignore failed reads and keep long holds separate from taps. */
void checkReadGapsAndHold() {
  Replay replay;
  replay.sample(17000);  // Startup noise must not seed the baseline.
  replay.hold(16500, 100);
  CHECK(replay.key.baseline() == 16500);
  replay.hold(16600, 10);
  replay.sample(0);
  replay.hold(16500, 100);
  CHECK(replay.presses == 0);
  replay.hold(16600, 25);
  CHECK(replay.key.isTouched());
  replay.hold(16500, 400);
  CHECK(replay.singles == 1);
  replay.hold(16600, 6000);
  CHECK(replay.key.isTouched() && replay.longPresses == 0);
  replay.hold(16500, 400);
  CHECK(!replay.key.isTouched() && replay.singles == 1 && replay.doubles == 0 &&
        replay.longPresses == 1);
  replay.hold(16600, 80);
  replay.hold(16500, 400);
  CHECK(replay.singles == 2);

  Replay timer;
  timer.key.restoreAfterWake(16500, false);
  timer.hold(16500, 100);
  timer.hold(16600, 80);
  timer.hold(16500, 400);
  CHECK(timer.presses == 1 && timer.singles == 1);
}

/** Cancel a contact only after ten seconds of confirmed touch. */
void checkStuckTouchTimeout() {
  Replay replay;
  replay.hold(16500, 100);
  replay.hold(16600, 25);  // The final sample confirms the press.
  CHECK(replay.key.isTouched());
  replay.hold(16600, 10000);
  CHECK(replay.key.isTouched() && replay.longPresses == 0);
  replay.sample(16600);  // First sample after the ten-second limit.
  CHECK(!replay.key.isTouched());
  replay.hold(16500, 400);
  CHECK(replay.longPresses == 0 && replay.singles == 0 && replay.doubles == 0);
}
}  // namespace

/** Exercise the same sampled detector used by firmware without ESP hardware. */
int main() {
  checkNoise();
  checkClicks();
  checkThresholdBoundaries();
  checkReleaseWithIdleOffset();
  checkMeasuredTap();
  checkSlowPressAndDrift();
  checkWakeRecovery();
  checkReadGapsAndHold();
  checkStuckTouchTimeout();
}
