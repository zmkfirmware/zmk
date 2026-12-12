/*
 * Copyright (c) 2023 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/linker/linker-defs.h>
#include <zephyr/linker/iterable_sections.h>

ITERABLE_SECTION_RAM(zmk_behavior_local_id_map, 4)
