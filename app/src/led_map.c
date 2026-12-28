/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_led_map

#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <zephyr/device.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>

#include <zmk/event_manager.h>
#include <zmk/led_map.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/battery.h>
#include <zmk/activity.h>
#include <zmk/keymap.h>
#include <zmk/rgb_underglow.h>
#include <zmk/workqueue.h>
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_LOCK_MODE)
#include <zmk/lock_mode.h>
#endif

/* HID_INDICATOR_* bitmask values for the host lock states (bit n = LED usage
 * n + 1). Not the HID usage IDs themselves, which only coincide for num/caps. */
#include <dt-bindings/zmk/hid_indicators.h>

#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
#include <zmk/hid_indicators.h>
#include <zmk/events/hid_indicators_changed.h>
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic)
#include <zephyr/drivers/gpio.h>
/* The LED supply rail is switched directly through the ext-power node's
 * control GPIOs rather than the ext_power API: that API persists its on/off
 * state to flash on every change, which suits a user toggle but not the
 * frequent automatic switching done here (idle, dark pause). */
#define LED_RAIL_NODE DT_INST(0, zmk_ext_power_generic)
static const struct gpio_dt_spec led_rail_gpios[] = {
    DT_FOREACH_PROP_ELEM_SEP(LED_RAIL_NODE, control_gpios, GPIO_DT_SPEC_GET_BY_IDX, (, ))};
#endif

#if IS_ENABLED(CONFIG_ZMK_BLE)
#include <zmk/ble.h>
#include <zmk/events/ble_active_profile_changed.h>
#endif

#include <zmk/events/layer_state_changed.h>
#include <zmk/activity.h>
#include <zmk/usb.h>
#include <zmk/endpoints.h>
#include <zmk/events/activity_state_changed.h>
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/battery_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if !DT_HAS_COMPAT_STATUS_OKAY(zmk_led_map)
#error "No zmk,led-map node found in devicetree"
#endif

#define LED_MAP_NODE DT_INST(0, zmk_led_map)
#define LED_STRIP_NODE DT_PHANDLE(LED_MAP_NODE, led_strip)
#define TOTAL_LEDS DT_PROP(LED_STRIP_NODE, chain_length)

/*
 * LED array maps are defined in the board-specific header since
 * Zephyr 4.1 DTS bindings don't generate macros for type: array
 * properties in module bindings.
 */
#if defined(CONFIG_BOARD_DERIVATIVE_REV_A)
#include <derivative_rev_a_led_map.h>
#else
#error "No board-specific LED map header configured"
#endif

/* Indicator LED indices from DTS (int properties work fine) */
#if DT_NODE_HAS_PROP(LED_MAP_NODE, caps_lock_led_index)
#define CAPS_LED_INDEX DT_PROP(LED_MAP_NODE, caps_lock_led_index)
#else
#define CAPS_LED_INDEX -1
#endif

#if DT_NODE_HAS_PROP(LED_MAP_NODE, bt_status_led_index)
#define BT_LED_INDEX DT_PROP(LED_MAP_NODE, bt_status_led_index)
#else
#define BT_LED_INDEX -1
#endif

#if DT_NODE_HAS_PROP(LED_MAP_NODE, layer_status_led_index)
#define LAYER_LED_INDEX DT_PROP(LED_MAP_NODE, layer_status_led_index)
#else
#define LAYER_LED_INDEX -1
#endif

#if DT_NODE_HAS_PROP(LED_MAP_NODE, num_lock_led_index)
#define NUM_LED_INDEX DT_PROP(LED_MAP_NODE, num_lock_led_index)
#else
#define NUM_LED_INDEX -1
#endif

#if DT_NODE_HAS_PROP(LED_MAP_NODE, scroll_lock_led_index)
#define SCROLL_LED_INDEX DT_PROP(LED_MAP_NODE, scroll_lock_led_index)
#else
#define SCROLL_LED_INDEX -1
#endif

/* Per-key effect types */
enum per_key_effect {
    PER_KEY_EFFECT_SOLID,
    PER_KEY_EFFECT_BREATHE,
    PER_KEY_EFFECT_SPECTRUM,
    PER_KEY_EFFECT_SWIRL,
    PER_KEY_EFFECT_REACTIVE_FADE_FULL,
    PER_KEY_EFFECT_REACTIVE_FADE_COOL,
    PER_KEY_EFFECT_REACTIVE_FADE_WARM,
    PER_KEY_EFFECT_REACTIVE_FADE_SOLID,
    PER_KEY_EFFECT_ROW_WAVE_COOL,
    PER_KEY_EFFECT_ROW_WAVE_COOL_REV,
    PER_KEY_EFFECT_ROW_WAVE_WARM,
    PER_KEY_EFFECT_ROW_WAVE_WARM_REV,
    PER_KEY_EFFECT_ROW_WAVE_FULL,
    PER_KEY_EFFECT_ROW_WAVE_FULL_REV,
    PER_KEY_EFFECT_COL_WAVE_COOL,
    PER_KEY_EFFECT_COL_WAVE_COOL_REV,
    PER_KEY_EFFECT_COL_WAVE_WARM,
    PER_KEY_EFFECT_COL_WAVE_WARM_REV,
    PER_KEY_EFFECT_COL_WAVE_FULL,
    PER_KEY_EFFECT_COL_WAVE_FULL_REV,
    PER_KEY_EFFECT_STARRY,
    PER_KEY_EFFECT_RIPPLE,
    PER_KEY_EFFECT_NUMBER
};

#define HUE_MAX 360
#define SAT_MAX 100
#define BRT_MAX 100

/* Shared 50% duty blink gate on the flick period. Pass an elapsed time
 * anchored to the animation's start for a deterministic flash count, or raw
 * uptime for free-running blinks. */
static inline bool flick_phase_on(int64_t t) {
    return (t % CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD) < (CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD / 2);
}

/* BLE status hues used by the per-key profile overlay. (The dedicated BT
 * LED's per-profile palette is a separate table, bt_hues[].) */
#define BT_HUE_CONNECTED 180 /* cyan */
#define BT_HUE_OPEN 240      /* blue */
#define BT_HUE_AWAY 40       /* amber: paired, but the device is not connected */

/* Idle timeout adjustment: 30s..120s in 15s steps (7 levels). */
#define IDLE_TIMEOUT_MIN_MS 30000
#define IDLE_TIMEOUT_MAX_MS 120000
#define IDLE_TIMEOUT_STEP_MS 15000

/* Underglow effect indices (must match rgb_underglow.c enum) */
#define UG_EFFECT_SOLID 0
#define UG_EFFECT_BREATHE 1
#define UG_EFFECT_SPECTRUM 2
#define UG_EFFECT_SWIRL 3

/* Unified pixel buffer -- sole owner */
static const struct device *led_strip_dev;
static struct led_rgb pixels[TOTAL_LEDS];

/* Per-key reactive state */
struct key_reactive_state {
    uint8_t brightness;
    uint16_t hue;
    bool pressed;
    uint8_t hold_ticks;    /* ticks to hold at full brightness before fading */
    uint8_t fade_in_ticks; /* ticks remaining for fade-in ramp */
};

static struct key_reactive_state key_states[PER_KEY_COUNT];

/* Per-key persistent state (independent from underglow) */
struct led_map_state {
    struct zmk_led_hsb color;
    uint8_t current_effect;
    uint8_t animation_speed;
    bool per_key_on;
    bool indicators_on;
    uint32_t idle_timeout_ms;
};

static struct led_map_state lm_state;
static uint16_t pk_animation_step;
static bool led_map_idle;
static bool led_map_dark_paused;   /* rail off: event-driven frame stayed dark */
static int64_t led_map_dark_since; /* start of the current run of dark frames */
static int64_t starry_next_trigger;

/* Indicator cached state */
static struct {
    uint8_t hid_indicators; /* zmk_hid_indicators_t for the current endpoint */
    uint8_t bt_profile_index;
    bool bt_connected;
    int64_t bt_changed_at;    /* timestamp of last BT profile change */
    int64_t bat_requested_at; /* timestamp of last battery display request */
    int64_t denied_at;        /* timestamp of last refused key press */
    int64_t bt_on_wire_at;    /* timestamp of last BLE profile key press while on USB */
    int64_t usb_connected_at; /* timestamp of USB connection */
    int64_t adjust_at;        /* timestamp of last per-key adjustment */
    uint16_t adjust_hue;      /* colour shown by the adjustment indicator */
    uint8_t active_layer;
} indicator_cache;

/* Per-key BLE-profile status overlay: shows the active profile's connection
 * state on its own top-row key (profile 0 -> leftmost key, 1 -> next, ...).
 * Blue flashing = open (never bonded, free to pair a new device); cyan
 * 3 flashes = just connected. Live BLE state is queried at render time; the
 * only cached state is the end of the cyan "just connected" window. */
static int64_t bt_overlay_connected_until;

/* Setting feedback: while a setting is being changed, the letter keys that
 * spell its name (e.g. H and U for hue) are solid white and the top row shows
 * the result: the colour, a level bar, or the sub-effect's colours. */
#define SETTING_FEEDBACK_MS 1500
#define SETTING_LIMIT_BLINK_MS 150 /* off/on time of the blinks at a limit */
#define SETTING_SWEEP_KEY_MS 50    /* wave preview: one more key lights every frame */
#define SPEED_MAX 5
#define SETTING_FEEDBACK_MIN_PCT 25 /* never dimmer than this, to stay readable */

enum setting_row {
    SETTING_ROW_HUE,
    SETTING_ROW_SAT,
    SETTING_ROW_BRT,
    SETTING_ROW_SPD,
    SETTING_ROW_SUB_EFFECT,
};
static int64_t setting_keys_at; /* 0 = never */
static uint64_t setting_keys;   /* bit i = key i is a letter of its name */
static int64_t setting_row_at;  /* 0 = never */
static enum setting_row setting_row_kind;
static bool setting_row_at_limit; /* the press could not change the value any further */

/* Idle fade: fade out when going idle on battery, fade back in on wake. */
#define WAKE_FADE_MS 300
static int64_t idle_fade_start; /* 0 = no fade-out running */
static int64_t wake_fade_start; /* 0 = no fade-in running */

/* Full-board system animations that override everything else. */
enum sys_anim {
    SYS_ANIM_NONE,
    SYS_ANIM_UNLOCK, /* green ring expanding from the board centre */
    SYS_ANIM_LOCK,   /* red ring closing in on the centre, then dark */
};
#define UNLOCK_ANIM_MS 900
#define LOCK_ANIM_MS 600
static enum sys_anim sys_anim;
static int64_t sys_anim_start;
static bool led_map_locking; /* lock animation started: stay dark until power-off */

/* --- HSB to RGB conversion --- */

static struct led_rgb hsb_to_rgb(struct zmk_led_hsb hsb) {
    float r = 0, g = 0, b = 0;

    uint8_t i = hsb.h / 60;
    float v = hsb.b / ((float)BRT_MAX);
    float s = hsb.s / ((float)SAT_MAX);
    float f = hsb.h / ((float)HUE_MAX) * 6 - i;
    float p = v * (1 - s);
    float q = v * (1 - f * s);
    float t = v * (1 - (1 - f) * s);

