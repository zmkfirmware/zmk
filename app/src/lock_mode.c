/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/init.h>
#include <zephyr/pm/device.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/poweroff.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>

#include <hal/nrf_power.h>

#include <zmk/pm.h>
#include <zmk/kscan_595a.h>
#include <zmk/lock_mode.h>
#include <zmk/endpoints.h>

#if IS_ENABLED(CONFIG_ZMK_BLE)
#include <zmk/ble.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_LED_MAP)
#include <zmk/led_map.h>
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic)
#include <zephyr/drivers/gpio.h>
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define LOCK_NODE DT_INST(0, zmk_behavior_lock_mode)

#define WAKE_MASK_ELEM(node, prop, idx) BIT64(DT_PROP_BY_IDX(node, prop, idx))
static const uint64_t lock_wake_mask =
    DT_FOREACH_PROP_ELEM_SEP(LOCK_NODE, wake_columns, WAKE_MASK_ELEM, (|));

/* How long the wake keys must be held, alone, to unlock. */
#define LOCK_HOLD_MS 3000
/* Window from wake for the full combo to be down before going back to sleep. */
#define LOCK_JOIN_MS 1500
/* Poll interval while verifying. */
#define LOCK_POLL_MS 25
/* Poll interval while waiting for held wake keys to be released. */
#define LOCK_RELEASE_POLL_MS 200

static uint8_t lock_locked;     /* persisted flag, loaded from settings */
static bool unlocked_this_boot; /* booted locked and came out unlocked */

bool zmk_lock_mode_unlocked_this_boot(void) { return unlocked_this_boot; }

