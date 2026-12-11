/**
 * @file crypto.hpp
 * @brief Self-contained CRC-32, SHA-256, Ed25519 verify, and raw RFC 1951 deflate inflate.
 * Zero OS/stdlib-exception dependencies; compiles with -fno-exceptions -fno-rtti.
 */
#ifndef HERNESWAY_INTERNAL_CRYPTO_HPP
#define HERNESWAY_INTERNAL_CRYPTO_HPP

#include <cstddef>
#include <cstdint>

namespace hernesway::detail {

uint32_t crc32(const uint8_t* data, size_t len);

struct Sha256 {
  uint32_t state[8];
  uint64_t bitlen;
  uint8_t  buf[64];
  size_t   buflen;

  void init();
  void update(const uint8_t* data, size_t len);
  void finish(uint8_t out32[32]);
};

void sha256(const uint8_t* data, size_t len, uint8_t out32[32]);

/**
 * RFC 8032 Ed25519 signature verification.
 * Returns true iff sig64 is a valid signature over msg[0..msgLen) under pubKey32.
 */
bool ed25519Verify(
    const uint8_t* msg,
    size_t         msgLen,
    const uint8_t  sig64[64],
    const uint8_t  pubKey32[32]);

/**
 * Raw RFC 1951 deflate inflate (no zlib/gzip header).
 * Compatible with ESP32-S3 ROM tinfl_decompress_mem_to_mem(..., flags=0).
 * Returns true on success with *outWritten == expectedLen (if dstCap >= output).
 */
bool inflateRaw(
    const uint8_t* src,
    size_t         srcLen,
    uint8_t*       dst,
    size_t         dstCap,
    size_t*        outWritten);

}  // namespace hernesway::detail

#endif  // HERNESWAY_INTERNAL_CRYPTO_HPP
