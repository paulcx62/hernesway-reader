/**
 * @file crypto.cpp
 * @brief Portable C++17 implementations of IEEE CRC-32, FIPS 180-4 SHA-256,
 *        RFC 8032 Ed25519 verification, and RFC 1951 raw deflate inflate.
 */
#include "crypto.hpp"

#include <cstring>

namespace hernesway::detail {

/* ========================================================================= *
 *  IEEE CRC-32 (Slice-by-4 Table-Driven, 4 KB Const Table in Flash)         *
 * ========================================================================= */

namespace {

struct Crc32Tables {
  uint32_t t[4][256];
};

constexpr Crc32Tables makeCrc32Tables() {
  Crc32Tables tbl{};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t c = i;
    for (int k = 0; k < 8; ++k) {
      c = (c & 1u) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
    }
    tbl.t[0][i] = c;
  }
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t c = tbl.t[0][i];
    for (int s = 1; s < 4; ++s) {
      c = tbl.t[0][c & 0xffu] ^ (c >> 8);
      tbl.t[s][i] = c;
    }
  }
  return tbl;
}

static constexpr Crc32Tables CRC32_TBL = makeCrc32Tables();

}  // namespace

uint32_t crc32(const uint8_t* data, size_t len) {
  uint32_t c = 0xffffffffu;
  size_t i = 0;
  while (i + 4 <= len) {
    uint32_t w = uint32_t(data[i]) |
                 (uint32_t(data[i + 1]) << 8) |
                 (uint32_t(data[i + 2]) << 16) |
                 (uint32_t(data[i + 3]) << 24);
    c ^= w;
    c = CRC32_TBL.t[3][c & 0xffu] ^
        CRC32_TBL.t[2][(c >> 8) & 0xffu] ^
        CRC32_TBL.t[1][(c >> 16) & 0xffu] ^
        CRC32_TBL.t[0][(c >> 24) & 0xffu];
    i += 4;
  }
  while (i < len) {
    c = CRC32_TBL.t[0][(c ^ data[i]) & 0xffu] ^ (c >> 8);
    ++i;
  }
  return c ^ 0xffffffffu;
}

/* ========================================================================= *
 *  SHA-256 (FIPS 180-4)                                                     *
 * ========================================================================= */

