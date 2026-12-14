# Hernesway Core v0 (vendored)

A portable C++17 player for HWB2 interactive books. It is story-free: all
behaviour comes from the book's data. Licence: MIT, copyright Paul A. Chappell
(see `LICENSE`).

Copied unchanged from the S3.10 hand-off bundle (`s4-bundle-7.zip`,
SHA-256 `6ab64cbd…bd6b`): `core/include/hernesway/core.h`, `core/src/*`,
`core/PROVENANCE.md`, and `hw_dev_pubkey.h` (as
`include/hernesway/dev_pubkey.h`, the public half of the development signing
key; no private key is in this repository).

Provenance: see `PROVENANCE.md` (its `core/` paths are this folder; the
bundle's `wasm/`, `tests/`, `tools/` and `Makefile` are not vendored here, and
`src/crypto.hpp` and `include/hernesway/dev_pubkey.h` are original MIT code).
CRC-32, SHA-256/512 and raw inflate are written from their specifications;
Ed25519 verification is derived from TweetNaCl 20131229, which is public
domain. Everything else is original MIT code.

The vendored files are kept byte-identical to the bundle, so
`bin/clang-format-fix` skips this folder. The `library.json` version counts
hand-off bundles; the Core API version is `HW_CORE_VERSION` in `core.h`.
