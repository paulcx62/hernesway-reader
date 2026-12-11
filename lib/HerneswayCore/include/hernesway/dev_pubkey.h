/**
 * @file hw_dev_pubkey.h
 * @brief S3/S4 development Ed25519 PUBLIC key (32 bytes).
 * Matches DEV_SIGNED HWB2 packs only. Never use for production releases.
 */
#ifndef HERNESWAY_DEV_PUBKEY_H
#define HERNESWAY_DEV_PUBKEY_H

#include <cstdint>

static constexpr uint8_t HW_DEV_ED25519_PUBKEY[32] = {
  0x7d, 0x3a, 0x43, 0x77, 0xfa, 0xd6, 0x18, 0x6b,
  0x78, 0x1f, 0xd5, 0x6a, 0xf1, 0x0a, 0xa2, 0xb1,
  0x7c, 0x2f, 0x21, 0x62, 0xe3, 0x94, 0x8b, 0x85,
  0xb9, 0xbd, 0x15, 0x9c, 0x8e, 0x32, 0xa2, 0xf6,
};

static constexpr const char* HW_DEV_ED25519_PUBKEY_HEX =
    "7d3a4377fad6186b781fd56af10aa2b17c2f2162e3948b85b9bd159c8e32a2f6";

#endif  // HERNESWAY_DEV_PUBKEY_H
