/*
 * Copyright (c) 2020 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#ifdef CONFIG_ZMK_BATTERY_REPORTING_USB_SEPARATE_INTERFACES
#define SUPPRESS_BATTERY_HID_REPORT
#endif

#include <stdio.h>

#include <zephyr/device.h>
#include <zephyr/init.h>

#include <zephyr/usb/usb_device.h>
#include <zephyr/usb/class/usb_hid.h>

#include <zmk/usb.h>
#include <zmk/hid.h>
#include <zmk/keymap.h>

#if IS_ENABLED(CONFIG_ZMK_POINTING_SMOOTH_SCROLLING)
#include <zmk/pointing/resolution_multipliers.h>
#endif // IS_ENABLED(CONFIG_ZMK_POINTING_SMOOTH_SCROLLING)

#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
#include <zmk/hid_indicators.h>
#endif // IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)

#include <zmk/event_manager.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

static const struct device *hid_dev;

static K_SEM_DEFINE(hid_sem, 1, 1);

static void in_ready_cb(const struct device *dev) { k_sem_give(&hid_sem); }

#define HID_GET_REPORT_TYPE_MASK 0xff00
#define HID_GET_REPORT_ID_MASK 0x00ff

#define HID_REPORT_TYPE_INPUT 0x100
#define HID_REPORT_TYPE_OUTPUT 0x200
#define HID_REPORT_TYPE_FEATURE 0x300

#if IS_ENABLED(CONFIG_ZMK_USB_BOOT)
static uint8_t hid_protocol = HID_PROTOCOL_REPORT;

static void set_proto_cb(const struct device *dev, uint8_t protocol) { hid_protocol = protocol; }

void zmk_usb_hid_set_protocol(uint8_t protocol) { hid_protocol = protocol; }
#endif /* IS_ENABLED(CONFIG_ZMK_USB_BOOT) */

static uint8_t *get_keyboard_report(size_t *len) {
#if IS_ENABLED(CONFIG_ZMK_USB_BOOT)
    if (hid_protocol != HID_PROTOCOL_REPORT) {
        zmk_hid_boot_report_t *boot_report = zmk_hid_get_boot_report();
        *len = sizeof(*boot_report);
        return (uint8_t *)boot_report;
    }
#endif
    struct zmk_hid_keyboard_report *report = zmk_hid_get_keyboard_report();
    *len = sizeof(*report);
    return (uint8_t *)report;
}

static int get_report_cb(const struct device *dev, struct usb_setup_packet *setup, int32_t *len,
                         uint8_t **data) {
    switch (setup->wValue & HID_GET_REPORT_TYPE_MASK) {
    case HID_REPORT_TYPE_FEATURE:
        switch (setup->wValue & HID_GET_REPORT_ID_MASK) {
#if IS_ENABLED(CONFIG_ZMK_POINTING_SMOOTH_SCROLLING)
        case ZMK_HID_REPORT_ID_MOUSE:
            static struct zmk_hid_mouse_resolution_feature_report res_feature_report;

            struct zmk_endpoint_instance endpoint = {
                .transport = ZMK_TRANSPORT_USB,
            };

            *len = sizeof(struct zmk_hid_mouse_resolution_feature_report);
            struct zmk_pointing_resolution_multipliers mult =
                zmk_pointing_resolution_multipliers_get_profile(endpoint);

            res_feature_report.body.wheel_res = mult.wheel;
            res_feature_report.body.hwheel_res = mult.hor_wheel;
            *data = (uint8_t *)&res_feature_report;
            break;
#endif // IS_ENABLED(CONFIG_ZMK_POINTING_SMOOTH_SCROLLING)
        default:
            return -ENOTSUP;
        }
        break;
    case HID_REPORT_TYPE_INPUT: {
        uint8_t report_id = setup->wValue & HID_GET_REPORT_ID_MASK;
        switch (report_id) {
        case ZMK_HID_REPORT_ID_KEYBOARD: {
            size_t size;
            *data = get_keyboard_report(&size);
            *len = (int32_t)size;
            break;
        }
        case ZMK_HID_REPORT_ID_CONSUMER: {
            struct zmk_hid_consumer_report *report = zmk_hid_get_consumer_report();
            *data = (uint8_t *)report;
            *len = sizeof(*report);
            break;
        }
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING_USB)
        case ZMK_HID_REPORT_ID_BATTERY: {
            struct zmk_hid_battery_report *report = zmk_hid_get_battery_report(0);
            *data = (uint8_t *)report;
            *len = sizeof(*report);
            break;
        }
#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING_USB)
        default:
#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING_USB)
            if (report_id >= ZMK_HID_REPORT_ID_BATTERY_BASE &&
                report_id < ZMK_HID_REPORT_ID_BATTERY_BASE + ZMK_HID_MAX_BATTERIES) {
                uint8_t battery_index = report_id - ZMK_HID_REPORT_ID_BATTERY_BASE;
                struct zmk_hid_battery_report *report = zmk_hid_get_battery_report(battery_index);
                if (report == NULL) {
                    return -EINVAL;
                }
                *data = (uint8_t *)report;
                *len = sizeof(*report);
                break;
            }
#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING_USB)
            LOG_ERR("Invalid report ID %d requested", setup->wValue & HID_GET_REPORT_ID_MASK);
            return -EINVAL;
        }
        break;
    }
    default:
        /*
         * 7.2.1 of the HID v1.11 spec is unclear about handling requests for reports that do not
         * exist For requested reports that aren't input reports, return -ENOTSUP like the Zephyr
         * subsys does
         */
        LOG_ERR("Unsupported report type %d requested", (setup->wValue & HID_GET_REPORT_TYPE_MASK)
                                                            << 8);
        return -ENOTSUP;
    }

    return 0;
}