    switch (i % 6) {
    case 0:
        r = v;
        g = t;
        b = p;
        break;
    case 1:
        r = q;
        g = v;
        b = p;
        break;
    case 2:
        r = p;
        g = v;
        b = t;
        break;
    case 3:
        r = p;
        g = q;
        b = v;
        break;
    case 4:
        r = t;
        g = p;
        b = v;
        break;
    case 5:
        r = v;
        g = p;
        b = q;
        break;
    }

    struct led_rgb rgb = {.r = r * 255, .g = g * 255, .b = b * 255};
    return rgb;
}

static inline uint8_t scale_brt(uint8_t brt, uint8_t max_pct) {
    return (uint8_t)((uint16_t)brt * max_pct / BRT_MAX);
}

/* --- Underglow rendering --- */

static void render_underglow_leds(void) {
#if UNDERGLOW_COUNT == 0
    return;
#else
    struct zmk_rgb_underglow_render_state ug;
    if (zmk_rgb_underglow_get_render_state(&ug) != 0 || !ug.on) {
        return;
    }

    for (int i = 0; i < UNDERGLOW_COUNT; i++) {
        uint8_t led_idx = underglow_map[i];
        if (led_idx >= TOTAL_LEDS) {
            continue;
        }

        struct zmk_led_hsb hsb = ug.color;

        switch (ug.current_effect) {
        case UG_EFFECT_SOLID:
            hsb.b = CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN +
                    (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX - CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN) * hsb.b /
                        BRT_MAX;
            break;
        case UG_EFFECT_BREATHE:
            hsb.b = abs((int)ug.animation_step - 1200) / 12;
            hsb.b = scale_brt(hsb.b, CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX);
            break;
        case UG_EFFECT_SPECTRUM:
            hsb.h = ug.animation_step;
            hsb.b = CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN +
                    (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX - CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN) * hsb.b /
                        BRT_MAX;
            break;
        case UG_EFFECT_SWIRL:
            hsb.h = (HUE_MAX / UNDERGLOW_COUNT * i + ug.animation_step) % HUE_MAX;
            hsb.b = CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN +
                    (CONFIG_ZMK_RGB_UNDERGLOW_BRT_MAX - CONFIG_ZMK_RGB_UNDERGLOW_BRT_MIN) * hsb.b /
                        BRT_MAX;
            break;
        }

        pixels[led_idx] = hsb_to_rgb(hsb);
    }

    zmk_rgb_underglow_advance_animation();
#endif
}

/* --- Per-key rendering --- */

static void per_key_effect_solid(void) {
    struct zmk_led_hsb hsb = lm_state.color;
    hsb.b = scale_brt(hsb.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX);
    struct led_rgb color = hsb_to_rgb(hsb);

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = color;
        }
    }
}

static void per_key_effect_breathe(void) {
    struct zmk_led_hsb hsb = lm_state.color;
    hsb.b = abs((int)pk_animation_step - 1200) / 12;
    hsb.b = scale_brt(hsb.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX);
    struct led_rgb color = hsb_to_rgb(hsb);

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = color;
        }
    }

    pk_animation_step += lm_state.animation_speed * 10;
    if (pk_animation_step > 2400) {
        pk_animation_step = 0;
    }
}

static void per_key_effect_spectrum(void) {
    struct zmk_led_hsb hsb = lm_state.color;
    hsb.h = pk_animation_step;
    hsb.b = scale_brt(hsb.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX);
    struct led_rgb color = hsb_to_rgb(hsb);

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = color;
        }
    }

    pk_animation_step += lm_state.animation_speed;
    pk_animation_step = pk_animation_step % HUE_MAX;
}

static void per_key_effect_swirl(void) {
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        struct zmk_led_hsb hsb = lm_state.color;
        hsb.h = (HUE_MAX * i / PER_KEY_COUNT + pk_animation_step) % HUE_MAX;
        hsb.b = scale_brt(hsb.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX);

        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = hsb_to_rgb(hsb);
        }
    }

    pk_animation_step += lm_state.animation_speed * 2;
    pk_animation_step = pk_animation_step % HUE_MAX;
}

/* Reactive fade ticks based on speed 1-5: 800ms, 600ms, 400ms, 200ms, 0ms */
static inline uint8_t reactive_fade_ticks(void) {
    static const uint8_t ticks[] = {16, 12, 8, 4, 1};
    return ticks[lm_state.animation_speed - 1];
}

/* Colour for reactive-style effects at `brt` percent of the effect's own
 * envelope: computed at full HSB brightness, then scaled once by the combined
 * envelope x user brightness x reactive cap, which keeps sub-levels at low
 * brightness settings. brt must be 0-100. */
static struct led_rgb reactive_rgb(uint16_t hue, uint8_t brt) {
    struct zmk_led_hsb hsb = {.h = hue, .s = lm_state.color.s, .b = BRT_MAX};
    struct led_rgb rgb = hsb_to_rgb(hsb);
    uint32_t scale = (uint32_t)brt * lm_state.color.b * CONFIG_ZMK_LED_MAP_REACTIVE_BRT_MAX;
    uint32_t divisor = (uint32_t)BRT_MAX * 100 * 100;
    rgb.r = (uint8_t)((uint32_t)rgb.r * scale / divisor);
    rgb.g = (uint8_t)((uint32_t)rgb.g * scale / divisor);
    rgb.b = (uint8_t)((uint32_t)rgb.b * scale / divisor);
    return rgb;
}

static void reactive_fade_render(uint16_t hue, int i) {
    uint8_t fade_total = reactive_fade_ticks();
    /* A speed change can leave a fade counter above the new fade length;
     * clamp it so brightness never exceeds 100% (the RGB math would wrap). */
    uint8_t level = MIN(key_states[i].brightness, fade_total);
    uint8_t brt = BRT_MAX * level / fade_total;

    uint8_t led_idx = per_key_map[i];
    if (led_idx < TOTAL_LEDS) {
        pixels[led_idx] = reactive_rgb(hue, brt);
    }
}

static void per_key_effect_reactive_fade_full(void) {
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        if (key_states[i].brightness > 0) {
            reactive_fade_render(key_states[i].hue, i);
        }
    }

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        if (!key_states[i].pressed && key_states[i].brightness > 0) {
            key_states[i].brightness--;
        }
    }
}

static void per_key_effect_reactive_fade_solid(void) {
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        if (key_states[i].brightness > 0) {
            reactive_fade_render(lm_state.color.h, i);
        }
    }

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        if (!key_states[i].pressed && key_states[i].brightness > 0) {
            key_states[i].brightness--;
        }
    }
}

#define STARRY_FADE_IN_TICKS 10  /* ~500ms linear fade in */
#define STARRY_FADE_OUT_TICKS 10 /* ~500ms linear fade out */

static void per_key_effect_starry(void) {
    /* Light a random dark key with a random colour every 200-900 ms at the
     * default speed (3); higher speeds light stars more often. */
    int64_t now = k_uptime_get();
    if (now >= starry_next_trigger) {
        /* Only start a star on a dark key so a lit one never restarts
         * mid-twinkle; on a busy board give up after a few tries. */
        for (int tries = 0; tries < 4; tries++) {
            int idx = k_cycle_get_32() % PER_KEY_COUNT;
            if (key_states[idx].fade_in_ticks || key_states[idx].hold_ticks ||
                key_states[idx].brightness) {
                continue;
            }
            key_states[idx].hue = (uint16_t)(k_cycle_get_32() % HUE_MAX);
            key_states[idx].fade_in_ticks = STARRY_FADE_IN_TICKS;
            key_states[idx].hold_ticks = 20 + (k_cycle_get_32() % 41); /* 1-3s */
            key_states[idx].brightness = STARRY_FADE_OUT_TICKS; /* preload fade-out counter */
            break;
        }
        starry_next_trigger =
            now + (200 + (k_cycle_get_32() % 701)) * 3 / MAX(lm_state.animation_speed, 1);
    }

    /* Render and advance phases: fade in → hold → fade out (all linear) */
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        uint8_t brt;

        if (key_states[i].fade_in_ticks > 0) {
            brt = BRT_MAX * (STARRY_FADE_IN_TICKS - key_states[i].fade_in_ticks) /
                  STARRY_FADE_IN_TICKS;
            key_states[i].fade_in_ticks--;
        } else if (key_states[i].hold_ticks > 0) {
            brt = BRT_MAX;
            key_states[i].hold_ticks--;
        } else if (key_states[i].brightness > 0) {
            brt = BRT_MAX * key_states[i].brightness / STARRY_FADE_OUT_TICKS;
            key_states[i].brightness--;
        } else {
            continue;
        }

        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = reactive_rgb(key_states[i].hue, brt);
        }
    }
}

/* --- Ring geometry (ripple effect, lock/unlock animations) --- */

/* Intensity 0..1 of a ring of radius r and half-width w at distance d. */
static inline float ring_intensity(float d, float r, float w) {
    float off = fabsf(d - r);
    return off < w ? 1.0f - off / w : 0.0f;
}

static inline float key_distance(int key, int16_t x, int16_t y) {
    float dx = (float)(per_key_x[key] - x);
    float dy = (float)(per_key_y[key] - y);
    return sqrtf(dx * dx + dy * dy);
}

/* Board centre and the distance from it to the farthest key centre, for
 * the full-board rings. Computed once at init from the key geometry. */
static int16_t board_cx, board_cy;
static float board_radius;

static void board_geometry_init(void) {
    int16_t min_x = INT16_MAX, max_x = INT16_MIN, min_y = INT16_MAX, max_y = INT16_MIN;
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        min_x = MIN(min_x, per_key_x[i]);
        max_x = MAX(max_x, per_key_x[i]);
        min_y = MIN(min_y, per_key_y[i]);
        max_y = MAX(max_y, per_key_y[i]);
    }
    board_cx = (min_x + max_x) / 2;
    board_cy = (min_y + max_y) / 2;
    board_radius = 0;
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        board_radius = MAX(board_radius, key_distance(i, board_cx, board_cy));
    }
}

/* --- Ripple: each key press sends a ring outward across the board --- */

#define RIPPLE_SLOTS 8       /* concurrent rings; a new press replaces the oldest */
#define RIPPLE_WIDTH 120.0f  /* ring half-width, 1/100 key units */
#define RIPPLE_MAX_R 1300.0f /* ring has faded out completely at this radius */

static struct {
    int64_t start; /* 0 = slot free */
    int16_t x, y;
    uint16_t hue;
} ripples[RIPPLE_SLOTS];
static uint8_t ripple_next;

static void ripple_add(int key) {
    ripples[ripple_next].start = k_uptime_get();
    ripples[ripple_next].x = per_key_x[key];
    ripples[ripple_next].y = per_key_y[key];
    ripples[ripple_next].hue = (uint16_t)(k_cycle_get_32() % HUE_MAX);
    ripple_next = (ripple_next + 1) % RIPPLE_SLOTS;
}

