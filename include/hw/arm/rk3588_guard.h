/*
 * Checks how a guest uses the RK3588 and explains its mistakes
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_ARM_RK3588_GUARD_H
#define HW_ARM_RK3588_GUARD_H

#include "hw/arm/rk3588.h"

/*
 * Put the checks in front of all devices of a realized SoC. Messages go to
 * the file @log, or to stderr if it is NULL. @symbols is an optional ELF file
 * with the guest's symbols.
 */
bool rk3588_guard_init(RK3588State *soc, const char *log, const char *symbols,
                       Error **errp);

/* Check where the guest's kernel was loaded. */
void rk3588_guard_check_entry(hwaddr entry, hwaddr reserved);

#endif
