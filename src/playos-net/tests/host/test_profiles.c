/* SPDX-License-Identifier: MIT */
/*
 * tests/host/test_profiles.c — known-network persistence (Sprint 48)
 *
 * Exercises the profile layer on a temporary directory: save, look up by SSID,
 * forget, and the `last` pointer that boot auto-connect depends on.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "playos_net.h"

static char g_dir[256];

static void
setup(void)
{
    snprintf(g_dir, sizeof(g_dir), "/tmp/playos-profiles-XXXXXX");
    assert(mkdtemp(g_dir) != NULL);
}

static void
test_save_and_load(void)
{
    char sec[16], psk[128];

    assert(profiles_save(g_dir, "MESARITISNIKHOUSE", "wpa2", "secret-key") == 0);
    assert(profiles_exists(g_dir, "MESARITISNIKHOUSE"));
    assert(!profiles_exists(g_dir, "SomeoneElse"));

    assert(profiles_load(g_dir, "MESARITISNIKHOUSE", sec, sizeof(sec), psk,
                         sizeof(psk)) == 0);
    assert(strcmp(sec, "wpa2") == 0);
    assert(strcmp(psk, "secret-key") == 0);

    /* A profile that does not exist must not invent one. */
    assert(profiles_load(g_dir, "SomeoneElse", sec, sizeof(sec), psk,
                         sizeof(psk)) != 0);
}

static void
test_last_pointer(void)
{
    char ssid[64], sec[16], psk[128];

    assert(profiles_save(g_dir, "Cafe", "wpa2", "cafe-pass") == 0);
    assert(profiles_load_last(g_dir, ssid, sizeof(ssid), sec, sizeof(sec), psk,
                              sizeof(psk)) == 0);
    assert(strcmp(ssid, "Cafe") == 0);
    assert(strcmp(psk, "cafe-pass") == 0);
}

static void
test_forget_clears_last(void)
{
    char ssid[64], sec[16], psk[128];

    /* "Cafe" is the most recent from the previous test. Forgetting it must
     * remove the profile *and* the pointer, or the next boot tries to load a
     * file that no longer exists. */
    assert(profiles_forget(g_dir, "Cafe") == 0);
    assert(!profiles_exists(g_dir, "Cafe"));
    assert(profiles_load_last(g_dir, ssid, sizeof(ssid), sec, sizeof(sec), psk,
                              sizeof(psk)) != 0);

    /* Forgetting an unknown network is not an error (idempotent). */
    assert(profiles_forget(g_dir, "Cafe") == 0);
}

static void
test_unrepresentable_ssid(void)
{
    /* A quote cannot survive the JSON body, so it must be refused rather than
     * written as a file that can never be read back. */
    assert(profiles_save(g_dir, "bad\"ssid", "wpa2", "x") != 0);
    assert(!profiles_exists(g_dir, "bad\"ssid"));
}

static void
test_open_and_wpa3(void)
{
    char sec[16], psk[128];

    assert(profiles_save(g_dir, "OpenNet", "open", "") == 0);
    assert(profiles_load(g_dir, "OpenNet", sec, sizeof(sec), psk,
                         sizeof(psk)) == 0);
    assert(strcmp(sec, "open") == 0);
    assert(psk[0] == '\0');

    assert(profiles_save(g_dir, "Wpa3Net", "wpa3", "saepass") == 0);
    assert(profiles_load(g_dir, "Wpa3Net", sec, sizeof(sec), psk,
                         sizeof(psk)) == 0);
    assert(strcmp(sec, "wpa3") == 0);
}

int
main(void)
{
    setup();
    test_save_and_load();
    test_last_pointer();
    test_forget_clears_last();
    test_unrepresentable_ssid();
    test_open_and_wpa3();

    printf("test_profiles: all assertions passed (%s)\n", g_dir);
    return 0;
}
