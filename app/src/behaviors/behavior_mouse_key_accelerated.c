/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_mouse_key_accelerated

#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <drivers/behavior.h>
#include <dt-bindings/zmk/mouse-key-accelerated.h>
#include <zmk/behavior.h>

struct mouse_key_profile {
    uint32_t delay;
    uint32_t interval;
    uint32_t delta;
    uint32_t max_speed;
    uint32_t time_to_max;
};

struct behavior_mouse_key_accelerated_config {
    struct mouse_key_profile profiles[2];
};

struct mouse_key_channel {
    struct k_work_delayable work;
    const struct device *dev;
    uint16_t held[4];
    int64_t ramp_start;
    int64_t next_report;
    bool active;
    bool wheel;
};

struct behavior_mouse_key_accelerated_data {
    struct k_mutex lock;
    struct mouse_key_channel channels[2];
    uint16_t selectors[3];
};

static int direction(uint16_t positive, uint16_t negative) {
    return (positive > 0) - (negative > 0);
}

static bool channel_active(const struct mouse_key_channel *channel) {
    return direction(channel->held[3], channel->held[2]) ||
           direction(channel->held[1], channel->held[0]);
}

static uint32_t step_size(const struct mouse_key_profile *profile,
                          const struct behavior_mouse_key_accelerated_data *data,
                          const struct mouse_key_channel *channel) {
    uint32_t maximum = profile->delta * profile->max_speed;
    for (int i = 2; i >= 0; i--) {
        if (data->selectors[i]) {
            return MAX(1, maximum / (4 >> i));
        }
    }

    if (!profile->time_to_max) {
        return maximum;
    }

    int64_t elapsed = CLAMP(k_uptime_get() - channel->ramp_start, 0, profile->time_to_max);
    return MAX(profile->delta, (uint64_t)maximum * elapsed / profile->time_to_max);
}

static void tick_work_cb(struct k_work *work) {
    struct mouse_key_channel *channel =
        CONTAINER_OF(k_work_delayable_from_work(work), struct mouse_key_channel, work);
    const struct device *dev = channel->dev;
    struct behavior_mouse_key_accelerated_data *data = dev->data;
    const struct behavior_mouse_key_accelerated_config *config = dev->config;
    const struct mouse_key_profile *profile = &config->profiles[channel->wheel];

    k_mutex_lock(&data->lock, K_FOREVER);
    if (!channel->active) {
        k_mutex_unlock(&data->lock);
        return;
    }

    int64_t now = k_uptime_get();
    if (now < channel->next_report) {
        k_work_reschedule(&channel->work, K_TIMEOUT_ABS_MS(channel->next_report));
        k_mutex_unlock(&data->lock);
        return;
    }

    int x = direction(channel->held[3], channel->held[2]);
    int y = direction(channel->held[1], channel->held[0]);
    int step = step_size(profile, data, channel);
    if (x && y) {
        step = MAX(1, step * 7071 / 10000);
    }

    if (x) {
        input_report_rel(dev, channel->wheel ? INPUT_REL_HWHEEL : INPUT_REL_X, x * step, !y,
                         K_NO_WAIT);
    }
    if (y) {
        input_report_rel(dev, channel->wheel ? INPUT_REL_WHEEL : INPUT_REL_Y,
                         (channel->wheel ? -y : y) * step, true, K_NO_WAIT);
    }

    // Keep the cadence tied to deadlines, rather than accumulating timer rounding.
    // Skip missed reports instead of sending a burst after a delayed callback.
    now = k_uptime_get();
    channel->next_report +=
        ((now - channel->next_report) / profile->interval + 1) * profile->interval;
    k_work_schedule(&channel->work, K_TIMEOUT_ABS_MS(channel->next_report));
    k_mutex_unlock(&data->lock);
}

