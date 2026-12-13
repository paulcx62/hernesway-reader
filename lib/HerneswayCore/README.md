# Hernesway Core v0 (vendored)

A portable C++17 player for HWB2 interactive books. It is story-free: all
behaviour comes from the book's data. Licence: MIT, copyright Paul A. Chappell
(see `LICENSE`).

Copied unchanged from the S3.9 hand-off bundle (`s4-bundle-6.zip`,
SHA-256 `84eea3a6…38fe`): `core/include/hernesway/core.h`, `core/src/*`,
and `hw_dev_pubkey.h` (as `include/hernesway/dev_pubkey.h`, the public half of
the development signing key; no private key is in this repository).

Provenance: `src/crypto.cpp` implements CRC-32, SHA-256/512 (FIPS 180-4),
Ed25519 verification (RFC 8032) and raw inflate (RFC 1951). The Ed25519 field
arithmetic follows TweetNaCl's gf[16] layout; TweetNaCl is public domain.
