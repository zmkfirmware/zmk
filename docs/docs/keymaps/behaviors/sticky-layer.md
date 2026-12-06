---
title: Sticky Layer Behavior
sidebar_label: Sticky Layer
---

## Summary

A sticky layer stays pressed until another keycode is sent. By using a sticky layer, you don't have to hold the layer key to access a layer. Instead, tap the sticky layer key to activate the layer until the next keycode is sent. Physical key presses that do not send a keycode, such as some layer toggles, do not release it.

By default, sticky layers stay pressed for a second if no other keycode is sent. You can configure this with the `release-after-ms` setting (see below).

:::note

`&sl` is a predefined instance of the generic `zmk,behavior-sticky-key` behavior with `bindings = <&mo>`. See the [sticky key documentation](./sticky-key.md) for the underlying behavior and its configuration options.

:::

### Behavior Binding

- Reference: `&sl`
- Parameter #1: The layer to activate , e.g. `1`

Example:

```dts
&sl 1
```

### Configuration

You can configure a different `release-after-ms` in your keymap:

```dts
&sl {
    release-after-ms = <2000>;
};

/ {
    keymap {
        ...
    };
};
```

### Advanced Usage

Sticky layers behave slightly different from sticky keys. They are configured to `quick-release`. This means that the layer is released immediately when another keycode is sent. "Normal" sticky keys are not `quick-release`; they are released when the next keycode is released. This makes it possible to combine sticky layers and sticky keys as such: tap `&sl 1`, tap `&sk LSHIFT` on layer 1, tap `&kp A` on base layer to output shift+A.

### Comparison to QMK

In QMK, sticky layers are known as 'one shot layers'.
