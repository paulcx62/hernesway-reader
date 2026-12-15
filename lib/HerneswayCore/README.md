# Hernesway Core v0 (vendored)

A portable C++17 player for HWB2 interactive books. It is story-free: all
behaviour comes from the book's data. Licence: MIT, copyright Paul A. Chappell
(see `LICENSE`).

Copied unchanged from the S3.14 hand-off bundle (`s4-bundle-11.zip`,
SHA-256 `e92e3563…f360`): `core/include/hernesway/core.h`, `core/src/*`,
and `core/PROVENANCE.md`. `include/hernesway/dev_pubkey.h` (kept from the
earlier bundles, with the same key bytes as the bundle's copy) is the public
half of the development signing key. No private key is in this repository;
the release firmware's production public keys are in
`src/activities/reader/HerneswayKeys.h`.

Provenance: see `PROVENANCE.md` (its `core/` paths are this folder; the
bundle's `wasm/`, `tests/`, `tools/` and `Makefile` are not vendored here, and
`include/hernesway/dev_pubkey.h` is original MIT code).
CRC-32, SHA-256/512 and raw inflate are written from their specifications;
Ed25519 verification is derived from TweetNaCl 20131229, which is public
domain. Everything else is original MIT code.

The vendored files are kept byte-identical to the bundle, so
`bin/clang-format-fix` skips this folder. The `library.json` version counts
hand-off bundles; the Core API version is `HW_CORE_VERSION` in `core.h`.