static int update_binding(struct zmk_behavior_binding *binding, bool pressed) {
    if (binding->param1 > MK_ACCEL_2) {
        return -EINVAL;
    }

    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    struct behavior_mouse_key_accelerated_data *data = dev->data;
    const struct behavior_mouse_key_accelerated_config *config = dev->config;
    uint32_t command = binding->param1;

    k_mutex_lock(&data->lock, K_FOREVER);
    uint16_t *held = command >= MK_ACCEL_0 ? &data->selectors[command - MK_ACCEL_0]
                                           : &data->channels[command / 4].held[command % 4];
    if (pressed && *held == UINT16_MAX) {
        k_mutex_unlock(&data->lock);
        return -EOVERFLOW;
    }
    if (!pressed && !*held) {
        k_mutex_unlock(&data->lock);
        return -EINVAL;
    }
    *held += pressed ? 1 : -1;

    if (command < MK_ACCEL_0) {
        struct mouse_key_channel *channel = &data->channels[command / 4];
        const struct mouse_key_profile *profile = &config->profiles[command / 4];
        bool active = channel_active(channel);
        if (active && !channel->active) {
            channel->ramp_start = k_uptime_get() + profile->delay;
            channel->next_report = channel->ramp_start;
            k_work_reschedule(&channel->work, K_TIMEOUT_ABS_MS(channel->next_report));
        } else if (!active && channel->active) {
            k_work_cancel_delayable(&channel->work);
        }
        channel->active = active;
    }
    k_mutex_unlock(&data->lock);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_binding_pressed(struct zmk_behavior_binding *binding,
                              struct zmk_behavior_binding_event event) {
    return update_binding(binding, true);
}

static int on_binding_released(struct zmk_behavior_binding *binding,
                               struct zmk_behavior_binding_event event) {
    return update_binding(binding, false);
}

static int behavior_mouse_key_accelerated_init(const struct device *dev) {
    struct behavior_mouse_key_accelerated_data *data = dev->data;
    k_mutex_init(&data->lock);
    for (int i = 0; i < ARRAY_SIZE(data->channels); i++) {
        data->channels[i].dev = dev;
        data->channels[i].wheel = i == 1;
        k_work_init_delayable(&data->channels[i].work, tick_work_cb);
    }
    return 0;
}

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
#define COMMAND_METADATA(command, name)                                                            \
    {.display_name = name, .type = BEHAVIOR_PARAMETER_VALUE_TYPE_VALUE, .value = command}

static const struct behavior_parameter_value_metadata command_values[] = {
    COMMAND_METADATA(MK_MOVE_UP, "Move up"),
    COMMAND_METADATA(MK_MOVE_DOWN, "Move down"),
    COMMAND_METADATA(MK_MOVE_LEFT, "Move left"),
    COMMAND_METADATA(MK_MOVE_RIGHT, "Move right"),
    COMMAND_METADATA(MK_WHEEL_UP, "Scroll up"),
    COMMAND_METADATA(MK_WHEEL_DOWN, "Scroll down"),
    COMMAND_METADATA(MK_WHEEL_LEFT, "Scroll left"),
    COMMAND_METADATA(MK_WHEEL_RIGHT, "Scroll right"),
    COMMAND_METADATA(MK_ACCEL_0, "Quarter speed"),
    COMMAND_METADATA(MK_ACCEL_1, "Half speed"),
    COMMAND_METADATA(MK_ACCEL_2, "Maximum speed"),
};

static const struct behavior_parameter_metadata_set metadata_sets[] = {{
    .param1_values = command_values,
    .param1_values_len = ARRAY_SIZE(command_values),
}};

static const struct behavior_parameter_metadata metadata = {
    .sets = metadata_sets,
    .sets_len = ARRAY_SIZE(metadata_sets),
};
#endif

static const struct behavior_driver_api behavior_mouse_key_accelerated_driver_api = {
    .binding_pressed = on_binding_pressed,
    .binding_released = on_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .parameter_metadata = &metadata,
#endif
};

#define PROFILE(n, prefix)                                                                         \
    {                                                                                              \
        .delay = DT_INST_PROP(n, prefix##delay),                                                   \
        .interval = DT_INST_PROP(n, prefix##interval),                                             \
        .delta = DT_INST_PROP(n, prefix##delta),                                                   \
        .max_speed = DT_INST_PROP(n, prefix##max_speed),                                           \
        .time_to_max = DT_INST_PROP(n, prefix##time_to_max),                                       \
    }

#define VALIDATE_PROFILE(n, prefix, delta, limit)                                                  \
    BUILD_ASSERT(DT_INST_PROP(n, prefix##delay) >= 0, "Mouse key delay must be nonnegative");      \
    BUILD_ASSERT(DT_INST_PROP(n, prefix##interval) > 0, "Mouse key interval must be positive");    \
    BUILD_ASSERT(DT_INST_PROP(n, prefix##time_to_max) >= 0, "Mouse key ramp must be nonnegative"); \
    BUILD_ASSERT(DT_INST_PROP(n, delta) > 0 && DT_INST_PROP(n, delta) <= limit,                    \
                 "Mouse key delta exceeds report range");                                          \
    BUILD_ASSERT(DT_INST_PROP(n, prefix##max_speed) > 0 &&                                         \
                     DT_INST_PROP(n, prefix##max_speed) <= limit / DT_INST_PROP(n, delta),         \
                 "Mouse key maximum step exceeds report range");

#define MKA_INST(n)                                                                                \
    VALIDATE_PROFILE(n, mousekey_, mousekey_move_delta, INT16_MAX)                                 \
    VALIDATE_PROFILE(n, mousekey_wheel_, mousekey_wheel_delta, INT8_MAX)                           \
    static struct behavior_mouse_key_accelerated_data data_##n;                                    \
    static const struct behavior_mouse_key_accelerated_config config_##n = {                       \
        .profiles =                                                                                \
            {                                                                                      \
                {.delay = DT_INST_PROP(n, mousekey_delay),                                         \
                 .interval = DT_INST_PROP(n, mousekey_interval),                                   \
                 .delta = DT_INST_PROP(n, mousekey_move_delta),                                    \
                 .max_speed = DT_INST_PROP(n, mousekey_max_speed),                                 \
                 .time_to_max = DT_INST_PROP(n, mousekey_time_to_max)},                            \
                PROFILE(n, mousekey_wheel_),                                                       \
            },                                                                                     \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, behavior_mouse_key_accelerated_init, NULL, &data_##n, &config_##n,  \
                            POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                      \
                            &behavior_mouse_key_accelerated_driver_api);

DT_INST_FOREACH_STATUS_OKAY(MKA_INST)
