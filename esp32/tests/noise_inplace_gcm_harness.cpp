// Normal exact in-place AES-GCM interoperability with the SDK's software PSA.
// Synthetic buffers only: no device, production key, or authentication bypass.
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>
#include <xplat/noise/core/PsaCryptoBackend.h>

using namespace musegadgets::noise::core;

int main() {
    PsaCryptoBackend backend;
    std::array<uint8_t, 32> key{};
    std::array<uint8_t, 12> nonce{};
    unsigned sequence = 0;
    for (size_t bytes : {0u, 1u, 15u, 16u, 1024u, 16408u}) {
        nonce[0] = static_cast<uint8_t>(++sequence);
        std::vector<uint8_t> plain(bytes), wire(bytes + CryptoBackend::kAes256GcmTagSize);
        for (size_t i = 0; i < bytes; ++i) plain[i] = static_cast<uint8_t>((i * 29 + sequence) & 255);
        assert(backend.Aes256GcmSeal(ConstByteSpan(key), ConstByteSpan(nonce), ConstByteSpan(),
            ConstByteSpan(plain.data(), plain.size()), ByteSpan(wire.data(), wire.size())).ok());
        assert(backend.Aes256GcmOpen(ConstByteSpan(key), ConstByteSpan(nonce), ConstByteSpan(),
            ConstByteSpan(wire.data(), wire.size()), ByteSpan(wire.data(), plain.size())).ok());
        for (size_t i = 0; i < bytes; ++i) assert(wire[i] == plain[i]);
    }
    std::puts("PASS normal in-place GCM using real SDK software PSA");
}
