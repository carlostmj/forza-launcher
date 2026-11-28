#pragma once

#include <cstddef>
#include <cstdint>

namespace x360 {

/// Decrypts `len` bytes (must be a multiple of 16) in-place using AES-128-CBC.
void aes128_cbc_decrypt_inplace(const uint8_t key[16], const uint8_t iv[16], uint8_t* data, size_t len);

} // namespace x360
