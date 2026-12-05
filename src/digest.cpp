#include "digest.hpp"

#include <cstdint>
#include <cstring>
#include <algorithm>

namespace ax {

void Sha256::block(const unsigned char* data) {
  static const uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
      0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
      0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
      0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
      0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
      0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  auto rot = [](uint32_t x, int n) { return x >> n | x << (32 - n); };
  uint32_t w[64];
  for (size_t i = 0; i < 16; ++i) {
    w[i] = 0;
    for (size_t j = 0; j < 4; ++j) w[i] = w[i] << 8 | data[i * 4 + j];
  }
  for (size_t i = 16; i < 64; ++i)
    w[i] = w[i - 16] + (rot(w[i - 15], 7) ^ rot(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] +
           (rot(w[i - 2], 17) ^ rot(w[i - 2], 19) ^ w[i - 2] >> 10);
  uint32_t v[8];
  std::memcpy(v, state_.data(), sizeof v);
  for (size_t i = 0; i < 64; ++i) {
    const uint32_t t1 = v[7] + (rot(v[4], 6) ^ rot(v[4], 11) ^ rot(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
    const uint32_t t2 = (rot(v[0], 2) ^ rot(v[0], 13) ^ rot(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
    std::memmove(v + 1, v, 7 * sizeof v[0]);
    v[4] += t1;
    v[0] = t1 + t2;
  }
  for (size_t i = 0; i < 8; ++i) state_[i] += v[i];
}

void Sha256::update(std::string_view data) {
  bytes_ += data.size();
  while (!data.empty()) {
    const size_t n = std::min(data.size(), pending_.size() - used_);
    std::memcpy(pending_.data() + used_, data.data(), n);
    used_ += n;
    data.remove_prefix(n);
    if (used_ == pending_.size()) { block(pending_.data()); used_ = 0; }
  }
}

std::string Sha256::finish() const {
  Sha256 result = *this;
  const uint64_t bits = bytes_ * 8;
  result.update(std::string_view("\x80", 1));
  while (result.used_ != 56) result.update(std::string_view("\0", 1));
  char length[8];
  for (int i = 0; i < 8; ++i) length[i] = static_cast<char>(bits >> (8 * (7 - i)) & 0xff);
  result.update(std::string_view(length, 8));
  std::string out;
  for (uint32_t x : result.state_)
    for (int i = 3; i >= 0; --i) out.push_back(static_cast<char>(x >> (8 * i) & 0xFF));
  return out;
}

std::string sha256(std::string_view data) {
  Sha256 digest;
  digest.update(data);
  return digest.finish();
}

}  // namespace ax