static void per_key_effect_ripple(void) {
    int64_t now = k_uptime_get();
    /* Ring speed in 1/100 key units per ms: 6 keys/s at speed 1 up to
     * 18 keys/s at speed 5. */
    float speed = (300.0f + 300.0f * lm_state.animation_speed) / 1000.0f;

    for (int s = 0; s < RIPPLE_SLOTS; s++) {
        if (ripples[s].start != 0 && (now - ripples[s].start) * speed >= RIPPLE_MAX_R) {
            ripples[s].start = 0; /* faded out */
        }
    }

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        float best = 0.0f;
        uint16_t hue = 0;
        for (int s = 0; s < RIPPLE_SLOTS; s++) {
            if (ripples[s].start == 0) {
                continue;
            }
            float r = (now - ripples[s].start) * speed;
            float v = ring_intensity(key_distance(i, ripples[s].x, ripples[s].y), r, RIPPLE_WIDTH) *
                      (1.0f - r / RIPPLE_MAX_R);
            if (v > best) {
                best = v;
                hue = ripples[s].hue;
            }
        }
        uint8_t led_idx = per_key_map[i];
        if (best > 0.0f && led_idx < TOTAL_LEDS) {
            pixels[led_idx] = reactive_rgb(hue, (uint8_t)(best * BRT_MAX));
        }
    }
}

static void per_key_effect_row_wave(uint16_t hue_start, uint16_t hue_range, int dir) {
    int key_idx = 0;
    for (int row = 0; row < PER_KEY_ROW_COUNT; row++) {
        uint16_t hue = (hue_start + (uint16_t)row * hue_range / (PER_KEY_ROW_COUNT - 1) + HUE_MAX +
                        dir * pk_animation_step) %
                       HUE_MAX;
        struct zmk_led_hsb hsb = {
            .h = hue,
            .s = lm_state.color.s,
            .b = scale_brt(lm_state.color.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX),
        };
        struct led_rgb color = hsb_to_rgb(hsb);

        for (int col = 0; col < per_key_row_sizes[row]; col++) {
            uint8_t led_idx = per_key_map[key_idx++];
            if (led_idx < TOTAL_LEDS) {
                pixels[led_idx] = color;
            }
        }
    }

    pk_animation_step += lm_state.animation_speed;
    pk_animation_step = pk_animation_step % HUE_MAX;
}

static void per_key_effect_col_wave(uint16_t hue_start, uint16_t hue_range, int dir) {
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        uint16_t hue = (hue_start + (uint16_t)per_key_col[i] * hue_range / (PER_KEY_COL_MAX - 1) +
                        HUE_MAX + dir * pk_animation_step) %
                       HUE_MAX;
        struct zmk_led_hsb hsb = {
            .h = hue,
            .s = lm_state.color.s,
            .b = scale_brt(lm_state.color.b, CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX),
        };
        uint8_t led_idx = per_key_map[i];
        if (led_idx < TOTAL_LEDS) {
            pixels[led_idx] = hsb_to_rgb(hsb);
        }
    }

    pk_animation_step += lm_state.animation_speed;
    pk_animation_step = pk_animation_step % HUE_MAX;
}

/* Effects that only light up in response to key presses. */
static bool led_map_effect_event_driven(void) {
    switch (lm_state.current_effect) {
    case PER_KEY_EFFECT_REACTIVE_FADE_FULL:
    case PER_KEY_EFFECT_REACTIVE_FADE_COOL:
    case PER_KEY_EFFECT_REACTIVE_FADE_WARM:
    case PER_KEY_EFFECT_REACTIVE_FADE_SOLID:
    case PER_KEY_EFFECT_RIPPLE:
        return true;
    default:
        return false;
    }
}

