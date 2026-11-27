/*
 * Copyright (c) 2026 The ZMK Behavior Dynamic Macro Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>

#include <dt-bindings/zmk/hid_usage_pages.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>

#include "zbdm.h"

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            printk("zbdm settings self-test failed at line %d: %s\n", __LINE__, #expr);            \
            k_panic();                                                                             \
        }                                                                                          \
    } while (false)

struct test_event {
    uint16_t usage_page;
    uint16_t keycode;
    uint8_t implicit_modifiers;
    uint8_t explicit_modifiers;
    uint8_t state;
    uint8_t reserved;
};

struct test_slot_one {
    uint8_t version;
    uint8_t reserved;
    uint16_t len;
    struct test_event events[1];
};

BUILD_ASSERT(sizeof(struct test_event) == 8);
BUILD_ASSERT(sizeof(struct test_slot_one) == 12);

struct read_fixture {
    const void *data;
    ssize_t result;
};

static ssize_t fixture_read(void *cb_arg, void *data, size_t len) {
    struct read_fixture *fixture = cb_arg;
    if (fixture->result < 0) {
        return fixture->result;
    }

    size_t copied = MIN(len, (size_t)fixture->result);
    memcpy(data, fixture->data, copied);
    return fixture->result;
}

#define SAVE_OBSERVATION_COUNT 32

struct save_observation {
    uint8_t slot;
    uint16_t event_count;
    size_t len;
    int64_t uptime_ms;
};

static K_SEM_DEFINE(save_entered, 0, SAVE_OBSERVATION_COUNT);
static K_SEM_DEFINE(save_continue, 0, SAVE_OBSERVATION_COUNT);
static atomic_t save_call_count;
static struct save_observation save_observations[SAVE_OBSERVATION_COUNT];
static int save_results[SAVE_OBSERVATION_COUNT];
static int blocked_save_index = -1;

static int controlled_save(const char *name, const void *value, size_t len) {
    int index = (int)atomic_inc(&save_call_count);
    const struct test_slot_one *slot = value;

    if (index < SAVE_OBSERVATION_COUNT) {
        size_t name_len = strlen(name);
        save_observations[index] = (struct save_observation){
            .slot = name_len > 0U ? (uint8_t)(name[name_len - 1U] - '0') : UINT8_MAX,
            .event_count = slot->len,
            .len = len,
            .uptime_ms = k_uptime_get(),
        };
    }
    k_sem_give(&save_entered);
    if (index == blocked_save_index) {
        k_sem_take(&save_continue, K_FOREVER);
    }
    return index < SAVE_OBSERVATION_COUNT ? save_results[index] : -ENOSPC;
}

static void reset_save_fixture(void) {
    k_sem_reset(&save_entered);
    k_sem_reset(&save_continue);
    atomic_clear(&save_call_count);
    memset(save_observations, 0, sizeof(save_observations));
    memset(save_results, 0, sizeof(save_results));
    blocked_save_index = -1;
    zbdm_test_reset_slots();
    zbdm_test_set_save_cb(controlled_save);
}

static void wait_for_save_calls(int count) {
    for (int i = 0; i < count; i++) {
        CHECK(k_sem_take(&save_entered, K_SECONDS(2)) == 0);
    }
}

static void wait_for_slot_saved(uint32_t slot) {
    for (int i = 0; i < 200 && zbdm_test_slot_save_pending(slot); i++) {
        k_sleep(K_MSEC(5));
    }
    CHECK(!zbdm_test_slot_save_pending(slot));
}

static void record_tap(uint32_t slot, uint16_t keycode) {
    CHECK(zmk_zbdm_record(slot) == 0);
    raise_zmk_keycode_state_changed((struct zmk_keycode_state_changed){
        .usage_page = HID_USAGE_KEY,
        .keycode = keycode,
        .state = true,
        .timestamp = k_uptime_get(),
    });
    raise_zmk_keycode_state_changed((struct zmk_keycode_state_changed){
        .usage_page = HID_USAGE_KEY,
        .keycode = keycode,
        .state = false,
        .timestamp = k_uptime_get(),
    });
}

static void expect_rejected(const char *name, size_t len, struct read_fixture *fixture,
                            int expected) {
    zbdm_test_reset_slots();
    CHECK(zbdm_test_settings_set(name, len, fixture_read, fixture) == expected);

    uint16_t slot_len = UINT16_MAX;
    CHECK(zmk_zbdm_get_slot_length(0, &slot_len) == 0);
    CHECK(slot_len == 0);
}

static void test_settings_parser(void) {
    struct test_slot_one valid = {
        .version = 1,
        .len = 1,
        .events = {{.usage_page = HID_USAGE_KEY, .keycode = 0x04, .state = 1}},
    };
    struct read_fixture full = {.data = &valid, .result = sizeof(valid)};

    expect_rejected("other_0", sizeof(valid), &full, -ENOENT);
    expect_rejected("slot_", sizeof(valid), &full, -EINVAL);
    expect_rejected("slot_+0", sizeof(valid), &full, -EINVAL);
    expect_rejected("slot_00", sizeof(valid), &full, -EINVAL);
    expect_rejected("slot_0x", sizeof(valid), &full, -EINVAL);
    expect_rejected("slot_99", sizeof(valid), &full, -EINVAL);
    expect_rejected("slot_0", 3, &full, -EINVAL);
    expect_rejected("slot_0",
                    sizeof(valid) + CONFIG_ZMK_ZBDM_MAX_EVENTS * sizeof(struct test_event), &full,
                    -EINVAL);

    struct read_fixture failed = {.data = &valid, .result = -EIO};
    expect_rejected("slot_0", sizeof(valid), &failed, -EIO);

    struct read_fixture short_read = {.data = &valid, .result = sizeof(valid) - 1};
    expect_rejected("slot_0", sizeof(valid), &short_read, -EINVAL);

    valid.version = 2;
    expect_rejected("slot_0", sizeof(valid), &full, -EINVAL);
    valid.version = 1;

    valid.events[0].usage_page = 0xffff;
    expect_rejected("slot_0", sizeof(valid), &full, -EINVAL);
    valid.events[0].usage_page = HID_USAGE_KEY;

    valid.events[0].state = 2;
    expect_rejected("slot_0", sizeof(valid), &full, -EINVAL);
    valid.events[0].state = 1;

    zbdm_test_reset_slots();
    CHECK(zbdm_test_settings_set("slot_0", sizeof(valid), fixture_read, &full) == 0);
    uint16_t slot_len = 0;
    CHECK(zmk_zbdm_get_slot_length(0, &slot_len) == 0);
    CHECK(slot_len == 1);
}

static void test_async_stop_and_pending_overwrite_guard(void) {
    reset_save_fixture();
    blocked_save_index = 0;

    record_tap(0, 0x04);
    CHECK(zmk_zbdm_stop() == 0);
    wait_for_save_calls(1);

    CHECK(zbdm_test_slot_save_pending(0));
    CHECK(zbdm_test_try_state_mutexes() == 0);
    CHECK(zmk_zbdm_record(0) == -EAGAIN);
    CHECK(save_observations[0].slot == 0);
    CHECK(save_observations[0].event_count == 2);
    CHECK(save_observations[0].len == sizeof(struct test_slot_one) + sizeof(struct test_event));

    k_sem_give(&save_continue);
    wait_for_slot_saved(0);
}

static void test_capacity_auto_stop_is_async(void) {
    reset_save_fixture();
    blocked_save_index = 0;

    CHECK(zmk_zbdm_record(0) == 0);
    for (uint16_t keycode = 0x04; keycode < 0x06; keycode++) {
        raise_zmk_keycode_state_changed((struct zmk_keycode_state_changed){
            .usage_page = HID_USAGE_KEY,
            .keycode = keycode,
            .state = true,
            .timestamp = k_uptime_get(),
        });
        raise_zmk_keycode_state_changed((struct zmk_keycode_state_changed){
            .usage_page = HID_USAGE_KEY,
            .keycode = keycode,
            .state = false,
            .timestamp = k_uptime_get(),
        });
    }

    wait_for_save_calls(1);
    CHECK(!zmk_zbdm_is_recording());
    CHECK(zbdm_test_slot_save_pending(0));
    CHECK(zbdm_test_try_state_mutexes() == 0);
    CHECK(save_observations[0].event_count == CONFIG_ZMK_ZBDM_MAX_EVENTS);
    k_sem_give(&save_continue);
    wait_for_slot_saved(0);
}

static void test_failed_save_backoff_survives_other_slot_activity(void) {
    reset_save_fixture();
    blocked_save_index = 0;
    save_results[0] = -EIO;

    record_tap(0, 0x05);
    CHECK(zmk_zbdm_stop() == 0);
    wait_for_save_calls(1);
    CHECK(zbdm_test_try_state_mutexes() == 0);

    // Stage another slot while slot 0's failing backend call is still in
    // flight. Releasing the call must let slot 1 progress immediately without
    // making slot 0 eligible before its own retry deadline.
    record_tap(1, 0x06);
    CHECK(zmk_zbdm_stop() == 0);
    k_sem_give(&save_continue);
    wait_for_save_calls(1);
    CHECK(save_observations[1].slot == 1);
    CHECK(zbdm_test_slot_save_pending(0));
    // Backend callback entry precedes persistence completion; wait for the worker to clear it.
    wait_for_slot_saved(1);
    CHECK(!zbdm_test_slot_save_pending(1));

    k_sleep(K_MSEC(CONFIG_ZMK_ZBDM_PERSIST_RETRY_MS / 2));
    CHECK(atomic_get(&save_call_count) == 2);

    wait_for_save_calls(1);
    wait_for_slot_saved(0);
    CHECK(save_observations[2].slot == 0);
    CHECK(save_observations[2].uptime_ms - save_observations[0].uptime_ms >=
          CONFIG_ZMK_ZBDM_PERSIST_RETRY_MS);
    CHECK(atomic_get(&save_call_count) == 3);
}

static void test_schedule_failures_remain_armed_and_propagate(void) {
    // Explicit stop propagates the handoff error but the fallback timer still
    // persists the protected generation.
    reset_save_fixture();
    record_tap(0, 0x0A);
    zbdm_test_fail_next_persistence_schedules(1, -EIO);
    CHECK(zmk_zbdm_stop() == -EIO);
    CHECK(zbdm_test_slot_save_pending(0));
    wait_for_save_calls(1);
    wait_for_slot_saved(0);

    // Clear has the same contract.
    reset_save_fixture();
    zbdm_test_fail_next_persistence_schedules(1, -EIO);
    CHECK(zmk_zbdm_clear(0) == -EIO);
    CHECK(zbdm_test_slot_save_pending(0));
    wait_for_save_calls(1);
    wait_for_slot_saved(0);

    // Capacity auto-stop has no API caller to receive the error, so autonomous
    // fallback is the only recovery source.
    reset_save_fixture();
    CHECK(zmk_zbdm_record(0) == 0);
    for (uint16_t index = 0; index < CONFIG_ZMK_ZBDM_MAX_EVENTS; index++) {
        if (index + 1U == CONFIG_ZMK_ZBDM_MAX_EVENTS) {
            zbdm_test_fail_next_persistence_schedules(1, -EIO);
        }
        raise_zmk_keycode_state_changed((struct zmk_keycode_state_changed){
            .usage_page = HID_USAGE_KEY,
            .keycode = 0x20 + index,
            .state = true,
            .timestamp = k_uptime_get(),
        });
    }
    CHECK(!zmk_zbdm_is_recording());
    CHECK(zbdm_test_slot_save_pending(0));
    wait_for_save_calls(1);
    wait_for_slot_saved(0);

    // Transitioning A -> B must not report success after A's persistence
    // handoff failed. A remains protected and B is not started.
    reset_save_fixture();
    record_tap(0, 0x0B);
    zbdm_test_fail_next_persistence_schedules(1, -EIO);
    CHECK(zmk_zbdm_record(1) == -EIO);
    CHECK(!zmk_zbdm_is_recording());
    CHECK(zbdm_test_slot_save_pending(0));
    wait_for_save_calls(1);
    wait_for_slot_saved(0);
    CHECK(zmk_zbdm_record(1) == 0);
    CHECK(zmk_zbdm_cancel() == 0);
}

static void test_new_generation_supersedes_stale_failed_save(void) {
    reset_save_fixture();
    blocked_save_index = 0;
    save_results[0] = -EIO;

    record_tap(0, 0x06);
    CHECK(zmk_zbdm_stop() == 0);
    wait_for_save_calls(1);
    CHECK(save_observations[0].event_count == 2);

    CHECK(zmk_zbdm_clear(0) == 0);
    CHECK(zbdm_test_slot_save_pending(0));
    k_sem_give(&save_continue);

    wait_for_save_calls(1);
    wait_for_slot_saved(0);
    CHECK(atomic_get(&save_call_count) == 2);
    CHECK(save_observations[1].slot == 0);
    CHECK(save_observations[1].event_count == 0);
    CHECK(save_observations[1].len == offsetof(struct test_slot_one, events));
    k_sleep(K_MSEC(CONFIG_ZMK_ZBDM_PERSIST_RETRY_MS + 5));
    CHECK(atomic_get(&save_call_count) == 2);
}

static void test_repeated_clear_coalesces_latest_generation(void) {
    reset_save_fixture();
    blocked_save_index = 0;

    CHECK(zmk_zbdm_clear(0) == 0);
    wait_for_save_calls(1);
    CHECK(zmk_zbdm_clear(0) == 0);
    CHECK(zmk_zbdm_clear(0) == 0);
    k_sem_give(&save_continue);

    wait_for_save_calls(1);
    wait_for_slot_saved(0);
    CHECK(atomic_get(&save_call_count) == 2);
    CHECK(save_observations[1].event_count == 0);
}

static void test_playback_and_cancel_do_not_disturb_pending_save(void) {
    reset_save_fixture();
    blocked_save_index = 0;

    record_tap(0, 0x0C);
    CHECK(zmk_zbdm_stop() == 0);
    wait_for_save_calls(1);
    CHECK(zbdm_test_slot_save_pending(0));

    CHECK(zmk_zbdm_play(0) == 0);
    CHECK(zmk_zbdm_cancel() == 0);
    CHECK(zbdm_test_slot_save_pending(0));
    k_sem_give(&save_continue);
    wait_for_slot_saved(0);
    CHECK(atomic_get(&save_call_count) == 1);
}

static void test_multiple_slots_progress_independently(void) {
    reset_save_fixture();
    blocked_save_index = 0;

    record_tap(0, 0x07);
    CHECK(zmk_zbdm_stop() == 0);
    wait_for_save_calls(1);

    record_tap(1, 0x08);
    CHECK(zmk_zbdm_stop() == 0);
    CHECK(zbdm_test_slot_save_pending(0));
    CHECK(zbdm_test_slot_save_pending(1));
    k_sem_give(&save_continue);

    wait_for_save_calls(1);
    wait_for_slot_saved(0);
    wait_for_slot_saved(1);
    CHECK(atomic_get(&save_call_count) == 2);
    CHECK(save_observations[0].slot != save_observations[1].slot);
}

static void test_cancel_does_not_persist_transient_recording(void) {
    reset_save_fixture();

    record_tap(0, 0x09);
    CHECK(zmk_zbdm_cancel() == 0);
    k_sleep(K_MSEC(CONFIG_ZMK_ZBDM_PERSIST_RETRY_MS + 5));
    CHECK(atomic_get(&save_call_count) == 0);
    CHECK(!zbdm_test_slot_save_pending(0));
}

static int zbdm_settings_self_test(void) {
    test_settings_parser();
    test_async_stop_and_pending_overwrite_guard();
    test_capacity_auto_stop_is_async();
    test_failed_save_backoff_survives_other_slot_activity();
    test_schedule_failures_remain_armed_and_propagate();
    test_new_generation_supersedes_stale_failed_save();
    test_repeated_clear_coalesces_latest_generation();
    test_playback_and_cancel_do_not_disturb_pending_save();
    test_multiple_slots_progress_independently();
    test_cancel_does_not_persist_transient_recording();
    zbdm_test_set_save_cb(NULL);
    printk("zbdm_settings_self_test: pass\n");
    return 0;
}

// The module starts its persistence queue at CONFIG_APPLICATION_INIT_PRIORITY.
// Run the asynchronous self-test at the end of APPLICATION initialization so
// queue availability never depends on object/link ordering.
BUILD_ASSERT(CONFIG_APPLICATION_INIT_PRIORITY < 99,
             "ZBDM settings self-test must initialize after the module queue");
SYS_INIT(zbdm_settings_self_test, APPLICATION, 99);
