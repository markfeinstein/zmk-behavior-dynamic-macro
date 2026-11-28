/*
 * Copyright (c) 2026 The ZMK Behavior Dynamic Macro Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <zephyr/kernel.h>
#include <zmk/event_manager.h>

struct zmk_zbdm_state_changed {
    bool recording;
    bool playing;
    uint8_t slot;
    int64_t timestamp;
};

ZMK_EVENT_DECLARE(zmk_zbdm_state_changed);

static inline int raise_zmk_zbdm_state_changed_for_slot(bool recording, bool playing,
                                                        uint8_t slot) {
    return raise_zmk_zbdm_state_changed((struct zmk_zbdm_state_changed){
        .recording = recording,
        .playing = playing,
        .slot = slot,
        .timestamp = k_uptime_get(),
    });
}
