// Link test: one program that links both svkt::svkt and svkt::reader. Both static libraries contain the same objects
// (src/common/svkt/auth.cpp and the vendored Monocypher, third_party/monocypher); the linker must take them from one
// archive without duplicate definitions (design: "Both libraries in one program"). Built twice, once with each
// library first on the link line. Exit code 0 = linked and the shared code works.
#include <svkt/svkt.hpp>
#include <svkt/reader/connection.hpp>

#include "svkt/auth.hpp"

#include <cstdio>
#include <cstring>

int main() {
    // A symbol of each library, so both archives are searched.
    if (svkt::is_active()) {
        std::fprintf(stderr, "svkt is active without init()\n");
        return 1;
    }
    svkt::reader::ConnectionOptions o;
    if (!svkt::reader::parse_endpoint("127.0.0.1:47474", o)) {
        std::fprintf(stderr, "parse_endpoint failed\n");
        return 1;
    }
    // The shared code: SHA-512 and the RFC 8032 7.1 TEST 1 signature (empty message) through Monocypher.
    const svkt::auth::Digest64 d = svkt::auth::digest("abc");
    if (d[0] != 0xdd || d[1] != 0xaf || d[63] != 0x9f) {
        std::fprintf(stderr, "SHA-512 mismatch\n");
        return 1;
    }
    const svkt::auth::Key32 seed = {0x9d, 0x61, 0xb1, 0x9d, 0xef, 0xfd, 0x5a, 0x60, 0xba, 0x84, 0x4a,
                                    0xf4, 0x92, 0xec, 0x2c, 0xc4, 0x44, 0x49, 0xc5, 0x69, 0x7b, 0x32,
                                    0x69, 0x19, 0x70, 0x3b, 0xac, 0x03, 0x1c, 0xae, 0x7f, 0x60};
    svkt::auth::Key32 pk{};
    svkt::auth::ed25519_public_key(seed, pk);
    svkt::auth::Sig64 sig{};
    svkt::auth::ed25519_sign(seed, nullptr, 0, sig);
    if (pk[0] != 0xd7 || pk[31] != 0x1a || sig[0] != 0xe5 || sig[63] != 0x0b ||
        !svkt::auth::ed25519_verify(pk, nullptr, 0, sig)) {
        std::fprintf(stderr, "Ed25519 mismatch\n");
        return 1;
    }
    std::printf("svkt and svkt_reader linked together; shared auth code ok\n");
    return 0;
}
