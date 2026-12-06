/*
 * playos-boot logic — pure decision rules for the boot manager (Sprint 46).
 *
 * Kept free of EFI headers so the host test can compile it natively.
 * SPDX-License-Identifier: MIT
 */

#ifndef PLAYOS_BOOT_LOGIC_H
#define PLAYOS_BOOT_LOGIC_H

#define PLAYOS_BOOT_ATTEMPT_LIMIT 3

/* 1 for 'a'/'b', 0 otherwise. */
int playos_boot_slot_valid(char slot);

/* Opposite slot; 'a' -> 'b', 'b' -> 'a'. */
char playos_boot_slot_other(char slot);

/* Pick a slot when the selector is missing/invalid. Prefers A. 0 = none. */
char playos_boot_choose_slot(int has_a, int has_b);

/* Parse "N\n" (whitespace tolerated). Negative or garbage -> -1. */
int playos_boot_attempts_parse(const char *text);

/* Should the manager skip the selected slot and fail over before loading? */
int playos_boot_should_failover(int attempts);

/* Value to persist before the next chainload attempt. */
int playos_boot_next_attempts(int attempts);

#endif /* PLAYOS_BOOT_LOGIC_H */
