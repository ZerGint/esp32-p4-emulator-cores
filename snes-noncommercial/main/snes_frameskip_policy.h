#pragma once

#include <stdint.h>

#define SNES_FRAMESKIP_POLICY_DEADLINE 0
#define SNES_FRAMESKIP_POLICY_PREV_RENDER_WORK 1

#ifndef SNES_FRAMESKIP_POLICY
#define SNES_FRAMESKIP_POLICY SNES_FRAMESKIP_POLICY_PREV_RENDER_WORK
#endif

#ifndef SNES_MAX_FRAMESKIP
#define SNES_MAX_FRAMESKIP 3
#endif

typedef struct {
  int render_next;
  int forced_render_after_max_skips;
  unsigned next_skip_streak;
  unsigned ended_skip_streak;
} snes_frameskip_decision_t;

/* Deadline-based decision retained for controlled A/B builds. */
static inline snes_frameskip_decision_t
snes_frameskip_decide_deadline(int late, unsigned skip_streak) {
  snes_frameskip_decision_t result = {1, 0, 0, 0};
  if (late && skip_streak < SNES_MAX_FRAMESKIP) {
    result.render_next = 0;
    result.next_skip_streak = skip_streak + 1;
  } else if (late) {
    result.ended_skip_streak = skip_streak;
    result.forced_render_after_max_skips = 1;
  } else {
    result.ended_skip_streak = skip_streak;
  }
  return result;
}

/* Use this tick's actual S9xMainLoop work, including ticks whose PPU render
 * was skipped, to select rendering for the next emulation tick. */
static inline snes_frameskip_decision_t
snes_frameskip_decide_previous_core_work(uint64_t core_work_us,
                                         uint64_t frame_period_us,
                                         unsigned skip_streak) {
  snes_frameskip_decision_t result = {1, 0, 0, 0};
  if (core_work_us > frame_period_us && skip_streak < SNES_MAX_FRAMESKIP) {
    result.render_next = 0;
    result.next_skip_streak = skip_streak + 1;
  } else {
    result.ended_skip_streak = skip_streak;
    if (core_work_us > frame_period_us)
      result.forced_render_after_max_skips = 1;
  }
  return result;
}
