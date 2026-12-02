# Monocypher 4.0.2 (vendored)

[Monocypher](https://monocypher.org) by Loup Vaillant and contributors: a small cryptographic library without
dependencies and without heap allocation. SVKT uses its Ed25519 (RFC 8032, SHA-512) signatures, SHA-512 and the
constant-time comparison for the optional consumer authentication (`src/common/svkt/auth.cpp`, PROTOCOL 3.3).

Licence: dual BSD-2-Clause or CC0-1.0 (`LICENCE.md`, from the release archive); SVKT uses it under
**BSD-2-Clause**. The notice is reproduced in `THIRD_PARTY_NOTICES.md`.

## Files

Taken **unmodified** from the release archive `monocypher-4.0.2.tar.gz` (the two `optional/` files are flattened
into this directory; their `#include "monocypher.h"` works unchanged):

| file | SHA-256 |
|---|---|
| `monocypher.c` | `afe2b098c8569577a84488e0b98d276d1fba6506adea68bb9241a52111734c59` |
| `monocypher.h` | `f78bb31255cfb7beba66afd2137f5194c8a025cf40488b6cc1e295234d43f374` |
| `monocypher-ed25519.c` | `7c9b16056cbd27521919e8a6f56a228808b9e718afc42e3d33f28c08e5abdee2` |
| `monocypher-ed25519.h` | `bd546edcd468d64e28caa3dbf4b1d6bfad7435c0ce994723fd81aae26405121b` |
| `LICENCE.md` | `5f8360e4c06ddcc584bdb4b210c6af824c4bb301e6a9a521869b6d90795ca4b3` |

`src/monocypher.c`, `src/monocypher.h`, `src/optional/monocypher-ed25519.c`, `src/optional/monocypher-ed25519.h`
and `LICENCE.md` of the archive. The ctest `svkt_third_party_hashes` (`check_hashes.cmake`) recomputes these values
and compares them with this table. `.gitattributes` marks `third_party/**` as `-text`, so a checkout keeps the
bytes (LF line ends) on every platform.

Ours (not from upstream): this `README.md`, `CMakeLists.txt`, `check_hashes.cmake`, `.clang-format`.

## Where it came from and what was verified (2026-12-02)

* Archive: <https://monocypher.org/download/monocypher-4.0.2.tar.gz>, 939 996 bytes,
  SHA-256 `38d07179738c0c90677dba3ceb7a7b8496bcfea758ba1a53e803fed30ae0879c`,
  SHA-512 `bf275d4c53ff94af6cdc723a4e002e9f080f4d1436c86c76bb37870b34807f1d7b32331d8ff8a1aeb369e946f3769021e03e63efac25b82efc5abf54dc084714`.
* The SHA-512 equals the checksum the project publishes next to the archive
  (<https://monocypher.org/download/monocypher-4.0.2.tar.gz.sha512>), and its BLAKE2b-512 equals the published
  `monocypher-4.0.2.tar.gz.blake2b`. Both checksum files come from the same server as the archive, so as a second,
  independent source the four source files were compared with the git tag `4.0.2` of
  <https://github.com/LoupVaillant/Monocypher> (GitHub's tag archive): identical except the first line, which the
  release script fills in (`// Monocypher version 4.0.2` instead of `// Monocypher version __git__`). The
  `LICENCE.md` of the tag additionally has a note on `tests/externals/`, which the release archive does not contain.
* Facts the SVKT design relies on, checked in these files (not from memory):
  * `crypto_eddsa_check_equation` (`monocypher.c`) refuses an `A` or `R` that does not decode and `S >= L`
    (`is_above_l`), accepts non-canonical encodings of `A` and `R` (`y` is read with the top bit masked and reduced
    mod p; `x = 0` with the sign bit set is taken as `x = 0`), and accepts iff `[8]([S]B - [k]A - R)` is the
    identity (cofactored; three doublings before the comparison). `crypto_ed25519_check`
    (`monocypher-ed25519.c`) computes `k = SHA-512(R . A . M) mod L` and calls it.
  * `crypto_ed25519_key_pair` copies its `seed` argument and then wipes it (`crypto_wipe(seed, 32)`); SVKT's
    wrappers therefore pass a copy.
  * `monocypher.h`, `monocypher-ed25519.h` and both `.c` files wrap everything in `namespace
    MONOCYPHER_CPP_NAMESPACE` when that macro is defined (instead of `extern "C"`).

## Why it is compiled as C++ in a namespace

The `svkt` library is linked into arbitrary applications, some of which may link their own Monocypher (perhaps
3.x, whose functions have the same names and a different ABI). `CMakeLists.txt` compiles both `.c` files as C++
with `MONOCYPHER_CPP_NAMESPACE=svkt_mc` and `auth.cpp` defines the same macro before it includes the headers, so
every symbol is `svkt_mc::crypto_...` (C++-mangled). `docker/ci.sh` checks that `libsvkt.a` and
`libsvkt_reader.a` define no unmangled `crypto_` symbol.

Both libraries contain the same objects. A linker takes an archive member only to resolve an undefined symbol, so
a program that links both takes them from one archive (no duplicate definitions); only linking both archives
whole (`--whole-archive`, `/WHOLEARCHIVE`) would give duplicates.

## Audit status

Cure53 audited Monocypher 3.1 (June 2020). The EdDSA verification was rewritten in 4.0 (the cofactored equation
above), so the verification code used here is **not** the audited code.

## Updating

1. Download the new release archive from <https://monocypher.org/download/> and check it against the published
   `.sha512`; compare the four source files with the release's git tag.
2. Replace the four files and `LICENCE.md` (unmodified), update the table above and this section.
3. Check the facts listed above again in the new source; `tests/client/test_auth_crypto.cpp` and the shared edge
   vectors (`tests/common/ed25519_vectors.txt`) must pass unchanged.
4. Build with all compilers of the CI (the files must still compile as C++) and run the Docker CI (symbol check).
