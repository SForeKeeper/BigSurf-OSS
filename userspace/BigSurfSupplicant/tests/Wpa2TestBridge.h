/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_WPA2_TEST_BRIDGE_H
#define BIGSURF_WPA2_TEST_BRIDGE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
void TestKernelReset(void);
int TestKernelReceive(const uint8_t *,size_t,uint64_t);
size_t TestKernelLastTx(uint8_t *,size_t,int *);
unsigned TestKernelTxCount(void);
unsigned TestKernelKeyCommands(void);
unsigned TestKernelLastTxKeyCommands(void);
int TestKernelAuthorized(void);
int TestKernelMatches(unsigned,int,const uint8_t *);
int TestKernelData(void);
int TestKernelGroupFrame(unsigned,uint64_t);
void TestKernelFault(unsigned);
int TestKernelPeerDisconnect(unsigned);
int TestKernelRecover(int);
#ifdef BIGSURF_PROCESS_TEST
/* Test-only AP peer for the complete upstream process; no production hooks. */
void TestApAssociated(void);
int TestApVisibleOnScan(void);
void TestApTransmitted(const uint8_t *,size_t);
void TestApPort(int);
void TestApStop(void);
size_t TestApRsnInfo(uint8_t *,size_t);
#ifdef BIGSURF_PMF_TEST
void TestApManagement(const uint8_t *,size_t);
int TestKernelManagement(const uint8_t *,size_t,uint32_t);
#endif
#ifdef BIGSURF_SAE_TEST
int TestApAuthenticate(const uint8_t *,size_t);
int TestKernelAuthentication(const uint8_t *,size_t);
int TestApSaePmk(uint8_t *,const uint8_t *,size_t);
int TestKernelSaePmk(uint8_t *);
void TestApSaeStop(void);
#endif
#endif
#ifdef __cplusplus
}
#endif
#endif
