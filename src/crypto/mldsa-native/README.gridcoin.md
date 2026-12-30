# mldsa-native in the Gridcoin tree

ML-DSA (FIPS 204) from the Post-Quantum Cryptography Alliance's `mldsa-native`.

- Source: https://github.com/pq-code-package/mldsa-native, tag `v2.1.0` (2026-11-26).
- Archive: `mldsa-native-v2.1.0.tar.gz`, SHA-256
  `6983c47f9df878dc327d09bf512ccbf092b8077f8dcde8c7c4c43935f5220a5f`.
- Licence: Apache-2.0 OR ISC OR MIT (`LICENSE`; some files state their own).
- Copied: the archive's `mldsa/` directory (`mldsa_native.c`, `mldsa_native.h`, `mldsa_native_config.h`,
  `src/`) and `LICENSE`, unmodified.
- Not copied: `mldsa/src/native/` and `mldsa/src/fips202/native/` (the assembly and intrinsics backends),
  `mldsa/mldsa_native_asm.S`, and everything outside `mldsa/`. The build uses the portable C backend, and
  the single compilation unit includes the backends only when their options are set.

The build (`../CMakeLists.txt`) compiles `mldsa/mldsa_native.c` once, with the parameter set fixed at 44,
the exported names prefixed `mldsa`, and the randomized functions left out, so the library asks for no
random bytes of its own.

ML-DSA hashes with SHAKE, for which this tree has no accelerated code, so the library uses its own.

This import is for tests and timing. The node library links it, for the dispatcher over every signature
scheme (`src/sigscheme.h`), but no chain's schedule has a row for it, so the node neither signs nor judges
with it.
