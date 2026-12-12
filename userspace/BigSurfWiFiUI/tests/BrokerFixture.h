/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_WIFI_UI_BROKER_FIXTURE_H
#define BIGSURF_WIFI_UI_BROKER_FIXTURE_H
/* Host-only: the broker's real ControlServer (host fixture transport, real
 * anonymous XPC and transport EUID), real BrokerExecutor and ProfileStore on an
 * owned directory, with an injected supplicant/kernel backend. The app's Swift
 * client talks to it through the same ControlClient.c it ships with. No root,
 * launchd, Mach registration, supplicant or radio. One fixture per process. */
#include "../Bridge/BigSurfControl.h"
#include "../../BigSurfSupplicant/SupplicantControl.h" /* BS_WPA_* operation numbers */
#include <stdint.h>
#include <sys/types.h>

enum BSUIFixtureJoin {
    BSUI_JOIN_SUCCEEDS = 0,     /* after CONNECT, STATUS reaches COMPLETED + port authorized */
    BSUI_JOIN_WRONG_KEY = 1,    /* upstream reports SSID-TEMP-DISABLED reason=WRONG_KEY */
    BSUI_JOIN_NOT_FOUND = 2,    /* upstream reports NETWORK-NOT-FOUND and never joins */
    BSUI_JOIN_STALLS = 3        /* stays disconnected, no event */
};

/* root: an existing, empty, owner-private (0700) absolute directory. Creates
 * credentials/ and the explicit empty version-2 store the installer creates. */
int BSUIFixtureStart(const char *root, unsigned bssCount);
/* A new client on the fixture endpoint: no root-peer requirement (the test
 * peer is not root), 5 s timeout. */
BSControlClient *BSUIFixtureClient(void);
void BSUIFixtureSetJoin(enum BSUIFixtureJoin join);
/* Console user as SCDynamicStoreCopyConsoleUser would report it (0: the
 * login window); anything but getuid() denies. notify delivers the console
 * notification; without it the broker must notice by itself. */
void BSUIFixtureSetConsole(uid_t uid, int notify);
void BSUIFixtureSetRadioCapability(int capable);
/* Supplicant mutation counters (BS_WPA_* operation numbers). */
unsigned BSUIFixtureMutations(unsigned operation);
/* Reads the stored credential for the profile whose SSID hex is given;
 * returns its length or -1. */
long BSUIFixtureCredential(const char *ssidHex, uint8_t *bytes, size_t capacity);
/* 1 when station.conf as last written contains the bytes (never expected for
 * secrets). */
int BSUIFixtureConfigContains(const uint8_t *bytes, size_t length);
/* Stops admission (later requests get no reply). */
void BSUIFixtureStop(void);
#endif
