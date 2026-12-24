// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <cstring>
#include <string_view>
#include <sys/stat.h>

namespace idroid::mac_trust {

// This is an exact 26B131 compatibility profile. Neither a custom PEM
// nor an unknown trust database should silently acquire additional roots.
inline constexpr char pem_path[] = "/private/etc/ssl/cert.pem";
inline constexpr char table_path[] =
    "/System/Library/Security/Certificates.bundle/Contents/Resources/certsTable.data";
inline constexpr char device_path[] = "/etc/ssl/certs/cacert.pem";
inline constexpr std::string_view pem_sha =
    "a386d6cea5dc81a00217d48873a56c843511e05c60c203465aab85df34565bd5";
inline constexpr std::string_view table_sha =
    "b08b2ed7978cd730247e24da3ae055601079421f37522cdcbd9110a9cbdc85aa";

// SSL.com TLS ECC Root CA 2022. Pin both encodings of this public root.
// Do not import other certificates from either store, even by subject name.
inline constexpr std::string_view der_sha =
    "c32ffd9f46f936d16c3673990959434b9ad60aafbb9e7cf33654f144cc1ba143";
inline constexpr std::string_view block_sha =
    "cf03adad817ae999648c5182ac996fc0682aeda4329c783756aa1c5c3d92eff9";

inline bool unchanged(const struct stat& original, const struct stat& current) {
  return S_ISREG(current.st_mode) && original.st_dev == current.st_dev &&
         original.st_ino == current.st_ino && original.st_size == current.st_size &&
         original.st_ctim.tv_sec == current.st_ctim.tv_sec &&
         original.st_ctim.tv_nsec == current.st_ctim.tv_nsec &&
         original.st_mtim.tv_sec == current.st_mtim.tv_sec &&
         original.st_mtim.tv_nsec == current.st_mtim.tv_nsec;
}

template<class Verify>
std::string_view supplement(std::string_view pem, std::string_view table,
                            std::string_view device, Verify verify) {
  if (pem.empty() || !verify(pem, pem_sha) || !verify(table, table_sha)) return {};
  // Apple table records are little-endian and padded to 8 bytes.
  bool present = false;
  while (!table.empty()) {
    uint32_t span, bytes;
    if (table.size() < 8) return {};
    memcpy(&span, table.data(), 4);
    memcpy(&bytes, table.data() + 4, 4);
    if (span > table.size() || span < 8 || span % 8 || !bytes ||
        bytes > span - 8 || span - 8 - bytes >= 8) return {};
    if (bytes == 574 && verify(table.substr(8, bytes), der_sha)) present = true;
    table.remove_prefix(span);
  }
  if (!present) return {};
  constexpr std::string_view begin = "-----BEGIN CERTIFICATE-----\n";
  constexpr std::string_view end = "-----END CERTIFICATE-----\n";
  for (;;) {
    const auto start = device.find(begin);
    if (start == device.npos) return {};
    device.remove_prefix(start);
    const auto stop = device.find(end);
    if (stop == device.npos) return {};
    const auto block = device.substr(0, stop + end.size());
    if (verify(block, block_sha)) return pem.find(block) == pem.npos ? block : std::string_view{};
    device.remove_prefix(block.size());
  }
}

}  // namespace idroid::mac_trust