namespace {

inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

static constexpr uint32_t SHA256_K[64] = {
  0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
  0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
  0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
  0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
  0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
  0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
  0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
  0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffaU, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

void sha256Transform(uint32_t state[8], const uint8_t block[64]) {
  uint32_t w[64];
  for (int i = 0; i < 16; ++i) {
    w[i] = (uint32_t(block[i * 4]) << 24) | (uint32_t(block[i * 4 + 1]) << 16) |
           (uint32_t(block[i * 4 + 2]) << 8) | uint32_t(block[i * 4 + 3]);
  }
  for (int i = 16; i < 64; ++i) {
    uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
  uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
  for (int i = 0; i < 64; ++i) {
    uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
    uint32_t ch = (e & f) ^ ((~e) & g);
    uint32_t t1 = h + S1 + ch + SHA256_K[i] + w[i];
    uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + maj;
    h = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  state[0] += a; state[1] += b; state[2] += c; state[3] += d;
  state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

}  // namespace

void Sha256::init() {
  state[0] = 0x6a09e667u; state[1] = 0xbb67ae85u; state[2] = 0x3c6ef372u; state[3] = 0xa54ff53au;
  state[4] = 0x510e527fu; state[5] = 0x9b05688cu; state[6] = 0x1f83d9abu; state[7] = 0x5be0cd19u;
  bitlen = 0;
  buflen = 0;
}

void Sha256::update(const uint8_t* data, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    buf[buflen++] = data[i];
    if (buflen == 64) {
      sha256Transform(state, buf);
      bitlen += 512;
      buflen = 0;
    }
  }
}

void Sha256::finish(uint8_t out32[32]) {
  bitlen += uint64_t(buflen) * 8u;
  size_t i = buflen;
  buf[i++] = 0x80;
  if (i > 56) {
    while (i < 64) buf[i++] = 0;
    sha256Transform(state, buf);
    i = 0;
  }
  while (i < 56) buf[i++] = 0;
  for (int k = 7; k >= 0; --k) buf[56 + (7 - k)] = uint8_t((bitlen >> (k * 8)) & 0xffu);
  sha256Transform(state, buf);
  for (int k = 0; k < 8; ++k) {
    out32[k * 4 + 0] = uint8_t((state[k] >> 24) & 0xffu);
    out32[k * 4 + 1] = uint8_t((state[k] >> 16) & 0xffu);
    out32[k * 4 + 2] = uint8_t((state[k] >> 8) & 0xffu);
    out32[k * 4 + 3] = uint8_t(state[k] & 0xffu);
  }
}

void sha256(const uint8_t* data, size_t len, uint8_t out32[32]) {
  Sha256 ctx;
  ctx.init();
  ctx.update(data, len);
  ctx.finish(out32);
}

/* ========================================================================= *
 *  SHA-512 (internal, for RFC 8032 Ed25519)                                 *
 * ========================================================================= */

namespace {

inline uint64_t rotr64(uint64_t x, uint64_t n) { return (x >> n) | (x << (64 - n)); }

static constexpr uint64_t SHA512_K[80] = {
  0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
  0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
  0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
  0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
  0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
  0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
  0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
  0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
  0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
  0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
  0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
  0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
  0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
  0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
  0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
  0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
  0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
  0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
  0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
  0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

struct Sha512 {
  uint64_t state[8];
  uint64_t lenLo, lenHi;
  uint8_t  buf[128];
  size_t   buflen;

  void init() {
    state[0] = 0x6a09e667f3bcc908ULL; state[1] = 0xbb67ae8584caa73bULL;
    state[2] = 0x3c6ef372fe94f82bULL; state[3] = 0xa54ff53a5f1d36f1ULL;
    state[4] = 0x510e527fade682d1ULL; state[5] = 0x9b05688c2b3e6c1fULL;
    state[6] = 0x1f83d9abfb41bd6bULL; state[7] = 0x5be0cd19137e2179ULL;
    lenLo = lenHi = 0;
    buflen = 0;
  }

  void transform(const uint8_t blk[128]) {
    uint64_t w[80];
    for (int i = 0; i < 16; ++i) {
      w[i] = 0;
      for (int k = 0; k < 8; ++k) w[i] = (w[i] << 8) | blk[i * 8 + k];
    }
    for (int i = 16; i < 80; ++i) {
      uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
      uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint64_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 80; ++i) {
      uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
      uint64_t ch = (e & f) ^ ((~e) & g);
      uint64_t t1 = h + S1 + ch + SHA512_K[i] + w[i];
      uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
      uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint64_t t2 = S0 + maj;
      h = g; g = f; f = e; e = d + t1;
      d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
  }

  void update(const uint8_t* data, size_t len) {
    uint64_t bits = uint64_t(len) * 8u;
    if (lenLo + bits < lenLo) lenHi++;
    lenLo += bits;
    for (size_t i = 0; i < len; ++i) {
      buf[buflen++] = data[i];
      if (buflen == 128) { transform(buf); buflen = 0; }
    }
  }

  void finish(uint8_t out64[64]) {
    size_t i = buflen;
    buf[i++] = 0x80;
    if (i > 112) {
      while (i < 128) buf[i++] = 0;
      transform(buf);
      i = 0;
    }
    while (i < 112) buf[i++] = 0;
    for (int k = 7; k >= 0; --k) buf[112 + (7 - k)] = uint8_t((lenHi >> (k * 8)) & 0xffu);
    for (int k = 7; k >= 0; --k) buf[120 + (7 - k)] = uint8_t((lenLo >> (k * 8)) & 0xffu);
    transform(buf);
    for (int k = 0; k < 8; ++k) {
      for (int j = 7; j >= 0; --j) out64[k * 8 + (7 - j)] = uint8_t((state[k] >> (j * 8)) & 0xffu);
    }
  }
};

/* ========================================================================= *
 *  Ed25519 Verification (TweetNaCl-style gf[16] arithmetic, public domain)  *
 * ========================================================================= */

using gf = int64_t[16];

static const gf GF0 = {0};
static const gf GF1 = {1};
static const gf D_ED = {0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
                        0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203};
static const gf D2_ED = {0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
                         0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406};
static const gf X_ED = {0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
                        0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169};
static const gf Y_ED = {0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
                        0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666};
static const gf I_ED = {0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
                        0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83};

void set25519(gf r, const gf a) { for (int i = 0; i < 16; ++i) r[i] = a[i]; }

void car25519(gf o) {
  for (int i = 0; i < 16; ++i) {
    o[i] += (1LL << 16);
    int64_t c = o[i] >> 16;
    o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
    o[i] -= int64_t(uint64_t(c) << 16);
  }
}

void sel25519(gf p, gf q, int b) {
  int64_t c = ~(b - 1);
  for (int i = 0; i < 16; ++i) {
    int64_t t = c & (p[i] ^ q[i]);
    p[i] ^= t;
    q[i] ^= t;
  }
}

void pack25519(uint8_t o[32], const gf n) {
  gf m, t;
  for (int i = 0; i < 16; ++i) t[i] = n[i];
  car25519(t); car25519(t); car25519(t);
  for (int j = 0; j < 2; ++j) {
    m[0] = t[0] - 0xffed;
    for (int i = 1; i < 15; ++i) {
      m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
      m[i - 1] &= 0xffff;
    }
    m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
    int b = int((m[15] >> 16) & 1);
    m[14] &= 0xffff;
    sel25519(t, m, 1 - b);
  }
  for (int i = 0; i < 16; ++i) {
    o[2 * i] = uint8_t(t[i] & 0xff);
    o[2 * i + 1] = uint8_t(t[i] >> 8);
  }
}

int neq25519(const gf a, const gf b) {
  uint8_t c[32], d[32];
  pack25519(c, a);
  pack25519(d, b);
  uint32_t diff = 0;
  for (int i = 0; i < 32; ++i) diff |= (c[i] ^ d[i]);
  return diff != 0;
}

uint8_t par25519(const gf a) {
  uint8_t d[32];
  pack25519(d, a);
  return d[0] & 1;
}

void unpack25519(gf o, const uint8_t n[32]) {
  for (int i = 0; i < 16; ++i) o[i] = n[2 * i] + (int64_t(n[2 * i + 1]) << 8);
  o[15] &= 0x7fff;
}

void A(gf o, const gf a, const gf b) { for (int i = 0; i < 16; ++i) o[i] = a[i] + b[i]; }
void Z(gf o, const gf a, const gf b) { for (int i = 0; i < 16; ++i) o[i] = a[i] - b[i]; }

void M(gf o, const gf a, const gf b) {
  int64_t t[31] = {0};
  for (int i = 0; i < 16; ++i)
    for (int j = 0; j < 16; ++j)
      t[i + j] += a[i] * b[j];
  for (int i = 0; i < 15; ++i) t[i] += 38 * t[i + 16];
  for (int i = 0; i < 16; ++i) o[i] = t[i];
  car25519(o); car25519(o);
}

void S(gf o, const gf a) { M(o, a, a); }

void inv25519(gf o, const gf i) {
  gf c;
  set25519(c, i);
  for (int a = 253; a >= 0; --a) {
    S(c, c);
    if (a != 2 && a != 4) M(c, c, i);
  }
  set25519(o, c);
}

void pow2523(gf o, const gf i) {
  gf c;
  set25519(c, i);
  for (int a = 250; a >= 0; --a) {
    S(c, c);
    if (a != 1) M(c, c, i);
  }
  set25519(o, c);
}

void addPt(gf p[4], gf q[4], gf tmp[9]) {
  gf& a = tmp[0]; gf& b = tmp[1]; gf& c = tmp[2]; gf& d = tmp[3];
  gf& t = tmp[4]; gf& e = tmp[5]; gf& f = tmp[6]; gf& g = tmp[7]; gf& h = tmp[8];
  Z(a, p[1], p[0]); Z(t, q[1], q[0]); M(a, a, t);
  A(b, p[0], p[1]); A(t, q[0], q[1]); M(b, b, t);
  M(c, p[3], q[3]); M(c, c, D2_ED);
  M(d, p[2], q[2]); A(d, d, d);
  Z(e, b, a); Z(f, d, c); A(g, d, c); A(h, b, a);
  M(p[0], e, f); M(p[1], h, g); M(p[2], g, f); M(p[3], e, h);
}

void cswapPt(gf p[4], gf q[4], uint8_t b) {
  for (int i = 0; i < 4; ++i) sel25519(p[i], q[i], b);
}

void packPt(uint8_t r[32], gf p[4], gf tmp[9]) {
  gf& tx = tmp[0]; gf& ty = tmp[1]; gf& zi = tmp[2];
  inv25519(zi, p[2]);
  M(tx, p[0], zi);
  M(ty, p[1], zi);
  pack25519(r, ty);
  r[31] ^= uint8_t(par25519(tx) << 7);
}

void scalarmultPt(gf p[4], gf q[4], const uint8_t s[32], gf tmp[9]) {
  set25519(p[0], GF0); set25519(p[1], GF1); set25519(p[2], GF1); set25519(p[3], GF0);
  for (int i = 255; i >= 0; --i) {
    uint8_t b = (s[i / 8] >> (i & 7)) & 1;
    cswapPt(p, q, b);
    addPt(q, p, tmp);
    addPt(p, p, tmp);
    cswapPt(p, q, b);
  }
}

void scalarbasePt(gf p[4], gf q[4], const uint8_t s[32], gf tmp[9]) {
  set25519(q[0], X_ED); set25519(q[1], Y_ED); set25519(q[2], GF1); M(q[3], X_ED, Y_ED);
  scalarmultPt(p, q, s, tmp);
}

int unpacknegPt(gf r[4], const uint8_t p[32], gf tmp[9]) {
  gf& t = tmp[0]; gf& chk = tmp[1]; gf& num = tmp[2]; gf& den = tmp[3];
  gf& den2 = tmp[4]; gf& den4 = tmp[5]; gf& den6 = tmp[6];
  set25519(r[2], GF1);
  unpack25519(r[1], p);
  S(num, r[1]);
  M(den, num, D_ED);
  Z(num, num, r[2]);
  A(den, r[2], den);
  S(den2, den);
  S(den4, den2);
  M(den6, den4, den2);
  M(t, den6, num);
  M(t, t, den);
  pow2523(t, t);
  M(t, t, num);
  M(t, t, den);
  M(t, t, den);
  M(r[0], t, den);
  S(chk, r[0]);
  M(chk, chk, den);
  if (neq25519(chk, num)) M(r[0], r[0], I_ED);
  S(chk, r[0]);
  M(chk, chk, den);
  if (neq25519(chk, num)) return -1;
  if (par25519(r[0]) == (p[31] >> 7)) Z(r[0], GF0, r[0]);
  M(r[3], r[0], r[1]);
  return 0;
}

static constexpr uint8_t L_ED[32] = {
  0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
};

void modL(uint8_t r[32], int64_t x[64]) {
  for (int i = 63; i >= 32; --i) {
    int64_t carry = 0;
    int j;
    for (j = i - 32; j < i - 12; ++j) {
      x[j] += carry - 16 * x[i] * int64_t(L_ED[j - (i - 32)]);
      carry = (x[j] + 128) >> 8;
      x[j] -= int64_t(uint64_t(carry) << 8);
    }
    x[j] += carry;
    x[i] = 0;
  }
  int64_t carry = 0;
  for (int j = 0; j < 32; ++j) {
    x[j] += carry - (x[31] >> 4) * int64_t(L_ED[j]);
    carry = x[j] >> 8;
    x[j] &= 255;
  }
  for (int j = 0; j < 32; ++j) x[j] -= carry * int64_t(L_ED[j]);
  for (int i = 0; i < 32; ++i) {
    x[i + 1] += x[i] >> 8;
    r[i] = uint8_t(x[i] & 255);
  }
}

void reduce64(uint8_t r[64], int64_t x[64]) {
  for (int i = 0; i < 64; ++i) x[i] = r[i];
  for (int i = 0; i < 64; ++i) r[i] = 0;
  modL(r, x);
}

}  // namespace

bool ed25519Verify(
    const uint8_t*  msg,
    size_t          msgLen,
    const uint8_t   sig64[64],
    const uint8_t   pubKey32[32],
    Ed25519Scratch* sc) {
  if (!sc) return false;
  // Reject non-canonical S >= L (RFC 8032 §5.1.7)
  if ((sig64[63] & 0xe0u) != 0) {
    bool less = false;
    for (int i = 31; i >= 0; --i) {
      if (sig64[32 + i] < L_ED[i]) { less = true; break; }
      if (sig64[32 + i] > L_ED[i]) return false;
    }
    if (!less) return false;
  }
  if (unpacknegPt(sc->q, pubKey32, sc->tmp) != 0) return false;

  Sha512 ctx;
  ctx.init();
  ctx.update(sig64, 32);
  ctx.update(pubKey32, 32);
  ctx.update(msg, msgLen);
  ctx.finish(sc->h);
  reduce64(sc->h, sc->modx);

  scalarmultPt(sc->p, sc->q, sc->h, sc->tmp);
  scalarbasePt(sc->q, sc->q2, sig64 + 32, sc->tmp);
  addPt(sc->p, sc->q, sc->tmp);
  packPt(sc->t, sc->p, sc->tmp);

  uint32_t diff = 0;
  for (int i = 0; i < 32; ++i) diff |= (sc->t[i] ^ sig64[i]);
  return diff == 0;
}

/* ========================================================================= *
 *  Raw RFC 1951 Deflate Inflate (portable C++17, zero heap allocation)      *
 * ========================================================================= */

namespace {

struct BitReader {
  const uint8_t* src;
  size_t         len;
  size_t         pos = 0;
  uint64_t       bitBuf = 0;
  int            bitCnt = 0;

  inline void refill() noexcept {
    while (bitCnt <= 56 && pos < len) {
      bitBuf |= uint64_t(src[pos++]) << bitCnt;
      bitCnt += 8;
    }
  }

  inline bool ensure(int n) noexcept {
    if (bitCnt >= n) return true;
    refill();
    return bitCnt >= n;
  }

  inline bool readBits(int n, uint32_t* out) noexcept {
    if (!ensure(n)) return false;
    *out = uint32_t(bitBuf & ((uint64_t(1) << n) - 1u));
    bitBuf >>= n;
    bitCnt -= n;
    return true;
  }

  void alignByte() noexcept {
    int drop = bitCnt & 7;
    bitBuf >>= drop;
    bitCnt -= drop;
  }
};

static bool huffBuild(InflateScratch::HuffBuf& hb, const uint8_t* lengths, int numSyms) {
  static constexpr int FAST_BITS = InflateScratch::FAST_BITS;
  for (int i = 0; i < 16; ++i) hb.count[i] = 0;
  for (int i = 0; i < (1 << FAST_BITS); ++i) hb.fast[i] = 0;
  for (int i = 0; i < numSyms; ++i) {
    if (lengths[i] >= 16) return false;
    hb.count[lengths[i]]++;
  }
  hb.count[0] = 0;
  uint16_t offs[16];
  offs[0] = 0;
  uint32_t total = 0;
  for (int i = 1; i < 16; ++i) {
    offs[i] = uint16_t(total);
    total += hb.count[i];
  }
  if (total > 288) return false;
  uint16_t nextCode[16];
  uint32_t code = 0;
  for (int i = 1; i < 16; ++i) {
    code = (code + hb.count[i - 1]) << 1;
    nextCode[i] = uint16_t(code);
  }
  for (int i = 0; i < numSyms; ++i) {
    int len = lengths[i];
    if (len != 0) {
      hb.sym[offs[len]++] = uint16_t(i);
      uint32_t c = nextCode[len]++;
      if (len <= FAST_BITS) {
        uint32_t r = 0, v = c;
        for (int b = 0; b < len; ++b) { r = (r << 1) | (v & 1u); v >>= 1; }
        uint16_t entry = uint16_t((uint32_t(i) << 4) | uint32_t(len));
        for (uint32_t k = r; k < (1u << FAST_BITS); k += (1u << len)) {
          hb.fast[k] = entry;
        }
      }
    }
  }
  return true;
}

static inline bool huffDecode(const InflateScratch::HuffBuf& hb, BitReader& br, int* outSym) noexcept {
  static constexpr int FAST_BITS = InflateScratch::FAST_BITS;
  static constexpr int FAST_MASK = (1 << FAST_BITS) - 1;
  if (br.bitCnt < FAST_BITS) br.refill();
  uint16_t entry = hb.fast[br.bitBuf & FAST_MASK];
  int flen = entry & 15;
  if (flen != 0 && br.bitCnt >= flen) {
    br.bitBuf >>= flen;
    br.bitCnt -= flen;
    *outSym = entry >> 4;
    return true;
  }
  int code = 0, first = 0, index = 0;
  for (int len = 1; len <= 15; ++len) {
    uint32_t bit = 0;
    if (!br.readBits(1, &bit)) return false;
    code |= int(bit);
    int cnt = hb.count[len];
    if (code - cnt < first) {
      *outSym = hb.sym[index + (code - first)];
      return true;
    }
    index += cnt;
    first = (first + cnt) << 1;
    code <<= 1;
  }
  return false;
}

static constexpr uint16_t LEN_BASE[29] = {
  3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
};
static constexpr uint8_t LEN_EXTRA[29] = {
  0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
};
static constexpr uint16_t DIST_BASE[30] = {
  1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
  1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
};
static constexpr uint8_t DIST_EXTRA[30] = {
  0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
};
static constexpr uint8_t CL_ORDER[19] = {
  16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
};

}  // namespace

bool inflateRaw(
    const uint8_t*  src,
    size_t          srcLen,
    uint8_t*        dst,
    size_t          dstCap,
    size_t*         outWritten,
    InflateScratch* sc) {
  if (!sc) return false;
  BitReader br{src, srcLen, 0, 0, 0};
  size_t outPos = 0;

  for (;;) {
    uint32_t bfinal = 0, btype = 0;
    if (!br.readBits(1, &bfinal) || !br.readBits(2, &btype)) return false;

    if (btype == 0) {
      br.alignByte();
      uint32_t lo = 0, hi = 0, nlo = 0, nhi = 0;
      if (!br.readBits(8, &lo) || !br.readBits(8, &hi) ||
          !br.readBits(8, &nlo) || !br.readBits(8, &nhi)) return false;
      uint16_t len = uint16_t(lo | (hi << 8));
      uint16_t nlen = uint16_t(nlo | (nhi << 8));
      if (uint16_t(~len) != nlen) return false;
      if (outPos + len > dstCap) return false;
      for (uint16_t i = 0; i < len; ++i) {
        uint32_t b = 0;
        if (!br.readBits(8, &b)) return false;
        dst[outPos++] = uint8_t(b);
      }
    } else if (btype == 1 || btype == 2) {
      InflateScratch::HuffBuf& litTable = sc->litTable;
      InflateScratch::HuffBuf& distTable = sc->distTable;
      if (btype == 1) {
        uint8_t* ll = sc->lengths;
        for (int i = 0; i < 144; ++i) ll[i] = 8;
        for (int i = 144; i < 256; ++i) ll[i] = 9;
        for (int i = 256; i < 280; ++i) ll[i] = 7;
        for (int i = 280; i < 288; ++i) ll[i] = 8;
        uint8_t* dl = sc->lengths + 288;
        for (int i = 0; i < 32; ++i) dl[i] = 5;
        if (!huffBuild(litTable, ll, 288) || !huffBuild(distTable, dl, 32)) return false;
      } else {
        uint32_t hlit = 0, hdist = 0, hclen = 0;
        if (!br.readBits(5, &hlit) || !br.readBits(5, &hdist) || !br.readBits(4, &hclen)) return false;
        hlit += 257; hdist += 1; hclen += 4;
        if (hlit > 286 || hdist > 30) return false;
        uint8_t clLens[19] = {0};
        for (uint32_t i = 0; i < hclen; ++i) {
          uint32_t v = 0;
          if (!br.readBits(3, &v)) return false;
          clLens[CL_ORDER[i]] = uint8_t(v);
        }
        // Reuse litTable storage for clTable before building litTable!
        if (!huffBuild(litTable, clLens, 19)) return false;
        uint8_t* lengths = sc->lengths;
        uint32_t total = hlit + hdist;
        uint32_t idx = 0;
        while (idx < total) {
          int sym = 0;
          if (!huffDecode(litTable, br, &sym)) return false;
          if (sym < 16) {
            lengths[idx++] = uint8_t(sym);
          } else {
            uint8_t val = 0;
            uint32_t rep = 0;
            if (sym == 16) {
              if (idx == 0 || !br.readBits(2, &rep)) return false;
              val = lengths[idx - 1];
              rep += 3;
            } else if (sym == 17) {
              if (!br.readBits(3, &rep)) return false;
              rep += 3;
            } else if (sym == 18) {
              if (!br.readBits(7, &rep)) return false;
              rep += 11;
            } else {
              return false;
            }
            if (idx + rep > total) return false;
            for (uint32_t k = 0; k < rep; ++k) lengths[idx++] = val;
          }
        }
        if (!huffBuild(litTable, lengths, int(hlit)) || !huffBuild(distTable, lengths + hlit, int(hdist))) return false;
      }

      for (;;) {
        int sym = 0;
        if (!huffDecode(litTable, br, &sym)) return false;
        if (sym < 256) {
          if (outPos >= dstCap) return false;
          dst[outPos++] = uint8_t(sym);
        } else if (sym == 256) {
          break;
        } else {
          int li = sym - 257;
          if (li < 0 || li >= 29) return false;
          uint32_t extra = 0;
          if (LEN_EXTRA[li] && !br.readBits(LEN_EXTRA[li], &extra)) return false;
          size_t matchLen = LEN_BASE[li] + extra;
          int dsym = 0;
          if (!huffDecode(distTable, br, &dsym) || dsym < 0 || dsym >= 30) return false;
          uint32_t dextra = 0;
          if (DIST_EXTRA[dsym] && !br.readBits(DIST_EXTRA[dsym], &dextra)) return false;
          size_t dist = DIST_BASE[dsym] + dextra;
          if (dist == 0 || dist > outPos || outPos + matchLen > dstCap) return false;
          for (size_t k = 0; k < matchLen; ++k) {
            dst[outPos] = dst[outPos - dist];
            ++outPos;
          }
        }
      }
    } else {
      return false;
    }
    if (bfinal) break;
  }

  *outWritten = outPos;
  return true;
}

}  // namespace hernesway::detail
