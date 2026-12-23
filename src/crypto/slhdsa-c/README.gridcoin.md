# slhdsa-c in the Gridcoin tree

SLH-DSA (FIPS 205) from the Post-Quantum Cryptography Alliance's `slhdsa-c`.

- Source: https://github.com/pq-code-package/slhdsa-c, branch `main` at commit
  `4d41884ab277ad7511fdc54123744a565b79b9a1` (2026-12-06). The project has made no release.
- Archive: `slhdsa-c-main.tar.gz`, SHA-256
  `a0cc4d1ea1a3ba539e68d42b6bd35c704476358d1fc80ea6d3a6a896c41e4f79`.
- Licence: Apache-2.0 OR ISC OR MIT (`LICENSE`).
- Copied: the library's C sources and headers from the top of the archive, and `LICENSE`. Not copied: its
  build files, tests, proofs and scripts.

Upstream's own notice, from its README: "slhdsa-c is work in progress. WE DO NOT CURRENTLY RECOMMEND
RELYING ON THIS LIBRARY IN A PRODUCTION ENVIRONMENT OR TO PROTECT ANY SENSITIVE DATA." This import is for
tests and timing. The node library links it, for the dispatcher over every signature scheme
(`src/sigscheme.h`), but no chain's schedule has a row for it, so the node neither signs nor judges with it.

## The one local change

`sha2_256.c`, line 34: the definition of the library's SHA-256 block function is renamed.

```diff
-void sha2_256_compress(void *v)
+void sha2_256_compress_ref(void *v)
```

Every SHA-256 block the library computes goes through `sha2_256_compress()`. With the definition renamed,
that name is supplied by `../slhdsa_sha256.cpp`, which runs the node's own SHA-256 compression function
(`SHA256Transform()` in `../sha256.h`, the one `SHA256AutoDetect()` selects for the processor). The
library's plain C function stays here as `sha2_256_compress_ref()`, the reference: `src/test/pqsig_tests.cpp`
checks the two against each other block by block, and checks that whole keys and signatures are the same
bytes either way.

To update: copy the same files from the new archive, make the same one-line change, record the commit and
the archive's hash here, and run the `pqsig_tests` suite.
