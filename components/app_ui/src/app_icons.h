// SPDX-License-Identifier: Apache-2.0
// Flash-backed Essential icon masks. Neither renderer allocates memory.
#pragma once

#include "app_gfx.h"

void app_icon(pg_t *g, const char *name, int x, int y, int size, uint32_t rgb);
