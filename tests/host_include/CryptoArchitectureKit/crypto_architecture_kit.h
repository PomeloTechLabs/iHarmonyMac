// SPDX-License-Identifier: GPL-3.0-or-later
// Linux-only SHA-256 adapter for check_launch_snapshots.py.
#pragma once
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <openssl/evp.h>
typedef EVP_MD_CTX OH_CryptoDigest;
struct Crypto_DataBlob {
  uint8_t *data;
  size_t len;
};
constexpr int CRYPTO_SUCCESS = 1;
static inline int OH_CryptoDigest_Create(const char *algorithm,
                                         OH_CryptoDigest **out) {
  assert(!strcmp("SHA256", algorithm));
  *out = EVP_MD_CTX_new();
  if (*out && EVP_DigestInit_ex(*out, EVP_sha256(), nullptr) == 1) return CRYPTO_SUCCESS;
  EVP_MD_CTX_free(*out);
  *out = nullptr;
  return 0;
}
static inline int OH_CryptoDigest_Update(OH_CryptoDigest *digest,
                                         const Crypto_DataBlob *input) {
  return EVP_DigestUpdate(digest, input->data, input->len);
}
static inline int OH_CryptoDigest_Final(OH_CryptoDigest *digest,
                                        Crypto_DataBlob *out) {
  out->data = static_cast<uint8_t *>(std::malloc(EVP_MAX_MD_SIZE));
  if (!out->data) return 0;
  unsigned n = 0;
  int ok = EVP_DigestFinal_ex(digest, out->data, &n);
  out->len = n;
  return ok;
}
static inline void OH_Crypto_FreeDataBlob(Crypto_DataBlob *out) {
  free(out->data);
}
static inline void OH_DigestCrypto_Destroy(OH_CryptoDigest *d) {
  EVP_MD_CTX_free(d);
}
