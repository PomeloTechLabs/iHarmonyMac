/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>
#include <sys/stat.h>
#ifdef __cplusplus
extern "C" {
#endif
// Only report the CodeDirectory hash when all signed pages match the image.
// This is a file identity, not a trust decision or a CMS verification.
typedef struct {
    char identifier[256];
    char team[64];
} ImageNames;
int image_identity(int fd, const struct stat *before, uint8_t out[20], ImageNames *names);
int image_identity_slice(int fd, const struct stat *before, uint64_t base, uint64_t length,
                         uint8_t out[20], ImageNames *names);
int image_cdhash(int fd, const struct stat *before, uint8_t out[20]);
#ifdef __cplusplus
}
#endif
