// SPDX-License-Identifier: MIT
// Query an arm64e callback as stored by its caller, then call it normally.
#include <errno.h>
#include <ptrauth.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

static int callback(int i) { return i + 7; }
static int (*volatile slot)(int) = callback;

int main(void) {
    int (*fn)(int) = slot;
    uintptr_t raw;
    memcpy(&raw, &fn, sizeof raw);
    void *code = ptrauth_strip(fn, ptrauth_key_function_pointer);
    char a[2] = {0, 17}, b[2] = {0, 23};
    int plain = mincore(code, sizeof fn, a);
    int signed_rc = mincore((void *)raw, sizeof fn, b);
    int signed_err = signed_rc ? errno : 0;
    int bad = mincore((void *)1, 8, b) == -1 && errno == EINVAL;
    int overflow = mincore(code, SIZE_MAX, b) == -1 && errno == EINVAL;
    int ok = !plain && !signed_rc && a[0] == b[0] && a[1] == 17 && b[1] == 23 &&
             bad && overflow && fn(5) == 12;
    printf("mincore probe PAC %d plain %d signed %d errno %d invalid %d overflow %d ok %d\n",
           raw != (uintptr_t)code, plain, signed_rc, signed_err, bad, overflow, ok);
    return !ok;
}
