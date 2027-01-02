/* SPDX-License-Identifier: MIT */
/* Host tests for the boot-manager decision logic (Sprint 46). */
#include "boot_logic.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

static void
test_slots(void)
{
    CHECK(playos_boot_slot_valid('a'));
    CHECK(playos_boot_slot_valid('b'));
    CHECK(!playos_boot_slot_valid('A'));
    CHECK(!playos_boot_slot_valid('c'));
    CHECK(!playos_boot_slot_valid('\0'));
    CHECK(playos_boot_slot_other('a') == 'b');
    CHECK(playos_boot_slot_other('b') == 'a');
    CHECK(playos_boot_choose_slot(1, 1) == 'a');
    CHECK(playos_boot_choose_slot(0, 1) == 'b');
    CHECK(playos_boot_choose_slot(1, 0) == 'a');
    CHECK(playos_boot_choose_slot(0, 0) == 0);
}

static void
test_attempts_parse(void)
{
    CHECK(playos_boot_attempts_parse("0\n") == 0);
    CHECK(playos_boot_attempts_parse("1\n") == 1);
    CHECK(playos_boot_attempts_parse("27") == 27);
    CHECK(playos_boot_attempts_parse(" 3\r\n") == 3);
    CHECK(playos_boot_attempts_parse("") == -1);
    CHECK(playos_boot_attempts_parse("\n") == -1);
    CHECK(playos_boot_attempts_parse("abc") == -1);
    CHECK(playos_boot_attempts_parse("2x") == -1);
    CHECK(playos_boot_attempts_parse("-1") == -1);
    CHECK(playos_boot_attempts_parse("12345") == -1);
    CHECK(playos_boot_attempts_parse(NULL) == -1);
}

static void
test_failover(void)
{
    CHECK(!playos_boot_should_failover(0));
    CHECK(!playos_boot_should_failover(2));
    CHECK(playos_boot_should_failover(3));
    CHECK(playos_boot_should_failover(9));
    CHECK(playos_boot_next_attempts(-1) == 1);
    CHECK(playos_boot_next_attempts(0) == 1);
    CHECK(playos_boot_next_attempts(1) == 2);
    CHECK(playos_boot_next_attempts(2) == 3);
    CHECK(playos_boot_next_attempts(3) == 3);
}

int
main(void)
{
    test_slots();
    test_attempts_parse();
    test_failover();
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    puts("playos-boot logic: ok");
    return 0;
}
