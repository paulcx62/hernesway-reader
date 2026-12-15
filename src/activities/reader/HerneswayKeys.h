#pragma once

#include <hernesway/core.h>

#include <array>
#include <cstdint>

#if defined(HERNESWAY_DEV) && HERNESWAY_DEV
#include <hernesway/dev_pubkey.h>  // the development key: development builds only
#endif

// The Ed25519 PUBLIC keys this build trusts for Hernesway books.
//
// Production keys (owner, 15 Dec 2026): release books are signed with the main key;
// the backup key is kept offline and used only if the main key is lost. The private
// keys are held by the owner, never in this repository or on the build service.
//
// Every build trusts the production keys only, unless it is a development build
// (HERNESWAY_DEV=1, set in env:x4pro): that also trusts the development key and
// opens development-signed books. So a build that forgets the flag fails closed.
namespace hernesway_keys {

struct Key {
  const char* name;  // for the log
  const uint8_t* bytes;
};

// main: 53e111fcaa763c517059d817b17f724d8a7a00410402a12a2e7a3f059c5a957c
inline constexpr uint8_t PROD_MAIN[32] = {0x53, 0xe1, 0x11, 0xfc, 0xaa, 0x76, 0x3c, 0x51, 0x70, 0x59, 0xd8,
                                          0x17, 0xb1, 0x7f, 0x72, 0x4d, 0x8a, 0x7a, 0x00, 0x41, 0x04, 0x02,
                                          0xa1, 0x2a, 0x2e, 0x7a, 0x3f, 0x05, 0x9c, 0x5a, 0x95, 0x7c};
// backup: fbda5b55fbdd329c3a6d52a9a1504a0bc75b5f0fbdee7defcacb2a4dfd8881ac
inline constexpr uint8_t PROD_BACKUP[32] = {0xfb, 0xda, 0x5b, 0x55, 0xfb, 0xdd, 0x32, 0x9c, 0x3a, 0x6d, 0x52,
                                            0xa9, 0xa1, 0x50, 0x4a, 0x0b, 0xc7, 0x5b, 0x5f, 0x0f, 0xbd, 0xee,
                                            0x7d, 0xef, 0xca, 0xcb, 0x2a, 0x4d, 0xfd, 0x88, 0x81, 0xac};

#if defined(HERNESWAY_DEV) && HERNESWAY_DEV
inline constexpr bool DEV_BUILD = true;
static constexpr std::array<Key, 3> TRUSTED = {
    {{"release (main)", PROD_MAIN}, {"release (backup)", PROD_BACKUP}, {"development", HW_DEV_ED25519_PUBKEY}}};
#else
inline constexpr bool DEV_BUILD = false;
static constexpr std::array<Key, 2> TRUSTED = {{{"release (main)", PROD_MAIN}, {"release (backup)", PROD_BACKUP}}};
#endif
static_assert(TRUSTED.size() <= hernesway::HW_MAX_TRUSTED_KEYS, "too many trusted keys for Core");

}  // namespace hernesway_keys
