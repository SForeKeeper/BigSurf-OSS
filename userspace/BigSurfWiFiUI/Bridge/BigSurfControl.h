/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_WIFI_UI_CONTROL_H
#define BIGSURF_WIFI_UI_CONTROL_H
/* Swift's view of the broker's own typed client and protocol (ControlProtocol
 * version 2). Nothing here redefines the protocol: the app links the same
 * ControlClient.c, ControlPolicy.c, ServiceConfig.c and SecretStore.c as the
 * bigsurf-wifi CLI. */
#include "../../BigSurfSupplicant/ControlClient.h"
#include "../../BigSurfSupplicant/ControlServer.h" /* BS_CONTROL_SERVER_RATE_*: per-peer request budget */
#include "../../BigSurfSupplicant/ServiceConfig.h"
#include "../../BigSurfSupplicant/SecretStore.h"
#endif