static int set_report_cb(const struct device *dev, struct usb_setup_packet *setup, int32_t *len,
                         uint8_t **data) {
    switch (setup->wValue & HID_GET_REPORT_TYPE_MASK) {
    case HID_REPORT_TYPE_FEATURE:
        switch (setup->wValue & HID_GET_REPORT_ID_MASK) {
#if IS_ENABLED(CONFIG_ZMK_POINTING_SMOOTH_SCROLLING)
        case ZMK_HID_REPORT_ID_MOUSE:
            if (*len != sizeof(struct zmk_hid_mouse_resolution_feature_report)) {
                return -EINVAL;
            }

            struct zmk_hid_mouse_resolution_feature_report *report =
                (struct zmk_hid_mouse_resolution_feature_report *)*data;
            struct zmk_endpoint_instance endpoint = {
                .transport = ZMK_TRANSPORT_USB,
            };

            zmk_pointing_resolution_multipliers_process_report(&report->body, endpoint);

            break;
#endif // IS_ENABLED(CONFIG_ZMK_POINTING_SMOOTH_SCROLLING)
        default:
            return -ENOTSUP;
        }
        break;

    case HID_REPORT_TYPE_OUTPUT:
        switch (setup->wValue & HID_GET_REPORT_ID_MASK) {
#if IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
        case ZMK_HID_REPORT_ID_LEDS:
            if (*len != sizeof(struct zmk_hid_led_report)) {
                LOG_ERR("LED set report is malformed: length=%d", *len);
                return -EINVAL;
            } else {
                struct zmk_hid_led_report *report = (struct zmk_hid_led_report *)*data;
                struct zmk_endpoint_instance endpoint = {
                    .transport = ZMK_TRANSPORT_USB,
                };
                zmk_hid_indicators_process_report(&report->body, endpoint);
            }
            break;
#endif // IS_ENABLED(CONFIG_ZMK_HID_INDICATORS)
        default:
            LOG_ERR("Invalid report ID %d requested", setup->wValue & HID_GET_REPORT_ID_MASK);
            return -EINVAL;
        }
        break;
    default:
        LOG_ERR("Unsupported report type %d requested",
                (setup->wValue & HID_GET_REPORT_TYPE_MASK) >> 8);
        return -ENOTSUP;
    }

    return 0;
}

static const struct hid_ops ops = {
#if IS_ENABLED(CONFIG_ZMK_USB_BOOT)
    .protocol_change = set_proto_cb,
#endif
    .int_in_ready = in_ready_cb,
    .get_report = get_report_cb,
    .set_report = set_report_cb,
};

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING_USB_SEPARATE_INTERFACES)

struct batt_iface {
    const uint8_t *desc;
    size_t desc_len;
    uint8_t battery_index;
    const struct device *dev;
    struct k_sem sem;
};

#if DT_HAS_CHOSEN(zmk_battery_proxy)

#define BATT_IFACE_INPUT_MARKER                                                                    \
    HID_USAGE_PAGE(HID_USAGE_GEN_DESKTOP), HID_USAGE(0x00),                                        \
        HID_COLLECTION(HID_COLLECTION_PHYSICAL), HID_END_COLLECTION,

