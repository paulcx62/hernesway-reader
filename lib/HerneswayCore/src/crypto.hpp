/**
 * @file crypto.hpp
 * @brief Self-contained CRC-32, SHA-256, Ed25519 verify, and raw RFC 1951 deflate inflate.
 * Zero OS/stdlib-exception dependencies; compiles with -fno-exceptions -fno-rtti.
 * All large working state is caller-supplied (Ed25519Scratch / InflateScratch) so every
 * function frame stays well under 1 KB on x86-64 -O2 and Xtensa/RISC-V e-reader stacks.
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

/** Reusable scratch buffer for RFC 8032 Ed25519 verification (~3.5 KB). */
struct Ed25519Scratch {
  int64_t  p[4][16];
  int64_t  q[4][16];
  int64_t  q2[4][16];
  int64_t  tmp[9][16];
  int64_t  modx[64];
  uint64_t shaW[80];
  uint64_t shaState[8];
  uint64_t shaTotalLo;
  uint64_t shaTotalHi;
  uint8_t  shaBuf[128];
  size_t   shaBufLen;
  uint8_t  h[64];
  uint8_t  t[32];
};

/**
 * RFC 8032 Ed25519 signature verification using caller-owned scratch.
 * Returns true iff sig64 is a valid signature over msg[0..msgLen) under pubKey32.
 */
bool ed25519Verify(
    const uint8_t*  msg,
    size_t          msgLen,
    const uint8_t   sig64[64],
    const uint8_t   pubKey32[32],
    Ed25519Scratch* scratch);

/** Reusable scratch buffer for raw RFC 1951 deflate inflate (~3.6 KB). */
struct InflateScratch {
  static constexpr int FAST_BITS = 9;
  struct HuffBuf {
    uint16_t count[16];
    uint16_t sym[288];
    uint16_t fast[1 << FAST_BITS];
  };
  HuffBuf litTable;
  HuffBuf distTable;
  uint8_t lengths[320];
};

/**
 * Raw RFC 1951 deflate inflate (no zlib/gzip header) using caller-owned scratch.
 * Compatible with ESP32-S3 ROM tinfl_decompress_mem_to_mem(..., flags=0).
 * Returns true on success with *outWritten == expectedLen (if dstCap >= output).
 */
bool inflateRaw(
    const uint8_t*  src,
    size_t          srcLen,
    uint8_t*        dst,
    size_t          dstCap,
    size_t*         outWritten,
    InflateScratch* scratch);

}  // namespace hernesway::detail

#endif  // HERNESWAY_INTERNAL_CRYPTO_HPP
