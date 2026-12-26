// SHA-256 as in FIPS 180-4.
#include "digest.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace ax {

namespace {

constexpr size_t kBlock = 64;
constexpr size_t kLengthAt = kBlock - 8;  // where the padded message's length in bits goes

// The round constants: from the cube roots of the first 64 primes.
constexpr uint32_t kRound[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

// The functions of FIPS 180-4, section 4.1.2.
uint32_t big_sigma0(uint32_t x) { return std::rotr(x, 2) ^ std::rotr(x, 13) ^ std::rotr(x, 22); }
uint32_t big_sigma1(uint32_t x) { return std::rotr(x, 6) ^ std::rotr(x, 11) ^ std::rotr(x, 25); }
uint32_t small_sigma0(uint32_t x) { return std::rotr(x, 7) ^ std::rotr(x, 18) ^ x >> 3; }
uint32_t small_sigma1(uint32_t x) { return std::rotr(x, 17) ^ std::rotr(x, 19) ^ x >> 10; }
uint32_t choose(uint32_t x, uint32_t y, uint32_t z) { return (x & y) ^ (~x & z); }
uint32_t majority(uint32_t x, uint32_t y, uint32_t z) { return (x & y) ^ (x & z) ^ (y & z); }

uint32_t big_endian(const unsigned char* p) {
  uint32_t out = 0;
  for (int i = 0; i < 4; ++i) out = out << 8 | p[i];
  return out;
}

// Appends the low `bytes` bytes of `value`, the highest first.
void put_big_endian(std::string& out, uint64_t value, int bytes) {
  for (int shift = 8 * (bytes - 1); shift >= 0; shift -= 8) out.push_back(static_cast<char>(value >> shift));
}

}  // namespace

void Sha256::block(const unsigned char* data) {
  // The message schedule needs only its last 16 words.
  uint32_t w[16];
  auto [a, b, c, d, e, f, g, h] = state_;
  for (size_t i = 0; i < kBlock; ++i) {
    uint32_t& word = w[i % 16];
    if (i < 16) word = big_endian(data + 4 * i);
    else word += small_sigma0(w[(i + 1) % 16]) + w[(i + 9) % 16] + small_sigma1(w[(i + 14) % 16]);
    const uint32_t t1 = h + big_sigma1(e) + choose(e, f, g) + kRound[i] + word;
    const uint32_t t2 = big_sigma0(a) + majority(a, b, c);
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  const uint32_t mixed[8] = {a, b, c, d, e, f, g, h};
  for (size_t i = 0; i < 8; ++i) state_[i] += mixed[i];
}

void Sha256::update(std::string_view data) {
  bytes_ += data.size();
  while (!data.empty()) {
    const size_t n = std::min(data.size(), pending_.size() - used_);
    std::memcpy(pending_.data() + used_, data.data(), n);
    used_ += n;
    data.remove_prefix(n);
    if (used_ < pending_.size()) return;
    block(pending_.data());
    used_ = 0;
  }
}

std::string Sha256::finish() const {
  // A one bit, zeros up to the last 8 bytes of a block, then the length.
  std::string tail("\x80", 1);
  tail.append((kBlock + kLengthAt - (used_ + 1) % kBlock) % kBlock, '\0');
  put_big_endian(tail, bytes_ * 8, 8);
  Sha256 padded = *this;
  padded.update(tail);
  std::string out;
  for (const uint32_t x : padded.state_) put_big_endian(out, x, 4);
  return out;
}

std::string sha256(std::string_view data) {
  Sha256 digest;
  digest.update(data);
  return digest.finish();
}

}  // namespace ax
