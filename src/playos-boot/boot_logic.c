/*
 * playos-boot logic — see boot_logic.h.
 * SPDX-License-Identifier: MIT
 */

#include "boot_logic.h"

#include <ctype.h>
#include <string.h>

int
playos_boot_slot_valid(char slot)
{
    return slot == 'a' || slot == 'b';
}

char
playos_boot_slot_other(char slot)
{
    return slot == 'a' ? 'b' : 'a';
}

char
playos_boot_choose_slot(int has_a, int has_b)
{
    if (has_a)
        return 'a';
    if (has_b)
        return 'b';
    return 0;
}

int
playos_boot_attempts_parse(const char *text)
{
    if (!text)
        return -1;
    while (*text == ' ' || *text == '\t' || *text == '\r')
        text++;
    if (!isdigit((unsigned char)*text))
        return -1;

    int value = 0;
    int digits = 0;
    while (isdigit((unsigned char)*text)) {
        if (digits++ >= 4)
            return -1;
        value = value * 10 + (*text - '0');
        text++;
    }
    while (*text == ' ' || *text == '\t' || *text == '\r')
        text++;
    if (*text != '\0' && *text != '\n')
        return -1;
    return value;
}

int
playos_boot_should_failover(int attempts)
{
    return attempts >= PLAYOS_BOOT_ATTEMPT_LIMIT;
}

int
playos_boot_next_attempts(int attempts)
{
    if (attempts < 0)
        attempts = 0;
    if (attempts >= PLAYOS_BOOT_ATTEMPT_LIMIT)
        return PLAYOS_BOOT_ATTEMPT_LIMIT;
    return attempts + 1;
}
