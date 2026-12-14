# Provenance & Third-Party Notices (`core/`)

All files under `core/` are licensed under the MIT licence unless noted below. No GPL, LGPL, or copyleft code is included.

## `core/src/crypto.cpp`

| Algorithm | Provenance | Specification / Upstream | Licence | Changes |
|---|---|---|---|---|
| **IEEE CRC-32** (`crc32`) | Written from scratch from specification | IEEE 802.3 / ITU-T V.42 (reflected polynomial `0xedb88320`, compile-time slice-by-4 tables) | MIT (original) | N/A |
| **SHA-256** (`Sha256`, `sha256`) | Written from scratch from specification | FIPS 180-4 (Secure Hash Standard) | MIT (original) | N/A |
| **SHA-512** (`Sha512`) | Written from scratch from specification | FIPS 180-4 (Secure Hash Standard) | MIT (original) | N/A |
| **Ed25519 verify** (`ed25519Verify`) | Derived from **TweetNaCl** | TweetNaCl (20131229, D. J. Bernstein, B. van Gastel, W. Janssen, T. Lange, P. Schwabe, S. Smetsers), `https://tweetnacl.cr.yp.to/` | **Public Domain** | C++17 verify-only port (no keygen, signing, Curve25519, Salsa20, or Poly1305); 16-limb `int64_t[16]` field & extended Edwards point arithmetic retained; paired with our FIPS 180-4 SHA-512; large working buffers moved into caller-owned `Ed25519Scratch` for small-stack targets. |
| **Raw deflate inflate** (`inflateRaw`) | Written from scratch from specification | RFC 1951 (DEFLATE Compressed Data Format Specification v1.3) | MIT (original) | N/A (canonical Huffman decoder with 9-bit fast lookup table and caller-owned `InflateScratch`) |

## All Other Files Under `core/`

- `core/include/hernesway/core.h` — original (MIT)
- `core/src/crypto.hpp`, `core/src/hw_alloc.hpp`, `core/src/bin_reader.hpp`, `core/src/book.hpp`, `core/src/book.cpp`, `core/src/player.cpp` — original (MIT)
- `core/wasm/wasm_bridge.cpp` — original (MIT)
- `core/tests/test_core.cpp`, `core/tools/*`, `core/Makefile` — original (MIT)
