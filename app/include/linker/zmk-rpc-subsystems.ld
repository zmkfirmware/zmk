/*
 * Copyright (c) 2024 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/linker/linker-defs.h>
#include <zephyr/linker/iterable_sections.h>

ITERABLE_SECTION_RAM(zmk_rpc_subsystem, 4)
