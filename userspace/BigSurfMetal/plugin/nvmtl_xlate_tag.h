#ifndef NVMTL_XLATE_TAG_H
#define NVMTL_XLATE_TAG_H
// The translator's cache tag (PLAN-rest R2-P2): "sha256-" and the SHA-256 of libnvmtl_translate.dylib. Hashing the
// 14.6 MB dylib cost each process about 66 ms at its first function. tools/stage-metal-plugin.py prepare writes
// Contents/Resources/libnvmtl_translate.dylib.sha256 after signing the kit, one line "<LC_UUID> <sha256 hex>\n";
// the plugin takes the digest from it when the UUID is the loaded image's, else hashes the file. Plain C, so the host
// test runs it.
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define NVMTL_XLATE_SIDECAR_LEN (36 + 1 + 2 * CC_SHA256_DIGEST_LENGTH + 1)

// 0: tag is the file's digest. -1: the file could not be read whole; tag is untouched.
static inline int nvmtl_xlate_tag_hash(const char *path, char *tag, size_t capacity)
{
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    CC_SHA256_CTX context; CC_SHA256_Init(&context);
    uint8_t buffer[65536]; int complete = 1;
    for (;;) {
        const ssize_t n = read(fd, buffer, sizeof buffer);
        if (n > 0) { CC_SHA256_Update(&context, buffer, (CC_LONG)n); continue; }
        if (n == 0) break;
        if (errno == EINTR) continue;
        complete = 0; break;
    }
    close(fd);
    if (!complete) return -1;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH]; CC_SHA256_Final(digest, &context);
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
    for (size_t i = 0; i < sizeof digest; ++i) snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    snprintf(tag, capacity, "sha256-%s", hex);
    return 0;
}

// 0: the sidecar names uuid (36 characters, as nvmtl_image_ident prints it) and tag holds its digest. -1: missing,
// short, malformed or another UUID; tag is untouched.
static inline int nvmtl_xlate_tag_sidecar(const char *sidecar, const char *uuid, char *tag, size_t capacity)
{
    if (!uuid || strlen(uuid) < 36) return -1;
    const int fd = open(sidecar, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char line[NVMTL_XLATE_SIDECAR_LEN + 1];
    ssize_t n;
    do n = read(fd, line, sizeof line); while (n < 0 && errno == EINTR);
    close(fd);
    if (n != NVMTL_XLATE_SIDECAR_LEN || memcmp(line, uuid, 36) || line[36] != ' ' || line[NVMTL_XLATE_SIDECAR_LEN - 1] != '\n')
        return -1;
    const char *hex = line + 37;
    for (int i = 0; i < 2 * CC_SHA256_DIGEST_LENGTH; i++)
        if (!((hex[i] >= '0' && hex[i] <= '9') || (hex[i] >= 'a' && hex[i] <= 'f'))) return -1;
    snprintf(tag, capacity, "sha256-%.*s", 2 * CC_SHA256_DIGEST_LENGTH, hex);
    return 0;
}
#endif