static void render_per_key_leds(void) {
    if (!lm_state.per_key_on) {
        return;
    }

    switch (lm_state.current_effect) {
    case PER_KEY_EFFECT_SOLID:
        per_key_effect_solid();
        break;
    case PER_KEY_EFFECT_BREATHE:
        per_key_effect_breathe();
        break;
    case PER_KEY_EFFECT_SPECTRUM:
        per_key_effect_spectrum();
        break;
    case PER_KEY_EFFECT_SWIRL:
        per_key_effect_swirl();
        break;
    case PER_KEY_EFFECT_REACTIVE_FADE_FULL:
    case PER_KEY_EFFECT_REACTIVE_FADE_COOL:
    case PER_KEY_EFFECT_REACTIVE_FADE_WARM:
        per_key_effect_reactive_fade_full();
        break;
    case PER_KEY_EFFECT_REACTIVE_FADE_SOLID:
        per_key_effect_reactive_fade_solid();
        break;
    case PER_KEY_EFFECT_ROW_WAVE_COOL:
        per_key_effect_row_wave(120, 120, 1);
        break;
    case PER_KEY_EFFECT_ROW_WAVE_WARM:
        per_key_effect_row_wave(0, 60, 1);
        break;
    case PER_KEY_EFFECT_ROW_WAVE_FULL:
        per_key_effect_row_wave(0, 359, 1);
        break;
    case PER_KEY_EFFECT_ROW_WAVE_COOL_REV:
        per_key_effect_row_wave(120, 120, -1);
        break;
    case PER_KEY_EFFECT_ROW_WAVE_WARM_REV:
        per_key_effect_row_wave(0, 60, -1);
        break;
    case PER_KEY_EFFECT_ROW_WAVE_FULL_REV:
        per_key_effect_row_wave(0, 359, -1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_COOL:
        per_key_effect_col_wave(120, 120, 1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_WARM:
        per_key_effect_col_wave(0, 60, 1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_FULL:
        per_key_effect_col_wave(0, 359, 1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_COOL_REV:
        per_key_effect_col_wave(120, 120, -1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_WARM_REV:
        per_key_effect_col_wave(0, 60, -1);
        break;
    case PER_KEY_EFFECT_COL_WAVE_FULL_REV:
        per_key_effect_col_wave(0, 359, -1);
        break;
    case PER_KEY_EFFECT_STARRY:
        per_key_effect_starry();
        break;
    case PER_KEY_EFFECT_RIPPLE:
        per_key_effect_ripple();
        break;
    default:
        break;
    }
}

/* --- Layer colours (layer status LED) --- */

static const struct led_rgb layer_colors[] = {
    {.r = CONFIG_ZMK_LED_MAP_LAYER1_R,
     .g = CONFIG_ZMK_LED_MAP_LAYER1_G,
     .b = CONFIG_ZMK_LED_MAP_LAYER1_B},
    {.r = CONFIG_ZMK_LED_MAP_LAYER2_R,
     .g = CONFIG_ZMK_LED_MAP_LAYER2_G,
     .b = CONFIG_ZMK_LED_MAP_LAYER2_B},
    {.r = CONFIG_ZMK_LED_MAP_LAYER3_R,
     .g = CONFIG_ZMK_LED_MAP_LAYER3_G,
     .b = CONFIG_ZMK_LED_MAP_LAYER3_B},
    {.r = CONFIG_ZMK_LED_MAP_LAYER4_R,
     .g = CONFIG_ZMK_LED_MAP_LAYER4_G,
     .b = CONFIG_ZMK_LED_MAP_LAYER4_B},
    {.r = CONFIG_ZMK_LED_MAP_LAYER5_R,
     .g = CONFIG_ZMK_LED_MAP_LAYER5_G,
     .b = CONFIG_ZMK_LED_MAP_LAYER5_B},
    {.r = CONFIG_ZMK_LED_MAP_LAYER6_R,
     .g = CONFIG_ZMK_LED_MAP_LAYER6_G,
     .b = CONFIG_ZMK_LED_MAP_LAYER6_B},
    {.r = CONFIG_ZMK_LED_MAP_LAYER7_R,
     .g = CONFIG_ZMK_LED_MAP_LAYER7_G,
     .b = CONFIG_ZMK_LED_MAP_LAYER7_B},
};

/* --- Effect groups (effect cycling) --- */

/* Main cycle (EFF/EFR): one entry per group, ascending effect values. */
static const uint8_t effect_main_groups[] = {
    PER_KEY_EFFECT_SOLID,
    PER_KEY_EFFECT_BREATHE,
    PER_KEY_EFFECT_SPECTRUM,
    PER_KEY_EFFECT_SWIRL,
    PER_KEY_EFFECT_REACTIVE_FADE_FULL,
    PER_KEY_EFFECT_ROW_WAVE_COOL,
    PER_KEY_EFFECT_COL_WAVE_COOL,
    PER_KEY_EFFECT_STARRY,
    PER_KEY_EFFECT_RIPPLE,
};

/* Sub-effect cycles (SUB_EFF/SUB_EFR). */
static const uint8_t group_basic[] = {
    PER_KEY_EFFECT_SOLID,
    PER_KEY_EFFECT_BREATHE,
    PER_KEY_EFFECT_SPECTRUM,
    PER_KEY_EFFECT_SWIRL,
};
static const uint8_t group_fade[] = {
    PER_KEY_EFFECT_REACTIVE_FADE_FULL,
    PER_KEY_EFFECT_REACTIVE_FADE_COOL,
    PER_KEY_EFFECT_REACTIVE_FADE_WARM,
    PER_KEY_EFFECT_REACTIVE_FADE_SOLID,
};
static const uint8_t group_row_wave[] = {
    PER_KEY_EFFECT_ROW_WAVE_COOL, PER_KEY_EFFECT_ROW_WAVE_COOL_REV,
    PER_KEY_EFFECT_ROW_WAVE_WARM, PER_KEY_EFFECT_ROW_WAVE_WARM_REV,
    PER_KEY_EFFECT_ROW_WAVE_FULL, PER_KEY_EFFECT_ROW_WAVE_FULL_REV,
};
static const uint8_t group_col_wave[] = {
    PER_KEY_EFFECT_COL_WAVE_COOL, PER_KEY_EFFECT_COL_WAVE_COOL_REV,
    PER_KEY_EFFECT_COL_WAVE_WARM, PER_KEY_EFFECT_COL_WAVE_WARM_REV,
    PER_KEY_EFFECT_COL_WAVE_FULL, PER_KEY_EFFECT_COL_WAVE_FULL_REV,
};
static const struct {
    const uint8_t *effects;
    uint8_t len;
} effect_sub_groups[] = {
    {group_basic, ARRAY_SIZE(group_basic)},
    {group_fade, ARRAY_SIZE(group_fade)},
    {group_row_wave, ARRAY_SIZE(group_row_wave)},
    {group_col_wave, ARRAY_SIZE(group_col_wave)},
};

static int effect_main_index(uint8_t effect) {
    for (int i = ARRAY_SIZE(effect_main_groups) - 1; i >= 0; i--) {
        if (effect >= effect_main_groups[i]) {
            return i;
        }
    }
    return 0;
}

/* Sub-effect group containing `effect` (NULL if it has none) and its index. */
static int effect_sub_group(uint8_t effect, const uint8_t **effects, int *idx) {
    for (int g = 0; g < (int)ARRAY_SIZE(effect_sub_groups); g++) {
        for (int i = 0; i < effect_sub_groups[g].len; i++) {
            if (effect_sub_groups[g].effects[i] == effect) {
                *effects = effect_sub_groups[g].effects;
                *idx = i;
                return effect_sub_groups[g].len;
            }
        }
    }
    *effects = NULL;
    *idx = 0;
    return 0;
}

/* --- System animations (lock / unlock) --- */

static int sys_anim_duration(void) {
    return sys_anim == SYS_ANIM_UNLOCK ? UNLOCK_ANIM_MS
           : sys_anim == SYS_ANIM_LOCK ? LOCK_ANIM_MS
                                       : 0;
}

static bool sys_anim_active(void) {
    return sys_anim != SYS_ANIM_NONE && k_uptime_get() - sys_anim_start < sys_anim_duration();
}

static void sys_anim_begin(enum sys_anim anim) {
    sys_anim = anim;
    sys_anim_start = k_uptime_get();
}

/* Unlock: a green ring expands from the board centre past the edges.
 * Lock: the whole board goes dark and a red ring closes in on the centre.
 * Both fade as they go. Shown regardless of the per-key/indicator toggles. */
static void render_sys_anim(void) {
    if (!sys_anim_active()) {
        return;
    }
    float t = (float)(k_uptime_get() - sys_anim_start) / sys_anim_duration();
    const float width = 150.0f;
    float span = board_radius + width;
    float radius;
    uint16_t hue;

    if (sys_anim == SYS_ANIM_LOCK) {
        memset(pixels, 0, sizeof(pixels)); /* indicators go dark too */
        radius = (1.0f - t) * span;
        hue = 0;
    } else {
        radius = t * span;
        hue = 120;
    }
    float amp = 1.0f - t;

    for (int i = 0; i < PER_KEY_COUNT; i++) {
        uint8_t led_idx = per_key_map[i];
        if (led_idx >= TOTAL_LEDS) {
            continue;
        }
        float v = ring_intensity(key_distance(i, board_cx, board_cy), radius, width) * amp;
        struct zmk_led_hsb hsb = {
            .h = hue, .s = SAT_MAX, .b = (uint8_t)(v * CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX)};
        pixels[led_idx] = hsb_to_rgb(hsb);
    }
}

/* --- Setting feedback --- */

static bool setting_keys_active(void) {
    return setting_keys_at > 0 && k_uptime_get() - setting_keys_at < SETTING_FEEDBACK_MS;
}

static bool setting_row_active(void) {
    return setting_row_at > 0 && k_uptime_get() - setting_row_at < SETTING_FEEDBACK_MS;
}

static int color_brt_min(void) {
    /* Keep a few steps of floor so the LEDs never dim to nothing, but never
     * above the configured start brightness (BRD must not brighten). */
    return MIN(CONFIG_ZMK_RGB_UNDERGLOW_BRT_STEP * 3, CONFIG_ZMK_LED_MAP_BRT_START);
}

/* Brightness the current effect would use for a fully lit key, in percent. */
static uint8_t setting_feedback_pct(void) {
    bool reactive_cap =
        led_map_effect_event_driven() || lm_state.current_effect == PER_KEY_EFFECT_STARRY;
    uint8_t cap =
        reactive_cap ? CONFIG_ZMK_LED_MAP_REACTIVE_BRT_MAX : CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX;
    return MAX(scale_brt(lm_state.color.b, cap), SETTING_FEEDBACK_MIN_PCT);
}

static void set_key_color(int key, uint16_t hue, uint8_t sat, uint8_t pct) {
    uint8_t led_idx = per_key_map[key];
    if (led_idx < TOTAL_LEDS) {
        pixels[led_idx] = hsb_to_rgb((struct zmk_led_hsb){.h = hue, .s = sat, .b = pct});
    }
}

/* Number of half keys to light for `value` on a level bar over the top row:
 * one key at the minimum, the whole row at the maximum, with a half-bright
 * last key for the steps in between. */
static int setting_bar_half_keys(int value, int min, int max) {
    int span = 2 * per_key_row_sizes[0] - 2;
    int range = max - min;
    return 2 + (MAX(value - min, 0) * span + range / 2) / range;
}

/* Top row preview of the current sub-effect in its own colours: the cool, warm
 * or full hue range spread over the row, or the chosen colour. Waves fill in
 * from the side they travel from, which tells a wave and its reverse apart. */
static void render_sub_effect_row(int64_t elapsed, uint8_t pct) {
    int row_len = per_key_row_sizes[0];
    int hue_start = 0;
    int hue_range = HUE_MAX - HUE_MAX / row_len; /* full circle, no repeated red */
    int wave_dir = 0;
    int hue_shift = 0;

    switch (lm_state.current_effect) {
    case PER_KEY_EFFECT_BREATHE: {
        /* One breath: full, dark, full */
        int half = SETTING_FEEDBACK_MS / 2;
        pct = pct * abs((int)elapsed - half) / half;
    }
        __fallthrough;
    case PER_KEY_EFFECT_SOLID:
    case PER_KEY_EFFECT_REACTIVE_FADE_SOLID:
        hue_start = lm_state.color.h;
        hue_range = 0;
        break;
    case PER_KEY_EFFECT_SPECTRUM:
        /* The whole row runs through the colours together */
        hue_range = 0;
        hue_shift = (int)elapsed * HUE_MAX / SETTING_FEEDBACK_MS;
        break;
    case PER_KEY_EFFECT_REACTIVE_FADE_COOL:
    case PER_KEY_EFFECT_ROW_WAVE_COOL:
    case PER_KEY_EFFECT_ROW_WAVE_COOL_REV:
    case PER_KEY_EFFECT_COL_WAVE_COOL:
    case PER_KEY_EFFECT_COL_WAVE_COOL_REV:
        hue_start = 120;
        hue_range = 120;
        break;
    case PER_KEY_EFFECT_REACTIVE_FADE_WARM:
    case PER_KEY_EFFECT_ROW_WAVE_WARM:
    case PER_KEY_EFFECT_ROW_WAVE_WARM_REV:
    case PER_KEY_EFFECT_COL_WAVE_WARM:
    case PER_KEY_EFFECT_COL_WAVE_WARM_REV:
        hue_range = 60;
        break;
    default:
        break;
    }

    switch (lm_state.current_effect) {
    case PER_KEY_EFFECT_ROW_WAVE_COOL:
    case PER_KEY_EFFECT_ROW_WAVE_WARM:
    case PER_KEY_EFFECT_ROW_WAVE_FULL:
    case PER_KEY_EFFECT_COL_WAVE_COOL:
    case PER_KEY_EFFECT_COL_WAVE_WARM:
    case PER_KEY_EFFECT_COL_WAVE_FULL:
        wave_dir = -1; /* hues rise with time, so the pattern moves left */
        break;
    case PER_KEY_EFFECT_ROW_WAVE_COOL_REV:
    case PER_KEY_EFFECT_ROW_WAVE_WARM_REV:
    case PER_KEY_EFFECT_ROW_WAVE_FULL_REV:
    case PER_KEY_EFFECT_COL_WAVE_COOL_REV:
    case PER_KEY_EFFECT_COL_WAVE_WARM_REV:
    case PER_KEY_EFFECT_COL_WAVE_FULL_REV:
        wave_dir = 1;
        break;
    default:
        break;
    }

    int filled = wave_dir == 0 ? row_len : (int)(elapsed / SETTING_SWEEP_KEY_MS) + 1;
    for (int k = 0; k < row_len; k++) {
        int order = wave_dir < 0 ? row_len - 1 - k : k;
        int hue = (hue_start + k * hue_range / (row_len - 1) + hue_shift) % HUE_MAX;
        set_key_color(k, hue, lm_state.color.s, order < filled ? pct : 0);
    }
}

/* Top row: hue and saturation fill it with the chosen colour, brightness is a
 * bar in that colour, speed a white bar, and a sub-effect shows its colours.
 * Blinks twice when the setting can't go any further. */
static void render_setting_row(void) {
    if (!setting_row_active()) {
        return;
    }
    int64_t elapsed = k_uptime_get() - setting_row_at;
    int64_t phase = elapsed / SETTING_LIMIT_BLINK_MS;
    int row_len = per_key_row_sizes[0];
    uint8_t pct = setting_feedback_pct();
    if (setting_row_at_limit && (phase == 0 || phase == 2)) {
        pct = 0;
    }

    int half_keys = 2 * row_len;
    uint8_t sat = lm_state.color.s;
    switch (setting_row_kind) {
    case SETTING_ROW_SUB_EFFECT:
        render_sub_effect_row(elapsed, pct);
        return;
    case SETTING_ROW_BRT:
        half_keys = setting_bar_half_keys(lm_state.color.b, color_brt_min(), BRT_MAX);
        break;
    case SETTING_ROW_SPD:
        half_keys = setting_bar_half_keys(lm_state.animation_speed, 1, SPEED_MAX);
        sat = 0;
        break;
    default:
        break;
    }

    for (int k = 0; k < row_len; k++) {
        int fill = CLAMP(half_keys - 2 * k, 0, 2);
        set_key_color(k, lm_state.color.h, sat, pct * fill / 2);
    }
}

static void render_setting_keys(void) {
    if (!setting_keys_active()) {
        return;
    }
    uint8_t pct = setting_feedback_pct();
    for (int i = 0; i < PER_KEY_COUNT; i++) {
        if (setting_keys & BIT64(i)) {
            set_key_color(i, 0, 0, pct);
        }
    }
}

static void setting_row_show(enum setting_row setting, bool at_limit) {
    setting_row_kind = setting;
    setting_row_at_limit = at_limit;
    setting_row_at = k_uptime_get();
}

/* --- Per-key BLE profile status overlay --- */

/* The overlay occupies the top per-key row; the whole row is blanked while
 * the BLE profile status is flashing so it does not mix with the per-key
 * effect. Row width comes from the board LED-map header. */
#define BT_STATUS_ROW_KEYS (per_key_row_sizes[0])

/* How long BT status feedback runs after a profile change: 3 blink periods.
 * Shared by the overlay's cyan window and the dedicated BT LED's solid
 * window so the two indicators start and stop together. */
#define BT_STATUS_FEEDBACK_MS (3 * CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD)

/* True while the per-key BLE profile status is being shown (blue "ready to
 * connect", or the cyan just-connected 3-flash). Used to blank the top row,
 * to suppress the dedicated BT status LED (redundant), and to keep the render
 * timer alive via led_map_check_timer(). Gated like the dedicated BT LED
 * (only after a profile change, not on USB) but deliberately NOT on the
 * per-key/indicator toggles: BLE status lights up even on a dark board. */
static bool bt_profile_overlay_active(void) {
#if IS_ENABLED(CONFIG_ZMK_BLE)
    if (indicator_cache.bt_changed_at <= 0 ||
        zmk_endpoint_get_selected().transport == ZMK_TRANSPORT_USB) {
        return false;
    }
    if (bt_overlay_connected_until > k_uptime_get()) {
        return true; /* cyan just-connected window */
    }
    /* Blue: the active profile is open (never bonded) and waiting for a new
     * device. Queried live so state restored by settings load after init, or
     * changed without an event, is never stale. */
    return zmk_ble_active_profile_is_open() && !zmk_ble_active_profile_is_connected();
#else
    return false;
#endif
}

/* True while showing a BLE profile change made with a key press during USB
 * output: the output stays on USB (indicator LEDs hold the USB green) and only
 * the profile behind it changed (its key flashes 3 times). Ends early if the
 * output leaves USB, where the regular BLE status takes over. */
static bool bt_on_wire_active(void) {
    return indicator_cache.bt_on_wire_at > 0 &&
           k_uptime_get() - indicator_cache.bt_on_wire_at < BT_STATUS_FEEDBACK_MS &&
           zmk_endpoint_get_selected().transport == ZMK_TRANSPORT_USB;
}

/* Overlay the active BLE profile's status onto its top-row key:
 *   - cyan, 3 flashes  : the profile just connected (after switching to it)
 *   - blue, flashing   : the profile is open / ready to pair a new device
 *   - amber            : paired but not connected (only shown while on USB;
 *                        on BLE the dedicated BT LED flicks for this)
 * Only the active profile's key is shown. Profile index maps directly to key
 * position (0 = leftmost top-row key). */
static void render_bt_profile_overlay(void) {
#if IS_ENABLED(CONFIG_ZMK_BLE)
    bool on_wire = bt_on_wire_active();
    if (!on_wire && !bt_profile_overlay_active()) {
        return; /* no status to show; per-key effect runs normally */
    }

    /* Blank the whole top row while showing status so the flash reads cleanly
     * instead of mixing with the per-key effect. */
    for (int i = 0; i < BT_STATUS_ROW_KEYS; i++) {
        uint8_t idx = per_key_map[i];
        if (idx < TOTAL_LEDS) {
            pixels[idx] = (struct led_rgb){0};
        }
    }

    uint8_t p = zmk_ble_active_profile_index();
    if (p >= BT_STATUS_ROW_KEYS) {
        return; /* profile has no key on the top row */
    }
    uint8_t led_idx = per_key_map[p];
    if (led_idx >= TOTAL_LEDS) {
        return;
    }

    /* Blink phase is anchored to the profile-change timestamp (like the
     * battery display) so the cyan window renders exactly 3 clean flashes
     * no matter when the connect lands. */
    int64_t now = k_uptime_get();
    int64_t start = on_wire ? indicator_cache.bt_on_wire_at : indicator_cache.bt_changed_at;
    if (flick_phase_on(now - start)) {
        uint16_t hue;
        if (on_wire) {
            hue = zmk_ble_active_profile_is_connected() ? BT_HUE_CONNECTED
                  : zmk_ble_active_profile_is_open()    ? BT_HUE_OPEN
                                                        : BT_HUE_AWAY;
        } else {
            hue = (bt_overlay_connected_until > now) ? BT_HUE_CONNECTED : BT_HUE_OPEN;
        }
        struct zmk_led_hsb hsb = {.h = hue, .s = SAT_MAX, .b = CONFIG_ZMK_LED_MAP_PER_KEY_BRT_MAX};
        pixels[led_idx] = hsb_to_rgb(hsb);
    }
#endif
}

/* --- Indicator rendering --- */

/* "Can't do that" feedback for a key press that was refused: switching to USB
 * with no USB host connected, or lock mode while USB powered. All three indicator LEDs blink red 3
 * times. The period is a multiple of twice the 50 ms frame time so every blink has the same length.
 */
#define DENIED_PERIOD_MS 400
#define DENIED_MS (3 * DENIED_PERIOD_MS)

static bool denied_active(void) {
    return indicator_cache.denied_at > 0 && k_uptime_get() - indicator_cache.denied_at < DENIED_MS;
}

/* True when a host lock indicator (HID_INDICATOR_* mask) is on for the
 * current endpoint. Lock states only mean something while that host is
 * connected: a BLE host that went away would otherwise leave its last
 * state lit indefinitely. */
static inline bool lock_indicator_on(uint8_t mask) {
#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
    return (indicator_cache.hid_indicators & mask) && zmk_endpoint_is_connected();
#else
    return false;
#endif
}

static void render_indicator_leds(void) {
/* Scale an RGB value by indicator brightness percentage */
#define INDICATOR_SCALE_RGB(rgb_val)                                                               \
    ((struct led_rgb){                                                                             \
        .r = (uint8_t)((uint16_t)(rgb_val).r * CONFIG_ZMK_LED_MAP_INDICATOR_BRT_MAX / 100),        \
        .g = (uint8_t)((uint16_t)(rgb_val).g * CONFIG_ZMK_LED_MAP_INDICATOR_BRT_MAX / 100),        \
        .b = (uint8_t)((uint16_t)(rgb_val).b * CONFIG_ZMK_LED_MAP_INDICATOR_BRT_MAX / 100),        \
    })

    /* Refused key press: exclusive control of the indicator LEDs, and shown
     * regardless of the indicators toggle since a key press asked for it. */
    if (denied_active()) {
        struct led_rgb red = {0};
        if ((k_uptime_get() - indicator_cache.denied_at) % DENIED_PERIOD_MS <
            DENIED_PERIOD_MS / 2) {
            red.r = 255;
        }
#if CAPS_LED_INDEX >= 0
        pixels[CAPS_LED_INDEX] = INDICATOR_SCALE_RGB(red);
#endif
#if BT_LED_INDEX >= 0
        pixels[BT_LED_INDEX] = INDICATOR_SCALE_RGB(red);
#endif
#if LAYER_LED_INDEX >= 0
        pixels[LAYER_LED_INDEX] = INDICATOR_SCALE_RGB(red);
#endif
        return;
    }

    /* Battery display takes exclusive control of indicator LEDs.
     * Flick 3 times then off. During off phase, indicator LEDs are black. */
    {
        int64_t bat_elapsed = k_uptime_get() - indicator_cache.bat_requested_at;
        int period = CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD;
        int total_duration = 3 * period;

        if (indicator_cache.bat_requested_at > 0 && bat_elapsed < total_duration) {
            struct led_rgb black = {.r = 0, .g = 0, .b = 0};
            bool show = flick_phase_on(bat_elapsed);

            struct led_rgb led0 = black, led1 = black, led2 = black;

            if (show) {
                uint8_t soc = zmk_battery_state_of_charge();
                struct led_rgb cyan = {.r = 0, .g = 255, .b = 255};
                struct led_rgb red = {.r = 255, .g = 0, .b = 0};

                if (soc >= 80) {
                    led0 = cyan;
                    led1 = cyan;
                    led2 = cyan;
                } else if (soc >= 50) {
                    led1 = cyan;
                    led2 = cyan;
                } else if (soc >= 20) {
                    led2 = cyan;
                } else {
                    led2 = red;
                }
            }

#if CAPS_LED_INDEX >= 0
            pixels[CAPS_LED_INDEX] = INDICATOR_SCALE_RGB(led0);
#endif
#if BT_LED_INDEX >= 0
            pixels[BT_LED_INDEX] = INDICATOR_SCALE_RGB(led1);
#endif
#if LAYER_LED_INDEX >= 0
            pixels[LAYER_LED_INDEX] = INDICATOR_SCALE_RGB(led2);
#endif
            return;
        }
    }

    /* BLE profile switched while on USB: steady USB green says the output is
     * still wired while the profile's own key flashes its status. */
    if (bt_on_wire_active()) {
        struct led_rgb green = {.r = 0, .g = 255, .b = 0};
#if CAPS_LED_INDEX >= 0
        pixels[CAPS_LED_INDEX] = INDICATOR_SCALE_RGB(green);
#endif
#if BT_LED_INDEX >= 0
        pixels[BT_LED_INDEX] = INDICATOR_SCALE_RGB(green);
#endif
#if LAYER_LED_INDEX >= 0
        pixels[LAYER_LED_INDEX] = INDICATOR_SCALE_RGB(green);
#endif
        return;
    }

    /* Everything below is ambient indicator state governed by the
     * indicators toggle. The battery display above is an explicit request
     * (key press or low-battery warning) and shows regardless. */
    if (!lm_state.indicators_on) {
        return;
    }

    /* USB connection animation: one green sweep in then out across the
     * indicator LEDs (5 steps x 125 ms = 625 ms)
     * Step 0: LED 0
     * Step 1: LED 0,1
     * Step 2: LED 0,1,2
     * Step 3: LED 1,2
     * Step 4: LED 2
     */
    {
        int64_t usb_elapsed = k_uptime_get() - indicator_cache.usb_connected_at;
        int period = 125;
        int steps_per_cycle = 5;
        int total_duration = steps_per_cycle * period;

        if (indicator_cache.usb_connected_at > 0 && usb_elapsed < total_duration) {
            struct led_rgb green = {.r = 0, .g = 255, .b = 0};
            int step = (int)(usb_elapsed / period) % steps_per_cycle;

#if CAPS_LED_INDEX >= 0
            if (step <= 2) {
                pixels[CAPS_LED_INDEX] = INDICATOR_SCALE_RGB(green);
            }
#endif
#if BT_LED_INDEX >= 0
            if (step >= 1 && step <= 3) {
                pixels[BT_LED_INDEX] = INDICATOR_SCALE_RGB(green);
            }
#endif
#if LAYER_LED_INDEX >= 0
            if (step >= 2) {
                pixels[LAYER_LED_INDEX] = INDICATOR_SCALE_RGB(green);
            }
#endif
            return;
        }
    }

    /* Normal indicator rendering (caps lock / adjustment, num lock, scroll
     * lock, BT, layer) */

#if CAPS_LED_INDEX >= 0
    {
        int64_t adj_elapsed = k_uptime_get() - indicator_cache.adjust_at;
        if (indicator_cache.adjust_at > 0 && adj_elapsed < 1000) {
            /* Adjustment indicator: a red (min) to purple (max) level gauge */
            struct zmk_led_hsb hsb = {.h = indicator_cache.adjust_hue, .s = SAT_MAX, .b = BRT_MAX};
            pixels[CAPS_LED_INDEX] = INDICATOR_SCALE_RGB(hsb_to_rgb(hsb));
        } else if (lock_indicator_on(HID_INDICATOR_CAPS_LOCK)) {
            struct led_rgb color = {
                .r = CONFIG_ZMK_LED_MAP_CAPS_R,
                .g = CONFIG_ZMK_LED_MAP_CAPS_G,
                .b = CONFIG_ZMK_LED_MAP_CAPS_B,
            };
            pixels[CAPS_LED_INDEX] = INDICATOR_SCALE_RGB(color);
        }
    }
#endif

#if NUM_LED_INDEX >= 0
    if (lock_indicator_on(HID_INDICATOR_NUM_LOCK)) {
        struct led_rgb color = {
            .r = CONFIG_ZMK_LED_MAP_NUM_R,
            .g = CONFIG_ZMK_LED_MAP_NUM_G,
            .b = CONFIG_ZMK_LED_MAP_NUM_B,
        };
        pixels[NUM_LED_INDEX] = INDICATOR_SCALE_RGB(color);
    }
#endif

#if SCROLL_LED_INDEX >= 0
    if (lock_indicator_on(HID_INDICATOR_SCROLL_LOCK)) {
        struct led_rgb color = {
            .r = CONFIG_ZMK_LED_MAP_SCROLL_R,
            .g = CONFIG_ZMK_LED_MAP_SCROLL_G,
            .b = CONFIG_ZMK_LED_MAP_SCROLL_B,
        };
        pixels[SCROLL_LED_INDEX] = INDICATOR_SCALE_RGB(color);
    }
#endif

#if BT_LED_INDEX >= 0
    {
        /* BT indicator: only active on boot or profile switch, not on USB.
         * Connected: solid for the shared feedback window, then off.
         * Not connected: flick until idle timeout.
         * Suppressed while the per-key profile overlay is showing (redundant).
         * The solid window matches the overlay's cyan window so the LED does
         * not pop back on after the overlay's flashes end. */
        if (indicator_cache.bt_changed_at > 0 &&
            zmk_endpoint_get_selected().transport != ZMK_TRANSPORT_USB &&
            !bt_profile_overlay_active()) {
            /* Per-profile palette: blue, green, red, yellow, magenta.
             * One entry per profile (ZMK_BLE_PROFILE_COUNT = 5 here). */
            static const uint16_t bt_hues[] = {240, 120, 0, 60, 300};
            uint8_t idx = indicator_cache.bt_profile_index % ARRAY_SIZE(bt_hues);
            struct zmk_led_hsb hsb = {.h = bt_hues[idx], .s = SAT_MAX, .b = BRT_MAX};
            struct led_rgb color = hsb_to_rgb(hsb);

            if (indicator_cache.bt_connected) {
                int64_t elapsed = k_uptime_get() - indicator_cache.bt_changed_at;
                if (elapsed < BT_STATUS_FEEDBACK_MS) {
                    pixels[BT_LED_INDEX] = INDICATOR_SCALE_RGB(color);
                }
            } else if (flick_phase_on(k_uptime_get())) {
                pixels[BT_LED_INDEX] = INDICATOR_SCALE_RGB(color);
            }
        }
    }
#endif

#if LAYER_LED_INDEX >= 0
    {
        uint8_t layer = indicator_cache.active_layer;
        if (layer > 0 && layer <= ARRAY_SIZE(layer_colors)) {
            pixels[LAYER_LED_INDEX] = INDICATOR_SCALE_RGB(layer_colors[layer - 1]);
        }
    }
#endif
}

/* --- Tick & timer management --- */

static bool led_map_timer_running;

static void led_map_check_timer(void);

/* Last frame actually transmitted to the strip. WS2812 LEDs latch their last
 * value, so identical frames (solid effect, blink off-phases, all-off on USB)
 * can skip the ~1.5ms blocking SPI transfer that otherwise runs every tick.
 * pixels_force_update guarantees the first frame after a timer start is sent,
 * since the strip may power up with garbage after the ext power rail enables. */
static struct led_rgb pixels_last[TOTAL_LEDS];
static bool pixels_force_update = true;

#if IS_ENABLED(CONFIG_ZMK_LED_MAP_GAMMA_CORRECTION)
/* Gamma 2.2 lookup: perceptual (linear pixel values) -> WS2812 PWM duty.
 * Applied once per transmitted frame; the pixel buffer itself stays linear
 * so all render math and the frame dirty-check are unaffected. Nonzero
 * inputs are floored to 1 so dim content (low indicator caps, fade tails)
 * stays lit instead of being crushed to black. */
static const uint8_t gamma_lut[256] = {
    0,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   //
    1,   1,   1,   1,   1,   1,   1,   1,   1,   2,   2,   2,   2,   2,   2,   2,   //
    3,   3,   3,   3,   3,   4,   4,   4,   4,   5,   5,   5,   5,   6,   6,   6,   //
    6,   7,   7,   7,   8,   8,   8,   9,   9,   9,   10,  10,  11,  11,  11,  12,  //
    12,  13,  13,  13,  14,  14,  15,  15,  16,  16,  17,  17,  18,  18,  19,  19,  //
    20,  20,  21,  22,  22,  23,  23,  24,  25,  25,  26,  26,  27,  28,  28,  29,  //
    30,  30,  31,  32,  33,  33,  34,  35,  35,  36,  37,  38,  39,  39,  40,  41,  //
    42,  43,  43,  44,  45,  46,  47,  48,  49,  49,  50,  51,  52,  53,  54,  55,  //
    56,  57,  58,  59,  60,  61,  62,  63,  64,  65,  66,  67,  68,  69,  70,  71,  //
    73,  74,  75,  76,  77,  78,  79,  81,  82,  83,  84,  85,  87,  88,  89,  90,  //
    91,  93,  94,  95,  97,  98,  99,  100, 102, 103, 105, 106, 107, 109, 110, 111, //
    113, 114, 116, 117, 119, 120, 121, 123, 124, 126, 127, 129, 130, 132, 133, 135, //
    137, 138, 140, 141, 143, 145, 146, 148, 149, 151, 153, 154, 156, 158, 159, 161, //
    163, 165, 166, 168, 170, 172, 173, 175, 177, 179, 181, 182, 184, 186, 188, 190, //
    192, 194, 196, 197, 199, 201, 203, 205, 207, 209, 211, 213, 215, 217, 219, 221, //
    223, 225, 227, 229, 231, 234, 236, 238, 240, 242, 244, 246, 248, 251, 253, 255, //
};
#endif

static void led_map_update_strip(void) {
    if (pixels_force_update || memcmp(pixels, pixels_last, sizeof(pixels)) != 0) {
        pixels_force_update = false;
        memcpy(pixels_last, pixels, sizeof(pixels));
#if IS_ENABLED(CONFIG_ZMK_LED_MAP_GAMMA_CORRECTION)
        static struct led_rgb tx[TOTAL_LEDS];
        for (int i = 0; i < TOTAL_LEDS; i++) {
            tx[i].r = gamma_lut[pixels[i].r];
            tx[i].g = gamma_lut[pixels[i].g];
            tx[i].b = gamma_lut[pixels[i].b];
        }
        led_strip_update_rgb(led_strip_dev, tx, TOTAL_LEDS);
#else
        led_strip_update_rgb(led_strip_dev, pixels, TOTAL_LEDS);
#endif
    }
}

/* True when the frame only changes in response to events: no time-driven
 * per-key or underglow animation is running. Time-driven effects (breathe,
 * spectrum, swirl, waves, starry) must keep ticking, so they never pause. */
static bool led_map_frame_event_driven(void) {
#if UNDERGLOW_COUNT > 0
    struct zmk_rgb_underglow_render_state ug;
    if (zmk_rgb_underglow_get_render_state(&ug) == 0 && ug.on) {
        return false;
    }
#endif
    return !lm_state.per_key_on || led_map_effect_event_driven();
}

#if IS_ENABLED(CONFIG_ZMK_LED_MAP_DARK_PAUSE)
/* A dark frame must outlast one full blink period before pausing, so blink
 * off-phases (battery flicks, BT status) never cut the rail mid-animation. */
#define LED_MAP_DARK_PAUSE_MS MAX(1000, CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD)

static bool led_map_frame_is_dark(void) {
    for (int i = 0; i < TOTAL_LEDS; i++) {
        if (pixels[i].r | pixels[i].g | pixels[i].b) {
            return false;
        }
    }
    return true;
}

/* Dark pause: WS2812s draw quiescent current even when showing black, so
 * once an event-driven frame has stayed dark long enough, cut the rail and
 * stop the tick. Any event that may light something requests a timer
 * check, which ends the pause (see led_map_check_timer_work_handler). */
static void led_map_update_dark_pause(void) {
    if (!led_map_frame_is_dark() || !led_map_frame_event_driven() || zmk_usb_is_powered()) {
        led_map_dark_since = 0;
        return;
    }
    int64_t now = k_uptime_get();
    if (led_map_dark_since == 0) {
        led_map_dark_since = now;
    } else if (now - led_map_dark_since >= LED_MAP_DARK_PAUSE_MS) {
        led_map_dark_paused = true;
    }
}
#endif /* IS_ENABLED(CONFIG_ZMK_LED_MAP_DARK_PAUSE) */

/* True while the fade-out after going idle is still running. */
static bool idle_fade_active(void) {
    return CONFIG_ZMK_LED_MAP_IDLE_FADE_MS > 0 && led_map_idle && idle_fade_start > 0 &&
           k_uptime_get() - idle_fade_start < CONFIG_ZMK_LED_MAP_IDLE_FADE_MS;
}

/* Whole-frame brightness 0-255 for the idle fade-out and the wake fade-in.
 * Applied to the linear frame, so with gamma correction the fade is
 * perceptually even. Never dims while USB powered (LEDs stay on then). */
static uint8_t frame_dim_level(void) {
    if (zmk_usb_is_powered()) {
        return 255;
    }
    int64_t now = k_uptime_get();
    if (led_map_idle) {
        if (!idle_fade_active()) {
            return 0;
        }
        return (uint8_t)(255 - 255 * (now - idle_fade_start) / CONFIG_ZMK_LED_MAP_IDLE_FADE_MS);
    }
    if (wake_fade_start > 0) {
        int64_t el = now - wake_fade_start;
        if (el < WAKE_FADE_MS) {
            return (uint8_t)(255 * el / WAKE_FADE_MS);
        }
        wake_fade_start = 0;
    }
    return 255;
}

static void led_map_tick(struct k_work *work) {
    memset(pixels, 0, sizeof(pixels));

    render_underglow_leds();
    render_per_key_leds();
    render_setting_row();
    render_setting_keys();
    render_bt_profile_overlay();
    render_indicator_leds();
    render_sys_anim();

    if (led_map_locking && !sys_anim_active()) {
        /* Lock animation finished: stay dark until the power-off. */
        memset(pixels, 0, sizeof(pixels));
    }

    uint8_t dim = frame_dim_level();
    if (dim < 255) {
        for (int i = 0; i < TOTAL_LEDS; i++) {
            pixels[i].r = (uint8_t)((uint16_t)pixels[i].r * dim / 255);
            pixels[i].g = (uint8_t)((uint16_t)pixels[i].g * dim / 255);
            pixels[i].b = (uint8_t)((uint16_t)pixels[i].b * dim / 255);
        }
    }

    led_map_update_strip();

    /* Re-evaluate after rendering so the timer self-stops once a time-bounded
     * status (e.g. the BT cyan flash) ends and nothing else needs LEDs.
     * Already on the low-priority queue, so call directly. */
#if IS_ENABLED(CONFIG_ZMK_LED_MAP_DARK_PAUSE)
    led_map_update_dark_pause();
#endif
    led_map_check_timer();
}

K_WORK_DEFINE(led_map_tick_work, led_map_tick);

static void led_map_tick_handler(struct k_timer *timer) {
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &led_map_tick_work);
}

K_TIMER_DEFINE(led_map_timer, led_map_tick_handler, NULL);

static void led_map_stop_timer(void) {
    if (led_map_timer_running) {
        k_timer_stop(&led_map_timer);
        led_map_timer_running = false;
        memset(pixels, 0, sizeof(pixels));
        led_map_update_strip(); /* keeps pixels_last in sync */
    }
}

static void led_map_start_timer(void) {
    if (!led_map_timer_running) {
        /* Strip state is unknown after the ext power rail was off. */
        pixels_force_update = true;
        k_timer_start(&led_map_timer, K_MSEC(2), K_MSEC(50));
        led_map_timer_running = true;
    }
}

static void led_map_set_ext_power(bool on) {
#if DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic)
    /* Written unconditionally (just a register write): the ext-power driver
     * may restore its own saved state on PM resume behind our back. */
    for (size_t i = 0; i < ARRAY_SIZE(led_rail_gpios); i++) {
        gpio_pin_set_dt(&led_rail_gpios[i], on);
    }
#endif
}

/* True while the battery level display (3 flicks) is showing. */
static bool bat_display_active(void) {
    return indicator_cache.bat_requested_at > 0 &&
           k_uptime_get() - indicator_cache.bat_requested_at <
               3 * CONFIG_ZMK_LED_MAP_BAT_FLICK_PERIOD;
}

static void led_map_check_timer(void) {
    bool need_leds;

    /* Never stop the timer when USB powered */
    if (zmk_usb_is_powered()) {
        need_leds = true;
    } else if (sys_anim_active() || led_map_locking) {
        need_leds = true; /* lock/unlock animation, or dark until power-off */
    } else if (led_map_idle) {
        need_leds = idle_fade_active(); /* keep rendering while fading out */
    } else if (led_map_dark_paused) {
        need_leds = false;
    } else {
        struct zmk_rgb_underglow_render_state ug;
        /* Underglow's on-flag only matters if the board has underglow LEDs;
         * otherwise it would keep the rail powered with nothing to show. */
        bool ug_on = UNDERGLOW_COUNT > 0 && zmk_rgb_underglow_get_render_state(&ug) == 0 && ug.on;
        need_leds = lm_state.per_key_on || lm_state.indicators_on || ug_on ||
                    bt_profile_overlay_active() || bat_display_active() || denied_active() ||
                    setting_row_active() || setting_keys_active();
    }

    if (need_leds) {
        led_map_set_ext_power(true);
        led_map_start_timer();
    } else {
        led_map_stop_timer();
        led_map_set_ext_power(false);
    }
}

static void led_map_check_timer_work_handler(struct k_work *work) {
    /* Every requested check means something may have changed that needs
     * showing, so it also ends a dark pause. */
    led_map_dark_paused = false;
    led_map_dark_since = 0;
    led_map_check_timer();
}

K_WORK_DEFINE(led_map_check_timer_work, led_map_check_timer_work_handler);

/* Timer start/stop and the ext-power rail are only ever driven from the
 * low-priority workqueue (this work item and led_map_tick), so events on
 * other threads can't interleave with a stop in progress. */
static void led_map_request_timer_check(void) {
    k_work_submit_to_queue(zmk_workqueue_lowprio_work_q(), &led_map_check_timer_work);
}

/* --- Event listeners --- */

#if CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL > 0
/* Automatic low-battery warning: trigger the battery display when the state
 * of charge drops to the threshold, re-warn after each further 5% drop, and
 * re-arm once charging / back above the threshold.
 *
 * State of charge is derived from battery voltage, which sags transiently
 * under LED/radio load bursts (a BLE reconnect plus a bright reactive flash
 * can dip the reading by 10-20%). A single low reading therefore only
 * schedules a confirmation for after the next battery sample; the warning
 * flicks only if the reading is still low then. A recovery event cancels
 * the pending confirmation. */
static uint8_t bat_warned_at_soc = 0xFF; /* 0xFF = not currently warned */
static bool bat_warn_deferred;           /* confirmed while idle: show when active */
static struct k_work_delayable bat_warn_work;

static void bat_warn_work_handler(struct k_work *work) {
    uint8_t soc = zmk_battery_state_of_charge();

    if (zmk_usb_is_powered() || soc > CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL) {
        return; /* transient sag: the reading recovered */
    }
    if (led_map_idle) {
        /* LEDs are off while idle: don't consume the warning unseen; show
         * it when the keyboard becomes active again. */
        bat_warn_deferred = true;
        return;
    }
    if (bat_warned_at_soc == 0xFF || soc + 5 <= bat_warned_at_soc) {
        bat_warned_at_soc = soc;
        zmk_led_map_show_battery();
    }
}

static void led_map_handle_battery_level(uint8_t soc) {
    if (zmk_usb_is_powered() || soc > CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL) {
        bat_warned_at_soc = 0xFF;
        k_work_cancel_delayable(&bat_warn_work);
        return;
    }
    /* Confirm after the next periodic battery sample; scheduling is a no-op
     * if a confirmation is already pending. */
    k_work_schedule(&bat_warn_work, K_SECONDS(CONFIG_ZMK_BATTERY_REPORT_INTERVAL + 10));
}
#endif

#if IS_ENABLED(CONFIG_ZMK_BLE)
/* Show the BLE status feedback for `index`: the dedicated BT LED in the
 * profile's colour plus the top-row profile overlay. Used on a profile event
 * and when the output switches from USB to BLE. */
static void bt_status_feedback_start(uint8_t index) {
    indicator_cache.bt_profile_index = index;
    indicator_cache.bt_connected = zmk_ble_active_profile_is_connected();
    indicator_cache.bt_changed_at = k_uptime_get();

    /* Per-key profile overlay: (re)start the cyan "connected" window on
     * any profile event while connected — a switch, a fresh connect, or a
     * same-profile re-select (feedback replay). The blue "open" state
     * needs no bookkeeping here (queried live at render time). Anchored
     * to bt_changed_at, which also anchors the blink phase. */
    if (indicator_cache.bt_connected) {
        bt_overlay_connected_until = indicator_cache.bt_changed_at + BT_STATUS_FEEDBACK_MS;
    }
    /* The status may need to display while all other LED sources are off:
     * start the render timer if the overlay is now active. */
    led_map_request_timer_check();
}
#endif

static int led_map_event_listener(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *pos_ev = as_zmk_position_state_changed(eh);
    if (pos_ev != NULL) {
        if (pos_ev->position < PER_KEY_COUNT) {
            key_states[pos_ev->position].pressed = pos_ev->state;
            if (pos_ev->state) {
                switch (lm_state.current_effect) {
                case PER_KEY_EFFECT_REACTIVE_FADE_COOL:
                    key_states[pos_ev->position].hue = 120 + (uint16_t)(k_cycle_get_32() % 121);
                    key_states[pos_ev->position].brightness = reactive_fade_ticks();
                    break;
                case PER_KEY_EFFECT_REACTIVE_FADE_WARM:
                    key_states[pos_ev->position].hue = (uint16_t)(k_cycle_get_32() % 61);
                    key_states[pos_ev->position].brightness = reactive_fade_ticks();
                    break;
                case PER_KEY_EFFECT_REACTIVE_FADE_FULL:
                case PER_KEY_EFFECT_REACTIVE_FADE_SOLID:
                    key_states[pos_ev->position].hue = (uint16_t)(k_cycle_get_32() % HUE_MAX);
                    key_states[pos_ev->position].brightness = reactive_fade_ticks();
                    break;
                case PER_KEY_EFFECT_RIPPLE:
                    ripple_add(pos_ev->position);
                    break;
                default:
                    break;
                }
            }
        }
        led_map_request_timer_check(); /* a reactive flash may need the rail */
        return ZMK_EV_EVENT_BUBBLE;
    }

#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
    const struct zmk_hid_indicators_changed *ind_ev = as_zmk_hid_indicators_changed(eh);
    if (ind_ev != NULL) {
        indicator_cache.hid_indicators = ind_ev->indicators;
        led_map_request_timer_check();
        return ZMK_EV_EVENT_BUBBLE;
    }
#endif

#if IS_ENABLED(CONFIG_ZMK_BLE)
    const struct zmk_ble_active_profile_changed *bt_ev = as_zmk_ble_active_profile_changed(eh);
    if (bt_ev != NULL) {
        bt_status_feedback_start(bt_ev->index);
        return ZMK_EV_EVENT_BUBBLE;
    }
#endif

    const struct zmk_layer_state_changed *layer_ev = as_zmk_layer_state_changed(eh);
    if (layer_ev != NULL) {
        indicator_cache.active_layer = zmk_keymap_highest_layer_active();
        led_map_request_timer_check();
        return ZMK_EV_EVENT_BUBBLE;
    }

#if CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL > 0
    const struct zmk_battery_state_changed *bat_ev = as_zmk_battery_state_changed(eh);
    if (bat_ev != NULL) {
        led_map_handle_battery_level(bat_ev->state_of_charge);
        return ZMK_EV_EVENT_BUBBLE;
    }
#endif

    /* Output switched between USB and BLE (&out toggle, USB priority on
     * plug-in, or fallback to BLE on unplug): replay that transport's
     * connection feedback. Only transport changes count; a BLE profile switch
     * also changes the endpoint but has its own handler above. */
    const struct zmk_endpoint_changed *ep_ev = as_zmk_endpoint_changed(eh);
    if (ep_ev != NULL) {
        static enum zmk_transport last_transport = ZMK_TRANSPORT_NONE;
        enum zmk_transport transport = ep_ev->endpoint.transport;

        if (transport != last_transport) {
            if (transport == ZMK_TRANSPORT_USB) {
                indicator_cache.usb_connected_at = k_uptime_get(); /* USB sweep */
                indicator_cache.denied_at = 0; /* plugged in: no longer refused */
                indicator_cache.bt_changed_at = 0;
                led_map_request_timer_check();
            }
#if IS_ENABLED(CONFIG_ZMK_BLE)
            else if (transport == ZMK_TRANSPORT_BLE) {
                indicator_cache.usb_connected_at = 0; /* cut a running USB sweep */
                bt_status_feedback_start(ep_ev->endpoint.ble.profile_index);
            }
#endif
            last_transport = transport;
        }
        return ZMK_EV_EVENT_BUBBLE;
    }

    /* Raw USB state: the connect sweep is driven by the output switching to
     * USB (above), not by these events, which also fire on every host
     * suspend/resume. Unplugging still shows the BT status (not-connected
     * flicks if no BLE host takes over). */
    const struct zmk_usb_conn_state_changed *usb_ev = as_zmk_usb_conn_state_changed(eh);
    if (usb_ev != NULL) {
        if (usb_ev->conn_state == ZMK_USB_CONN_NONE) {
            indicator_cache.usb_connected_at = 0;
            indicator_cache.bt_changed_at = k_uptime_get();
        }
        led_map_request_timer_check();
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (as_zmk_activity_state_changed(eh)) {
        bool was_idle = led_map_idle;
        led_map_idle = (zmk_activity_get_state() != ZMK_ACTIVITY_ACTIVE);
        if (led_map_idle && !was_idle) {
            /* Fade out only if something is actually lit right now. */
            idle_fade_start = (led_map_timer_running && !led_map_dark_paused) ? k_uptime_get() : 0;
        } else if (!led_map_idle && was_idle) {
            idle_fade_start = 0;
            /* Reactive effects start from dark anyway, and fading in would
             * swallow the flash of the key press that woke the keyboard. */
            wake_fade_start = led_map_frame_event_driven() ? 0 : k_uptime_get();
        }
#if CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL > 0
        if (!led_map_idle && bat_warn_deferred) {
            bat_warn_deferred = false;
            k_work_schedule(&bat_warn_work, K_NO_WAIT); /* re-check, then show */
        }
#endif
        led_map_request_timer_check();
        return ZMK_EV_EVENT_BUBBLE;
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(led_map, led_map_event_listener);
ZMK_SUBSCRIPTION(led_map, zmk_position_state_changed);
ZMK_SUBSCRIPTION(led_map, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(led_map, zmk_activity_state_changed);

#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
ZMK_SUBSCRIPTION(led_map, zmk_hid_indicators_changed);
#endif

ZMK_SUBSCRIPTION(led_map, zmk_usb_conn_state_changed);
ZMK_SUBSCRIPTION(led_map, zmk_endpoint_changed);
#if CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL > 0
ZMK_SUBSCRIPTION(led_map, zmk_battery_state_changed);
#endif

#if IS_ENABLED(CONFIG_ZMK_BLE)
ZMK_SUBSCRIPTION(led_map, zmk_ble_active_profile_changed);
#endif

/* --- Settings persistence --- */

#if IS_ENABLED(CONFIG_SETTINGS)
static int led_map_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                                void *cb_arg) {
    const char *next;
    if (settings_name_steq(name, "state", &next) && !next) {
        if (len != sizeof(lm_state)) {
            return -EINVAL;
        }
        int rc = read_cb(cb_arg, &lm_state, sizeof(lm_state));
        return MIN(rc, 0);
    }
    return -ENOENT;
}

static int led_map_settings_commit(void) {
    led_map_request_timer_check();
    /* Apply the persisted idle timeout to the core activity subsystem. */
    zmk_activity_set_idle_timeout(
        CLAMP(lm_state.idle_timeout_ms, IDLE_TIMEOUT_MIN_MS, IDLE_TIMEOUT_MAX_MS));
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(led_map, "led_map", NULL, led_map_settings_set,
                               led_map_settings_commit, NULL);

static void led_map_save_work_handler(struct k_work *work) {
    settings_save_one("led_map/state", &lm_state, sizeof(lm_state));
}

static struct k_work_delayable led_map_save_work;
#endif

static int led_map_save_state(void) {
    /* Every setting change comes through here; it may need to be shown
     * (adjustment indicator, new effect), so end any dark pause. */
    led_map_request_timer_check();
#if IS_ENABLED(CONFIG_SETTINGS)
    int ret = k_work_reschedule(&led_map_save_work, K_MSEC(CONFIG_ZMK_SETTINGS_SAVE_DEBOUNCE));
    return MIN(ret, 0);
#else
    return 0;
#endif
}

int zmk_led_map_save_now(void) {
#if IS_ENABLED(CONFIG_SETTINGS)
    if (!k_work_delayable_is_pending(&led_map_save_work)) {
        return 0; /* nothing changed since the last save */
    }
    k_work_cancel_delayable(&led_map_save_work);
    return settings_save_one("led_map/state", &lm_state, sizeof(lm_state));
#else
    return 0;
#endif
}

/* --- Public API --- */

int zmk_led_map_on(void) {
    lm_state.per_key_on = true;
    pk_animation_step = 0;
    led_map_request_timer_check();
    return led_map_save_state();
}

int zmk_led_map_off(void) {
    lm_state.per_key_on = false;
    led_map_request_timer_check();
    return led_map_save_state();
}

int zmk_led_map_toggle(void) { return lm_state.per_key_on ? zmk_led_map_off() : zmk_led_map_on(); }

int zmk_led_map_indicators_on(void) {
    lm_state.indicators_on = true;
    led_map_request_timer_check();
    return led_map_save_state();
}

int zmk_led_map_indicators_off(void) {
    lm_state.indicators_on = false;
    led_map_request_timer_check();
    return led_map_save_state();
}

int zmk_led_map_indicators_toggle(void) {
    return lm_state.indicators_on ? zmk_led_map_indicators_off() : zmk_led_map_indicators_on();
}

int zmk_led_map_select_effect(int effect) {
    if (effect < 0 || effect >= PER_KEY_EFFECT_NUMBER) {
        return -EINVAL;
    }
    lm_state.current_effect = effect;
    pk_animation_step = 0;
    memset(key_states, 0, sizeof(key_states));
    memset(ripples, 0, sizeof(ripples));
    return led_map_save_state();
}

int zmk_led_map_cycle_effect(int direction) {
    int num_groups = ARRAY_SIZE(effect_main_groups);
    int cur_group = effect_main_index(lm_state.current_effect);
    int next_group = (cur_group + num_groups + direction) % num_groups;

    return zmk_led_map_select_effect(effect_main_groups[next_group]);
}

int zmk_led_map_cycle_sub_effect(int direction) {
    const uint8_t *group;
    int idx;
    int group_len = effect_sub_group(lm_state.current_effect, &group, &idx);

    if (group_len == 0) {
        /* starry, ripple: no sub-effects, so just blink their colours */
        setting_row_show(SETTING_ROW_SUB_EFFECT, true);
        led_map_request_timer_check();
        return 0;
    }
    idx = (idx + group_len + direction) % group_len;
    setting_row_show(SETTING_ROW_SUB_EFFECT, false);
    return zmk_led_map_select_effect(group[idx]);
}

/* Idle timeout feedback on the caps LED: a red (0) to purple (100) gauge. */
static void led_map_show_adjust(uint8_t level) {
    indicator_cache.adjust_at = k_uptime_get();
    indicator_cache.adjust_hue = (uint16_t)((uint32_t)level * 280 / 100);
}

int zmk_led_map_change_hue(int direction) {
    int h = (int)lm_state.color.h + HUE_MAX + (direction * CONFIG_ZMK_RGB_UNDERGLOW_HUE_STEP);
    lm_state.color.h = h % HUE_MAX;
    setting_row_show(SETTING_ROW_HUE, false); /* hue wraps: no limit */
    return led_map_save_state();
}

int zmk_led_map_change_sat(int direction) {
    int s = (int)lm_state.color.s + (direction * CONFIG_ZMK_RGB_UNDERGLOW_SAT_STEP);
    setting_row_show(SETTING_ROW_SAT, s < 0 || s > SAT_MAX);
    lm_state.color.s = CLAMP(s, 0, SAT_MAX);
    return led_map_save_state();
}

int zmk_led_map_change_brt(int direction) {
    int brt_min = color_brt_min();
    int b = (int)lm_state.color.b + (direction * CONFIG_ZMK_RGB_UNDERGLOW_BRT_STEP);
    setting_row_show(SETTING_ROW_BRT, b < brt_min || b > BRT_MAX);
    lm_state.color.b = CLAMP(b, brt_min, BRT_MAX);
    return led_map_save_state();
}

int zmk_led_map_change_spd(int direction) {
    int spd = (int)lm_state.animation_speed + direction;
    bool at_limit = spd < 1 || spd > SPEED_MAX;
    setting_row_show(SETTING_ROW_SPD, at_limit);
    if (at_limit) {
        led_map_request_timer_check();
        return 0; /* unchanged: nothing to save */
    }
    lm_state.animation_speed = spd;
    return led_map_save_state();
}

int zmk_led_map_change_idle_timeout(int direction) {
    int32_t t = (int32_t)lm_state.idle_timeout_ms + (direction * IDLE_TIMEOUT_STEP_MS);
    t = CLAMP(t, IDLE_TIMEOUT_MIN_MS, IDLE_TIMEOUT_MAX_MS);
    lm_state.idle_timeout_ms = (uint32_t)t;
    zmk_activity_set_idle_timeout(lm_state.idle_timeout_ms);

    /* Map current level to 0-100 for the red->purple adjustment indicator. */
    uint8_t level =
        (uint8_t)((t - IDLE_TIMEOUT_MIN_MS) * 100 / (IDLE_TIMEOUT_MAX_MS - IDLE_TIMEOUT_MIN_MS));
    led_map_show_adjust(level);
    return led_map_save_state();
}

int zmk_led_map_play_lock_animation(void) {
    led_map_locking = true;
    sys_anim_begin(SYS_ANIM_LOCK);
    led_map_request_timer_check();
    return LOCK_ANIM_MS;
}

int zmk_led_map_show_denied(void) {
    indicator_cache.denied_at = k_uptime_get();
    led_map_request_timer_check();
    return 0;
}

int zmk_led_map_show_profile_selected(void) {
    if (zmk_endpoint_get_selected().transport != ZMK_TRANSPORT_USB) {
        return 0; /* on BLE the profile event shows the status */
    }
    indicator_cache.denied_at = 0;
    indicator_cache.bt_on_wire_at = k_uptime_get();
    led_map_request_timer_check();
    return 0;
}

int zmk_led_map_show_setting_keys(uint64_t keys) {
    setting_keys = keys;
    setting_keys_at = k_uptime_get();
    led_map_request_timer_check();
    return 0;
}

int zmk_led_map_show_battery(void) {
    indicator_cache.bat_requested_at = k_uptime_get();
    led_map_request_timer_check();
    return 0;
}

/* --- Initialization --- */

static int led_map_init(void) {
    led_strip_dev = DEVICE_DT_GET(LED_STRIP_NODE);
    if (!device_is_ready(led_strip_dev)) {
        LOG_ERR("LED strip device not ready");
        return -ENODEV;
    }

    lm_state = (struct led_map_state){
        .color =
            {
                .h = CONFIG_ZMK_LED_MAP_HUE_START,
                .s = CONFIG_ZMK_LED_MAP_SAT_START,
                .b = CONFIG_ZMK_LED_MAP_BRT_START,
            },
        .current_effect = CONFIG_ZMK_LED_MAP_EFF_START,
        .animation_speed = CONFIG_ZMK_LED_MAP_SPD_START,
        .per_key_on = IS_ENABLED(CONFIG_ZMK_LED_MAP_ON_START),
        .indicators_on = IS_ENABLED(CONFIG_ZMK_LED_MAP_INDICATORS_ON_START),
        .idle_timeout_ms = CONFIG_ZMK_IDLE_TIMEOUT,
    };

    pk_animation_step = 0;
    memset(pixels, 0, sizeof(pixels));
    memset(key_states, 0, sizeof(key_states));

    board_geometry_init();

    /* Initialize indicator cache */
    indicator_cache.active_layer = zmk_keymap_highest_layer_active();

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_LOCK_MODE)
    /* The lock check runs earlier in boot; greet a successful unlock. */
    if (zmk_lock_mode_unlocked_this_boot()) {
        sys_anim_begin(SYS_ANIM_UNLOCK);
    }
#endif

#if IS_ENABLED(CONFIG_ZMK_BLE)
    /* Note: this runs before settings_load() restores bonds, so these reads
     * see pre-restore state; the overlay avoids the problem by querying live
     * BLE state at render time. */
    indicator_cache.bt_profile_index = zmk_ble_active_profile_index();
    indicator_cache.bt_connected = zmk_ble_active_profile_is_connected();
    indicator_cache.bt_changed_at = k_uptime_get();
#endif

#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
    indicator_cache.hid_indicators = zmk_hid_indicators_get_current_profile();
#endif

#if IS_ENABLED(CONFIG_SETTINGS)
    k_work_init_delayable(&led_map_save_work, led_map_save_work_handler);
#endif

#if CONFIG_ZMK_LED_MAP_LOW_BAT_WARN_LEVEL > 0
    k_work_init_delayable(&bat_warn_work, bat_warn_work_handler);
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(zmk_ext_power_generic)
    for (size_t i = 0; i < ARRAY_SIZE(led_rail_gpios); i++) {
        if (!gpio_is_ready_dt(&led_rail_gpios[i])) {
            LOG_ERR("LED rail GPIO not ready");
            return -ENODEV;
        }
    }
#endif

    /* Enable ext_power and start timer with defaults;
     * settings commit handler will re-check after saved state loads */
    led_map_set_ext_power(true);
    led_map_start_timer();

    /* Apply the default idle timeout; when CONFIG_SETTINGS is enabled the
     * commit handler overrides this with the persisted value after load. */
    zmk_activity_set_idle_timeout(lm_state.idle_timeout_ms);

    LOG_INF("LED map initialized: %d underglow, %d per-key, %d total LEDs", UNDERGLOW_COUNT,
            PER_KEY_COUNT, TOTAL_LEDS);

    return 0;
}

SYS_INIT(led_map_init, APPLICATION, 99);
