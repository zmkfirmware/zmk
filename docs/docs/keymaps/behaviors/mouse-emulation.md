---
title: Mouse Emulation Behaviors
sidebar_label: Mouse Emulation
---

## Summary

Mouse emulation behaviors send mouse events, including mouse button presses, cursor movement and scrolling.

:::warning[Refreshing the HID descriptor]

Enabling or disabling the mouse emulation feature modifies the HID report descriptor and requires it to be [refreshed](../../features/bluetooth.md#refreshing-the-hid-descriptor).
The mouse functionality will not work over BLE until that is done.

:::

## Configuration Option

To use any of the behaviors documented here, the ZMK mouse feature must be enabled explicitly via a config option:

```ini
CONFIG_ZMK_POINTING=y
```

## Mouse Emulation Defines

To make it easier to encode the HID mouse button and move/scroll speed numeric values, include
the [`dt-bindings/zmk/pointing.h`](https://github.com/zmkfirmware/zmk/blob/main/app/include/dt-bindings/zmk/pointing.h) header
provided by ZMK near the top:

```dts
#include <dt-bindings/zmk/pointing.h>
```

Should you wish to override the default movement or scrolling max velocities, you can define the defaults before including the header, e.g.:

```c
#define ZMK_POINTING_DEFAULT_MOVE_VAL 1500  // default: 600
#define ZMK_POINTING_DEFAULT_SCRL_VAL 20    // default: 10

#include <dt-bindings/zmk/pointing.h>
```

## Mouse Button Press

This behavior can press/release up to 5 mouse buttons.

### Behavior Binding

- Reference: `&mkp`
- Parameter: A `uint8` with bits 0 through 4 each referring to a button.

The following defines can be passed for the parameter:

| Define        | Action         |
| :------------ | :------------- |
| `MB1`, `LCLK` | Left click     |
| `MB2`, `RCLK` | Right click    |
| `MB3`, `MCLK` | Middle click   |
| `MB4`         | Mouse button 4 |
| `MB5`         | Mouse button 5 |

Mouse buttons 4 and 5 typically map to "back" and "forward" actions in most applications.

### Examples

The following will send a left click press when the binding is triggered:

```dts
&mkp LCLK
```

This example will send press of the fourth mouse button when the binding is triggered:

```dts
&mkp MB4
```

### Input Processors

If you want to apply any [input processors](../input-processors/index.md#input-processors-overview) to `&mkp` you can do so by referencing `&mkp_input_listener`, e.g.:

```dts
&mkp_input_listener {
    input-processors = <&zip_temp_layer 2 2000>;
}
```

## Mouse Move

This behavior sends mouse X/Y movement events to the connected host.

### Behavior Binding

- Reference: `&mmv`
- Parameter: A `uint32` with 16-bits each used for vertical and horizontal max velocity.

The following predefined values can be passed for the parameter:

| Define       | Action     |
| :----------- | :--------- |
| `MOVE_UP`    | Move up    |
| `MOVE_DOWN`  | Move down  |
| `MOVE_LEFT`  | Move left  |
| `MOVE_RIGHT` | Move right |

Additionally, if you want to pass a different max speed than the default for the `MOVE_*` defines, custom X and Y velocity values can be passed with `MOVE_X` and `MOVE_Y`, e.g. `MOVE_X(100)` or `MOVE_Y(-100)`. Positive values indicate movement directions right or down. Note that the default value of the max speed depends on [the value of `ZMK_POINTING_DEFAULT_MOVE_VAL`](#mouse-emulation-defines).

### Examples

The following will send a down mouse movement event to the host when pressed/held:

```dts
&mmv MOVE_DOWN
```

The following will send a left mouse movement event to the host when pressed/held:

```dts
&mmv MOVE_LEFT
```

### Input Processors

If you want to apply any [input processors](../input-processors/index.md#input-processors-overview) to `&mmv` you can do so by referencing `&mmv_input_listener`, e.g.:

```dts
&mmv_input_listener {
    input-processors = <&zip_temp_layer 2 2000>;
}
```

## Mouse Scroll

This behavior sends vertical and horizontal scroll events to the connected host.

### Behavior Binding

- Reference: `&msc`
- Parameter: A `uint32` with 16-bits each used for vertical and horizontal velocity.

The following defines can be passed for the parameter:

| Define       | Action       |
| :----------- | :----------- |
| `SCRL_UP`    | Scroll up    |
| `SCRL_DOWN`  | Scroll down  |
| `SCRL_LEFT`  | Scroll left  |
| `SCRL_RIGHT` | Scroll right |

Additionally, if you want to pass a different max speed than the default for the `SCRL_*` defines, custom X and Y velocity values can be passed with `MOVE_X` and `MOVE_Y`, e.g. `MOVE_X(5)` or `MOVE_Y(-5)`. Positive values indicate scroll directions right or up. Note that the default value of the max speed depends on [the value of `ZMK_POINTING_DEFAULT_SCRL_VAL`](#mouse-emulation-defines).

### Examples

The following will send a scroll down event to the host when pressed/held:

```dts
&msc SCRL_DOWN
```

The following will send a scroll left event to the host when pressed/held:

```dts
&msc SCRL_LEFT
```

:::note

If you enabled [smooth scrolling](../../config/pointing.md#kconfig) then you will want to use the same `MOVE_UP`, `MOVE_DOWN`, etc values instead of the smaller `SCRL_*` parameters for more sensible scroll speeds.

:::

### Input Processors

If you want to apply any [input processors](../input-processors/index.md#input-processors-overview) to `&msc` you can do so by referencing `&msc_input_listener`, e.g.:

```dts
&msc_input_listener {
    input-processors = <&zip_temp_layer 2 2000>;
}
```

## Advanced Configuration

Both `&mmv` and `&msc` are instances of the `"zmk,behavior-input-two-axis"` behavior and can be modified using the [two axis input behavior](../../config/behaviors.md#two-axis-input) configuration properties. The default settings are as follows:

### Mouse Move

```dts
&mmv {
    x-input-code = <INPUT_REL_X>;
    y-input-code = <INPUT_REL_Y>;
    time-to-max-speed-ms = <300>;
    acceleration-exponent = <1>;
};
```

### Mouse Scroll

```dts
&msc {
    x-input-code = <INPUT_REL_HWHEEL>;
    y-input-code = <INPUT_REL_WHEEL>;
    time-to-max-speed-ms = <300>;
    acceleration-exponent = <0>;
};
```

## Accelerated Mouse Keys

The optional `&mka` behavior provides pointer movement and scrolling with the settings documented for [QMK's default accelerated mouse keys](https://docs.qmk.fm/features/mouse_keys#accelerated-mode). It uses separate timers for the pointer and wheel. Including its devicetree file opts into the behavior; existing keymaps do not allocate its state. Use `&mkp` for mouse buttons, including dragging while moving with `&mka`.

Include the behavior and command definitions in your keymap:

```dts
#include <behaviors/mouse_key_accelerated.dtsi>
#include <dt-bindings/zmk/mouse-key-accelerated.h>
```

### Behavior Binding

- Reference: `&mka`
- Parameter: One of the commands below.

| Command          | Action                                                      |
| ---------------- | ----------------------------------------------------------- |
| `MK_MOVE_UP`     | Move up                                                     |
| `MK_MOVE_DOWN`   | Move down                                                   |
| `MK_MOVE_LEFT`   | Move left                                                   |
| `MK_MOVE_RIGHT`  | Move right                                                  |
| `MK_WHEEL_UP`    | Scroll up                                                   |
| `MK_WHEEL_DOWN`  | Scroll down                                                 |
| `MK_WHEEL_LEFT`  | Scroll left                                                 |
| `MK_WHEEL_RIGHT` | Scroll right                                                |
| `MK_ACCEL_0`     | Hold for one quarter of the maximum pointer and wheel steps |
| `MK_ACCEL_1`     | Hold for one half of the maximum pointer and wheel steps    |
| `MK_ACCEL_2`     | Hold for the maximum pointer and wheel steps                |

For example, `&mka MK_MOVE_RIGHT` moves right while held. Hold `&mka MK_ACCEL_0` at the same time for a fixed quarter speed. The speed commands correspond to QMK's documented `MS_ACL0`, `MS_ACL1`, and `MS_ACL2` fractions. They affect both pointer movement and scrolling within the same behavior instance. They do not generate movement on their own.

### Configuration

Set devicetree properties on `&mka`, for example:

```dts
&mka {
    mousekey-delay = <10>;
    mousekey-interval = <20>;
    mousekey-move-delta = <8>;
    mousekey-max-speed = <10>;
    mousekey-time-to-max = <30>;
    mousekey-wheel-delay = <10>;
    mousekey-wheel-interval = <80>;
    mousekey-wheel-delta = <1>;
    mousekey-wheel-max-speed = <8>;
    mousekey-wheel-time-to-max = <40>;
};
```

| Property                     | QMK setting                  | Default | Meaning                                              |
| ---------------------------- | ---------------------------- | ------- | ---------------------------------------------------- |
| `mousekey-delay`             | `MOUSEKEY_DELAY`             | 10      | Delay before the first pointer report, in ms         |
| `mousekey-interval`          | `MOUSEKEY_INTERVAL`          | 20      | Time between pointer reports, in ms                  |
| `mousekey-move-delta`        | `MOUSEKEY_MOVE_DELTA`        | 8       | Initial pointer step, in HID counts                  |
| `mousekey-max-speed`         | `MOUSEKEY_MAX_SPEED`         | 10      | Maximum pointer step as a multiple of the delta      |
| `mousekey-time-to-max`       | `MOUSEKEY_TIME_TO_MAX`       | 30      | Pointer ramp duration after the initial delay, in ms |
| `mousekey-wheel-delay`       | `MOUSEKEY_WHEEL_DELAY`       | 10      | Delay before the first scroll report, in ms          |
| `mousekey-wheel-interval`    | `MOUSEKEY_WHEEL_INTERVAL`    | 80      | Time between scroll reports, in ms                   |
| `mousekey-wheel-delta`       | `MOUSEKEY_WHEEL_DELTA`       | 1       | Initial scroll step                                  |
| `mousekey-wheel-max-speed`   | `MOUSEKEY_WHEEL_MAX_SPEED`   | 8       | Maximum scroll step as a multiple of the delta       |
| `mousekey-wheel-time-to-max` | `MOUSEKEY_WHEEL_TIME_TO_MAX` | 40      | Scroll ramp duration after the initial delay, in ms  |

A scroll step is a multiple of the host's default scroll step. The host can apply its own pointer acceleration and scroll settings.

Delays and ramp durations must be nonnegative. Intervals, deltas, and maximum speed multipliers must be positive. The delta multiplied by the maximum speed must fit within 32767 pointer counts or 127 scroll steps per axis per report. Invalid settings cause a build error.

### Timing and Simultaneous Keys

The first report follows the configured delay. Releasing a direction before the delay ends produces no movement. Without a speed key, the step grows linearly with elapsed time after that delay, with the delta as a minimum and the delta multiplied by maximum speed as a maximum. A zero ramp duration selects the maximum step immediately after the delay. Reports follow fixed deadlines; if processing falls behind, missed reports are skipped.

Opposite directions cancel on each axis. Holding more than one binding for the same direction keeps that direction active until all of those bindings are released, without multiplying its speed. Adding or removing a direction preserves the acceleration and report cadence while either axis remains active. When both axes stop, the next movement starts with a new delay and ramp. Pointer and wheel movement start and stop independently.

Diagonal movement scales both axes by approximately 1/sqrt(2). Step calculations round down, with a minimum of one count for an active axis. If several speed keys are held, `MK_ACCEL_2` takes precedence over `MK_ACCEL_1`, which takes precedence over `MK_ACCEL_0`. Releasing all speed keys resumes the ramp at its current elapsed time.

:::note[Documentation-based behavior]

This behavior was implemented independently from public user documentation and MIT-licensed ZMK code. It does not claim exact QMK report or timing compatibility. QMK's accelerated-mode documentation states that times are in milliseconds; this behavior uses milliseconds for both time-to-max properties. That documentation does not fully specify interpolation, integer rounding, diagonal movement, or the lifetime and precedence of speed selection. The rules above define those details for ZMK.

:::

### Input Processors

The behavior emits relative input events through `&mka_input_listener`. Configure [input processors](../input-processors/index.md#input-processors-overview) on that listener, for example:

```dts
#include <input/processors.dtsi>

&mka_input_listener {
    input-processors = <&zip_xy_scaler 1 2>;
};
```

Custom instances of `"zmk,behavior-mouse-key-accelerated"` have independent movement and speed selection state. Each instance needs its own `"zmk,input-listener"` node with its `device` property referencing that instance.