#define BATT_IFACE_DESC_NAME(node_id) UTIL_CAT(batt_iface_desc_, DT_NODE_CHILD_IDX(node_id))

#define BATT_IFACE_DESC(node_id)                                                                   \
    COND_CODE_0(                                                                                   \
        DT_PROP(node_id, hidden),                                                                  \
        (static const uint8_t BATT_IFACE_DESC_NAME(node_id)[] = {ZMK_HID_BATTERY_REPORT_DESC_WITH( \
             DT_NODE_CHILD_IDX(node_id), BATT_IFACE_INPUT_MARKER)};),                              \
        ())

DT_FOREACH_CHILD(DT_CHOSEN(zmk_battery_proxy), BATT_IFACE_DESC)

#define BATT_IFACE_ENTRY(node_id)                                                                  \
    COND_CODE_0(DT_PROP(node_id, hidden),                                                          \
                (                                                                                  \
                    {                                                                              \
                        .desc = BATT_IFACE_DESC_NAME(node_id),                                     \
                        .desc_len = sizeof(BATT_IFACE_DESC_NAME(node_id)),                         \
                        .battery_index = DT_NODE_CHILD_IDX(node_id),                               \
                    }, ),                                                                          \
                ())

static struct batt_iface batt_ifaces[] = {
    DT_FOREACH_CHILD(DT_CHOSEN(zmk_battery_proxy), BATT_IFACE_ENTRY)};

#else

static const uint8_t batt_iface_desc_0[] = {
    ZMK_HID_BATTERY_REPORT_DESC_WITH(0, BATT_IFACE_INPUT_MARKER)};

static struct batt_iface batt_ifaces[] = {
    {.desc = batt_iface_desc_0, .desc_len = sizeof(batt_iface_desc_0), .battery_index = 0}};

#endif

BUILD_ASSERT(CONFIG_USB_HID_DEVICE_COUNT >= 1 + ARRAY_SIZE(batt_ifaces),
             "USB_HID_DEVICE_COUNT must be one more than the number of reported batteries");

static struct batt_iface *batt_iface_by_dev(const struct device *dev) {
    for (size_t i = 0; i < ARRAY_SIZE(batt_ifaces); i++) {
        if (batt_ifaces[i].dev == dev) {
            return &batt_ifaces[i];
        }
    }
    return NULL;
}

static struct batt_iface *batt_iface_by_battery(uint8_t battery_index) {
    for (size_t i = 0; i < ARRAY_SIZE(batt_ifaces); i++) {
        if (batt_ifaces[i].battery_index == battery_index) {
            return &batt_ifaces[i];
        }
    }
    return NULL;
}

static void batt_in_ready_cb(const struct device *dev) {
    struct batt_iface *iface = batt_iface_by_dev(dev);
    if (iface != NULL) {
        k_sem_give(&iface->sem);
    }
}

static int batt_get_report_cb(const struct device *dev, struct usb_setup_packet *setup,
                              int32_t *len, uint8_t **data) {
    if ((setup->wValue & HID_GET_REPORT_TYPE_MASK) != HID_REPORT_TYPE_INPUT) {
        return -ENOTSUP;
    }

    struct batt_iface *iface = batt_iface_by_dev(dev);
    if (iface == NULL) {
        return -EINVAL;
    }

    struct zmk_hid_battery_report *report = zmk_hid_get_battery_report(iface->battery_index);
    if (report == NULL) {
        return -EINVAL;
    }
    *data = (uint8_t *)report;
    *len = sizeof(*report);
    return 0;
}

static const struct hid_ops batt_ops = {
    .int_in_ready = batt_in_ready_cb,
    .get_report = batt_get_report_cb,
};

#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING_USB_SEPARATE_INTERFACES)

static int send_report_on(const struct device *dev, struct k_sem *sem, const uint8_t *report,
                          size_t len) {
    switch (zmk_usb_get_status()) {
    case USB_DC_SUSPEND:
        return usb_wakeup_request();
    case USB_DC_ERROR:
    case USB_DC_RESET:
    case USB_DC_DISCONNECTED:
    case USB_DC_UNKNOWN:
        return -ENODEV;
    default:
        k_sem_take(sem, K_MSEC(30));
        int err = hid_int_ep_write(dev, report, len, NULL);

        if (err) {
            k_sem_give(sem);
        }

        return err;
    }
}

