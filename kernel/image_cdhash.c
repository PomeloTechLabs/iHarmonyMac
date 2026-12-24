/* SPDX-License-Identifier: MIT */
#include "image_cdhash.h"
#include "../src/frameworks/Security/CodeSignature.h"
#include <CommonCrypto/CommonDigest.h>
#include <string.h>
#include <sys/mman.h>

static size_t digest(uint8_t algorithm, const uint8_t *data, size_t size, uint8_t *out) {
    if (size > UINT32_MAX) return 0;
    switch (algorithm) {
        case 1: CC_SHA1(data, (CC_LONG)size, out); return 20;
        case 2: CC_SHA256(data, (CC_LONG)size, out); return 32;
        case 3: CC_SHA256(data, (CC_LONG)size, out); return 20;
        case 4: CC_SHA384(data, (CC_LONG)size, out); return 48;
        case 5: CC_SHA512(data, (CC_LONG)size, out); return 64;
        default: return 0;
    }
}

static void copy_name(CodeBytes directory, uint32_t offset, char *out, size_t capacity) {
    const uint32_t hashes = codeBig32(directory.p + 16);
    const uint64_t slots = (uint64_t)codeBig32(directory.p + 24) * directory.p[36];
    if (hashes > directory.n || slots > hashes || offset < 44 || offset >= hashes - slots)
        return;
    const uint8_t *start = directory.p + offset;
    const uint8_t *end = memchr(start, 0, hashes - slots - offset);
    if (end && (size_t)(end - start) < capacity)
        memcpy(out, start, (size_t)(end - start) + 1);
}

int image_identity(int fd, const struct stat *before, uint8_t out[20], ImageNames *names) {
    return image_identity_slice(fd, before, 0, before->st_size, out, names);
}

int image_identity_slice(int fd, const struct stat *before, uint64_t base, uint64_t length,
                         uint8_t out[20], ImageNames *names) {
    memset(out, 0, 20);
    if (names) memset(names, 0, sizeof(*names));
    if (!S_ISREG(before->st_mode) || before->st_size < 32 || before->st_size > UINT32_MAX)
        return 0;
    const size_t size = (size_t)before->st_size;
    if (base > size || length > size - base || length < 32) return 0;
    void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) return 0;
    CodeBytes slice = {(const uint8_t*)data + base, length}, blob;
    CodeSignature signature;
    uint32_t offset;
    uint8_t hash[64];
    struct stat after;
    int valid = !codeFindSignature(slice, &offset, &blob) &&
                !codeReadSignature(blob, &signature) &&
                signature.directory.n >= 44 &&
                !codeCheckPages(slice, offset, &signature, digest) &&
                digest(signature.directory.p[37], signature.directory.p, signature.directory.n, hash) >= 20;
    ImageNames snapshot = {0};
    if (valid && names) {
        const CodeBytes cd = signature.directory;
        copy_name(cd, codeBig32(cd.p + 20), snapshot.identifier, sizeof(snapshot.identifier));
        if (codeBig32(cd.p + 8) >= 0x20200 && cd.n >= 52)
            copy_name(cd, codeBig32(cd.p + 48), snapshot.team, sizeof(snapshot.team));
    }
    valid = valid && !fstat(fd, &after) && before->st_size == after.st_size &&
                before->st_ctim.tv_sec == after.st_ctim.tv_sec &&
                before->st_ctim.tv_nsec == after.st_ctim.tv_nsec;
    munmap(data, size);
    if (valid) {
        memcpy(out, hash, 20);
        if (names) *names = snapshot;
    }
    return valid;
}

int image_cdhash(int fd, const struct stat *before, uint8_t out[20]) {
    return image_identity(fd, before, out, NULL);
}
