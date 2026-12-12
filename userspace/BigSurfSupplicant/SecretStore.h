/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_SECRET_STORE_H
#define BIGSURF_SECRET_STORE_H
#include <stddef.h>
#include <sys/types.h>
#define BS_SECRET_MAX 1024
/* Directories/files belong to the effective uid (root in the service).
 * Ancestors must belong to that uid or root and deny group/other writes.
 * No symlinks, relative components, broad permissions or hard-linked secrets.
 * Returned directory fd is CLOEXEC; caller owns it. No function logs a secret. */
int BSSecretOpen(const char *absolutePath);
int BSSecretRead(int directory, const char *identifier, unsigned char *bytes, size_t *length);
int BSSecretWrite(int directory, const char *identifier, const unsigned char *bytes, size_t length);
int BSSecretRemove(int directory, const char *identifier);
void BSSecretClear(void *bytes, size_t length);
/* Shared service-file policy: effective owner, single regular inode, exact
 * mode and no ACL grants. Does not close or change the descriptor. */
int BSPrivateFileValid(int descriptor, mode_t mode);
#endif
