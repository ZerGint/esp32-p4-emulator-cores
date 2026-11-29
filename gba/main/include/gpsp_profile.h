/* Frame timing counters shared by the frontend and transport tasks.
 *
 * Copyright (C) 2026 Midworld Kim
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef GPSP_PROFILE_H
#define GPSP_PROFILE_H

#include <stdint.h>
#include <stdbool.h>

struct gpsp_profile_phase
{
    uint32_t count;
    uint64_t total_us;
    uint32_t max_us;
};

struct gpsp_profile_window
{
    int64_t start_us;
    int64_t end_us;
    struct gpsp_profile_phase run;
    struct gpsp_profile_phase wait;
    struct gpsp_profile_phase copy;
    struct gpsp_profile_phase send;
};

void gpsp_profile_reset(int64_t now_us);
void gpsp_profile_record_frame(uint32_t run_us, uint32_t wait_us);
void gpsp_profile_record_scheduler(bool skipped_video, bool late_frame);
/* Core frames run beyond the recorded one, as in fast forward. Only the
   frame count grows; their time is in the recorded frame. */
void gpsp_profile_add_frames(uint32_t frames);
/* Frames recorded since boot; gpsp_profile_reset() keeps it. */
uint32_t gpsp_profile_frames(void);
void gpsp_profile_record_copy(uint32_t duration_us);
void gpsp_profile_record_send(uint32_t duration_us);
void gpsp_profile_record_audio(uint32_t generated_frames,
                               uint32_t submitted_frames,
                               uint32_t callback_us);
void gpsp_profile_record_video(uint32_t callback_us, bool accepted);
void gpsp_profile_record_video_queue(uint32_t callback_us, uint32_t depth,
                                    bool queued, bool replaced_old_frame);
void gpsp_profile_record_display_worker(uint32_t worker_us, bool displayed);
void gpsp_profile_record_video_worker_wait(uint32_t wait_us);
void gpsp_profile_record_display_stages(uint32_t ppa_submit_us,
                                        uint32_t ppa_wait_us,
                                        uint32_t lcd_submit_us,
                                        uint32_t vsync_wait_us);
void gpsp_profile_take(int64_t now_us, struct gpsp_profile_window *window);

#endif /* GPSP_PROFILE_H */