static int lock_mode_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                                  void *cb_arg) {
    const char *next;

    if (settings_name_steq(name, "locked", &next) && !next && len == sizeof(lock_locked)) {
        read_cb(cb_arg, &lock_locked, sizeof(lock_locked));
    }
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(lock_mode, "lock_mode", NULL, lock_mode_settings_set, NULL, NULL);

static int lock_save_flag(uint8_t val) {
    lock_locked = val;
    return settings_save_one("lock_mode/locked", &lock_locked, sizeof(lock_locked));
}

int zmk_lock_mode_enter(void) {
    const struct device *kscan = DEVICE_DT_GET(DT_CHOSEN(zmk_kscan));

    int ret = lock_save_flag(1);
    if (ret < 0) {
        LOG_ERR("Failed to persist lock flag (%d)", ret);
        return ret;
    }

    /* Flush pending debounced settings saves so changes made within the last
     * save-debounce window (60s) survive the power-off. */
#if IS_ENABLED(CONFIG_ZMK_LED_MAP)
    zmk_led_map_save_now(); /* effect / color / brightness */
#endif
#if !IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#if IS_ENABLED(CONFIG_ZMK_BLE)
    zmk_ble_save_profile_now(); /* active BLE profile */
#endif
    zmk_endpoint_save_preferred_now(); /* USB/BLE output preference */
#endif

#if IS_ENABLED(CONFIG_ZMK_LED_MAP)
    /* Let the lock animation play out (it ends dark) before powering off. */
    k_msleep(zmk_led_map_play_lock_animation() + 100);
#endif

    LOG_INF("lock mode: locking");
    zmk_kscan_595a_arm_lock_wake(kscan, lock_wake_mask);
    ret = zmk_pm_soft_off(); /* does not return on success */

    /* Power-off failed: the keyboard keeps running, so it must not stay
     * locked with an F/J-only wake pattern armed for the next sleep. ZMK's
     * soft-off can also leave devices suspended on failure, so reboot into
     * a clean (unlocked) state. */
    LOG_ERR("lock mode: power-off failed (%d), unlocking and rebooting", ret);
    zmk_kscan_595a_arm_lock_wake(kscan, 0);
    lock_save_flag(0);
    sys_reboot(SYS_REBOOT_COLD);
    return ret;
}

/* Failed verification: go straight back to locked System OFF. This runs in
 * early boot before the other subsystems are initialized, so only the kscan
 * device is suspended — that applies the restricted wake pattern and arms
 * the sense-line wake. Suspending the full device list this early is unsafe:
 * one unrelated device erroring aborts the suspend loop before kscan and
 * powers off with NO wake source armed (appears bricked until reflash).
 * Returns only if the wake source could not be armed; the caller must then
 * fail open (boot normally) rather than power off unwakeable. */
static int lock_power_off(const struct device *kscan) {
    zmk_kscan_595a_arm_lock_wake(kscan, lock_wake_mask);

    while (true) {
        /* A wake key still held would wake the board the instant it powered
         * off, and the kscan refuses to suspend then (-EBUSY) rather than
         * lose its wake source. Wait for release here: BLE and USB are not
         * up yet, so idling in System ON costs only microamps. */
        uint64_t pressed;
        while (zmk_kscan_595a_read_snapshot(kscan, &pressed) == 0 &&
               (pressed & lock_wake_mask) != 0) {
            if (nrf_power_usbregstatus_vbusdet_get(NRF_POWER)) {
                return -EAGAIN; /* power connected while waiting: unlock */
            }
            k_sleep(K_MSEC(LOCK_RELEASE_POLL_MS));
        }

        int ret = pm_device_action_run(kscan, PM_DEVICE_ACTION_SUSPEND);
        if (ret == 0 || ret == -EALREADY) {
            sys_poweroff();
        }
        if (ret != -EBUSY) {
            LOG_ERR("lock mode: failed to arm wake source (%d)", ret);
            return ret;
        }
        /* A key went down between the release check and the suspend: wait
         * for it again. */
    }
}

/* Runs before BLE / USB / kscan / LED initialization: if the keyboard was
 * locked, verify the unlock combo (exactly the wake keys, held alone, for
 * LOCK_HOLD_MS) and otherwise power straight back off. The board stays dark
 * and radio-silent throughout. */
static int lock_mode_boot_check(void) {
    settings_subsys_init();
    settings_load_subtree("lock_mode");

    /* RESETREAS bits accumulate until cleared, so read and clear them on
     * every boot (not only locked ones): otherwise an OFF bit left by a
     * normal sleep wake would make a later reset-button boot look like a
     * key wake and keep the board locked. */
    uint32_t reset_reas = nrf_power_resetreas_get(NRF_POWER);
    nrf_power_resetreas_clear(NRF_POWER, reset_reas);

    if (!lock_locked) {
        return 0;
    }

    /* The lock only survives wakes from System OFF (RESETREAS.OFF, set by
     * the armed wake keys pulling the sense line). Any other boot reason —
     * battery power-on (RESETREAS reads 0 after POR), the reset button,
     * a soft reset after flashing — means deliberate physical access:
     * force-unlock and boot normally. (reset_reas was read and cleared
     * above, on every boot.) */
    unlocked_this_boot = true; /* every path below either unlocks or powers off */

    if ((reset_reas & NRF_POWER_RESETREAS_OFF_MASK) == 0) {
        lock_save_flag(0);
        LOG_INF("lock mode: unlocked by power-on/reset");
        return 0;
    }

    /* Connecting power unlocks automatically: USB VBUS (data or charge-only)
     * is a System OFF wake source on the nRF52840, so plugging in a locked
     * keyboard lands here with VBUS detectable in USBREGSTATUS. Read the
     * register directly since the USB stack is not up yet. */
    if (nrf_power_usbregstatus_vbusdet_get(NRF_POWER)) {
        lock_save_flag(0);
        LOG_INF("lock mode: unlocked by USB power");
        return 0;
    }

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic)
    /* Keep the LED rail off while verifying. Switched through its control
     * GPIOs directly: the ext_power API would persist "off" to flash. */
    static const struct gpio_dt_spec rail[] = {DT_FOREACH_PROP_ELEM_SEP(
        DT_INST(0, zmk_ext_power_generic), control_gpios, GPIO_DT_SPEC_GET_BY_IDX, (, ))};
    for (size_t i = 0; i < ARRAY_SIZE(rail); i++) {
        gpio_pin_set_dt(&rail[i], 0);
    }
#endif

    const struct device *kscan = DEVICE_DT_GET(DT_CHOSEN(zmk_kscan));

    if (!device_is_ready(kscan)) {
        /* Cannot scan or arm a wake source: fail open instead of bricking. */
        LOG_ERR("lock mode: kscan not ready, failing open");
        lock_save_flag(0);
        return 0;
    }

    int64_t join_deadline = k_uptime_get() + LOCK_JOIN_MS;
    int64_t hold_start = 0;
    bool unlock = false;

    while (true) {
        uint64_t pressed = 0;

        if (nrf_power_usbregstatus_vbusdet_get(NRF_POWER)) {
            unlock = true; /* power connected mid-verification */
            break;
        }

        zmk_kscan_595a_read_snapshot(kscan, &pressed);

        if ((pressed & ~lock_wake_mask) != 0) {
            break; /* some other key is down: stay locked */
        }
        if (pressed == lock_wake_mask) {
            if (hold_start == 0) {
                hold_start = k_uptime_get();
            } else if (k_uptime_get() - hold_start >= LOCK_HOLD_MS) {
                unlock = true;
                break;
            }
        } else {
            if (hold_start != 0) {
                break; /* released during the hold: stay locked */
            }
            if (k_uptime_get() > join_deadline) {
                break; /* combo never completed: stay locked */
            }
        }
        k_sleep(K_MSEC(LOCK_POLL_MS));
    }

    if (!unlock) {
        /* Returns only if USB power appeared while waiting for the wake keys
         * to be released, or if the wake source could not be armed. */
        lock_power_off(kscan);
        LOG_WRN("lock mode: could not re-lock, unlocking");
    }

    lock_save_flag(0);
    LOG_INF("lock mode: unlocked");
    return 0;
}

SYS_INIT(lock_mode_boot_check, APPLICATION, 2);