static int zmk_usb_hid_send_report(const uint8_t *report, size_t len) {
    return send_report_on(hid_dev, &hid_sem, report, len);
}

int zmk_usb_hid_send_keyboard_report(void) {
    size_t len;
    uint8_t *report = get_keyboard_report(&len);
    return zmk_usb_hid_send_report(report, len);
}

int zmk_usb_hid_send_consumer_report(void) {
#if IS_ENABLED(CONFIG_ZMK_USB_BOOT)
    if (hid_protocol == HID_PROTOCOL_BOOT) {
        return -ENOTSUP;
    }
#endif /* IS_ENABLED(CONFIG_ZMK_USB_BOOT) */

    struct zmk_hid_consumer_report *report = zmk_hid_get_consumer_report();
    return zmk_usb_hid_send_report((uint8_t *)report, sizeof(*report));
}

#if IS_ENABLED(CONFIG_ZMK_POINTING)
int zmk_usb_hid_send_mouse_report() {
#if IS_ENABLED(CONFIG_ZMK_USB_BOOT)
    if (hid_protocol == HID_PROTOCOL_BOOT) {
        return -ENOTSUP;
    }
#endif /* IS_ENABLED(CONFIG_ZMK_USB_BOOT) */

    struct zmk_hid_mouse_report *report = zmk_hid_get_mouse_report();
    return zmk_usb_hid_send_report((uint8_t *)report, sizeof(*report));
}
#endif // IS_ENABLED(CONFIG_ZMK_POINTING)

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING_USB)
int zmk_usb_hid_send_battery_report_by_index(uint8_t battery_index) {
#if IS_ENABLED(CONFIG_ZMK_USB_BOOT)
    if (hid_protocol == HID_PROTOCOL_BOOT) {
        return -ENOTSUP;
    }
#endif /* IS_ENABLED(CONFIG_ZMK_USB_BOOT) */

    struct zmk_hid_battery_report *report = zmk_hid_get_battery_report(battery_index);
    if (report == NULL) {
        return -EINVAL;
    }

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING_USB_SEPARATE_INTERFACES)
    struct batt_iface *iface = batt_iface_by_battery(battery_index);
    if (iface == NULL || iface->dev == NULL) {
        return -EINVAL;
    }
    return send_report_on(iface->dev, &iface->sem, (uint8_t *)report, sizeof(*report));
#else
    return zmk_usb_hid_send_report((uint8_t *)report, sizeof(*report));
#endif
}

// Legacy function for backwards compatibility - sends first battery
int zmk_usb_hid_send_battery_report() { return zmk_usb_hid_send_battery_report_by_index(0); }
#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING_USB)

static int zmk_usb_hid_init(void) {
    hid_dev = device_get_binding("HID_0");
    if (hid_dev == NULL) {
        LOG_ERR("Unable to locate HID device");
        return -EINVAL;
    }

    usb_hid_register_device(hid_dev, zmk_hid_report_desc, sizeof(zmk_hid_report_desc), &ops);

#if IS_ENABLED(CONFIG_ZMK_USB_BOOT)
    usb_hid_set_proto_code(hid_dev, HID_BOOT_IFACE_CODE_KEYBOARD);
#endif /* IS_ENABLED(CONFIG_ZMK_USB_BOOT) */

    usb_hid_init(hid_dev);

#if IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING_USB_SEPARATE_INTERFACES)
    for (size_t i = 0; i < ARRAY_SIZE(batt_ifaces); i++) {
        char name[8];
        snprintf(name, sizeof(name), "HID_%d", (int)(i + 1));

        struct batt_iface *iface = &batt_ifaces[i];
        iface->dev = device_get_binding(name);
        if (iface->dev == NULL) {
            LOG_ERR("Unable to locate HID device %s for battery %d", name, iface->battery_index);
            continue;
        }

        k_sem_init(&iface->sem, 1, 1);
        usb_hid_register_device(iface->dev, iface->desc, iface->desc_len, &batt_ops);
        usb_hid_init(iface->dev);
    }
#endif // IS_ENABLED(CONFIG_ZMK_BATTERY_REPORTING_USB_SEPARATE_INTERFACES)

    return 0;
}

SYS_INIT(zmk_usb_hid_init, APPLICATION, CONFIG_ZMK_USB_HID_INIT_PRIORITY);
