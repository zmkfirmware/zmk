/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_led_map

#include <string.h>
#include <zephyr/device.h>
#include <drivers/behavior.h>
#include <zephyr/logging/log.h>

#include <dt-bindings/zmk/hid_usage.h>
#include <dt-bindings/zmk/hid_usage_pages.h>
#include <dt-bindings/zmk/led_map.h>
#include <zmk/behavior.h>
#include <zmk/led_map.h>
#include <zmk/keymap.h>
#include <zmk/matrix.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static const struct behavior_parameter_value_metadata no_arg_values[] = {
    {
        .display_name = "Toggle On/Off",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_TOG_CMD,
    },
    {
        .display_name = "Turn On",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_ON_CMD,
    },
    {
        .display_name = "Turn Off",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_OFF_CMD,
    },
    {
        .display_name = "Next Effect",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_EFF_CMD,
    },
    {
        .display_name = "Previous Effect",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_EFR_CMD,
    },
    {
        .display_name = "Hue Up",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_HUI_CMD,
    },
    {
        .display_name = "Hue Down",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_HUD_CMD,
    },
    {
        .display_name = "Saturation Up",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_SAI_CMD,
    },
    {
        .display_name = "Saturation Down",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_SAD_CMD,
    },
    {
        .display_name = "Brightness Up",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_BRI_CMD,
    },
    {
        .display_name = "Brightness Down",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_BRD_CMD,
    },
    {
        .display_name = "Speed Up",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_SPI_CMD,
    },
    {
        .display_name = "Speed Down",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_SPD_CMD,
    },
    {
        .display_name = "Toggle Indicators",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_IND_TOG_CMD,
    },
    {
        .display_name = "Indicators On",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_IND_ON_CMD,
    },
    {
        .display_name = "Indicators Off",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_IND_OFF_CMD,
    },
    {
        .display_name = "Show Battery",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_BAT_CMD,
    },
    {
        .display_name = "Next Sub Effect",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_SUB_EFF_CMD,
    },
    {
        .display_name = "Previous Sub Effect",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_SUB_EFR_CMD,
    },
    {
        .display_name = "Idle Timeout Up",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_IDLE_UP_CMD,
    },
    {
        .display_name = "Idle Timeout Down",
        .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE,
        .value = LED_MAP_IDLE_DN_CMD,
    },
};

static const struct behavior_parameter_metadata_set no_args_set = {
    .param1_values = no_arg_values,
    .param1_values_len = ARRAY_SIZE(no_arg_values),
};

static const struct behavior_parameter_metadata_set sets[] = {
    no_args_set,
};

static const struct behavior_parameter_metadata metadata = {
    .sets_len = ARRAY_SIZE(sets),
    .sets = sets,
};

#endif /* IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA) */

/* Letters that name the setting a command changes (NULL if it has no label). */
static const char *setting_label(uint32_t cmd) {
    switch (cmd) {
    case LED_MAP_HUI_CMD:
    case LED_MAP_HUD_CMD:
        return "HU"; /* hue */
    case LED_MAP_SAI_CMD:
    case LED_MAP_SAD_CMD:
        return "SA"; /* saturation */
    case LED_MAP_SPI_CMD:
    case LED_MAP_SPD_CMD:
        return "SP"; /* speed */
    case LED_MAP_BRI_CMD:
    case LED_MAP_BRD_CMD:
        return "BR"; /* brightness */
    case LED_MAP_EFF_CMD:
    case LED_MAP_EFR_CMD:
        return "EF"; /* effect */
    case LED_MAP_SUB_EFF_CMD:
    case LED_MAP_SUB_EFR_CMD:
        return "SEF"; /* sub-effect */
    case LED_MAP_IDLE_UP_CMD:
    case LED_MAP_IDLE_DN_CMD:
        return "ID"; /* idle timeout */
    default:
        return NULL;
    }
}

/* Spell the setting being changed on the keyboard: light the keys that type
 * its label's letters on the base layer. */
static void show_setting_label(uint32_t cmd) {
#if !IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    const char *label = setting_label(cmd);
    if (label == NULL) {
        return;
    }

    uint64_t keys = 0;
    zmk_keymap_layer_id_t base = zmk_keymap_layer_index_to_id(0);
    for (int i = 0; i < MIN(ZMK_KEYMAP_LEN, 64); i++) {
        const struct zmk_behavior_binding *b = zmk_keymap_get_layer_binding_at_idx(base, i);
        if (b == NULL || b->behavior_dev == NULL ||
            strcmp(b->behavior_dev, DEVICE_DT_NAME(DT_INST(0, zmk_behavior_key_press))) != 0) {
            continue;
        }
        for (const char *c = label; *c != '\0'; c++) {
            if (b->param1 ==
                ZMK_HID_USAGE(HID_USAGE_KEY, (HID_USAGE_KEY_KEYBOARD_A + (*c - 'A')))) {
                keys |= BIT64(i);
            }
        }
    }
    zmk_led_map_show_setting_keys(keys);
#endif
}

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    show_setting_label(binding->param1);

    switch (binding->param1) {
    case LED_MAP_TOG_CMD:
        return zmk_led_map_toggle();
    case LED_MAP_ON_CMD:
        return zmk_led_map_on();
    case LED_MAP_OFF_CMD:
        return zmk_led_map_off();
    case LED_MAP_EFF_CMD:
        return zmk_led_map_cycle_effect(1);
    case LED_MAP_EFR_CMD:
        return zmk_led_map_cycle_effect(-1);
    case LED_MAP_EFS_CMD:
        return zmk_led_map_select_effect(binding->param2);
    case LED_MAP_HUI_CMD:
        return zmk_led_map_change_hue(1);
    case LED_MAP_HUD_CMD:
        return zmk_led_map_change_hue(-1);
    case LED_MAP_SAI_CMD:
        return zmk_led_map_change_sat(1);
    case LED_MAP_SAD_CMD:
        return zmk_led_map_change_sat(-1);
    case LED_MAP_BRI_CMD:
        return zmk_led_map_change_brt(1);
    case LED_MAP_BRD_CMD:
        return zmk_led_map_change_brt(-1);
    case LED_MAP_SPI_CMD:
        return zmk_led_map_change_spd(1);
    case LED_MAP_SPD_CMD:
        return zmk_led_map_change_spd(-1);
    case LED_MAP_IND_TOG_CMD:
        return zmk_led_map_indicators_toggle();
    case LED_MAP_IND_ON_CMD:
        return zmk_led_map_indicators_on();
    case LED_MAP_IND_OFF_CMD:
        return zmk_led_map_indicators_off();
    case LED_MAP_BAT_CMD:
        return zmk_led_map_show_battery();
    case LED_MAP_SUB_EFF_CMD:
        return zmk_led_map_cycle_sub_effect(1);
    case LED_MAP_SUB_EFR_CMD:
        return zmk_led_map_cycle_sub_effect(-1);
    case LED_MAP_IDLE_UP_CMD:
        return zmk_led_map_change_idle_timeout(1);
    case LED_MAP_IDLE_DN_CMD:
        return zmk_led_map_change_idle_timeout(-1);
    }

    return -ENOTSUP;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_led_map_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
    .locality = BEHAVIOR_LOCALITY_GLOBAL,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &metadata,
#endif
};

BEHAVIOR_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
                        &behavior_led_map_driver_api);

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
