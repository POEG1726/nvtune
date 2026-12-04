// SHA-256 (reporting) and SHA-384 (VBIOS object/directory digests), FIPS 180-4.
// Plain C++ so the VBIOS code stays platform independent and unit-testable.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace nvtune {

std::array<uint8_t, 32> sha256(const uint8_t* data, size_t len);
std::array<uint8_t, 48> sha384(const uint8_t* data, size_t len);

template <size_t N>
std::string toHex(const std::array<uint8_t, N>& d) {
    static const char* kHex = "0123456789abcdef";
    std::string s;
    s.reserve(N * 2);
    for (uint8_t b : d) {
        s.push_back(kHex[b >> 4]);
        s.push_back(kHex[b & 15]);
    }
    return s;
}

std::string sha256Hex(const uint8_t* data, size_t len);

}  // namespace nvtune
