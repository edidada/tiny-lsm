// include/utils/bloom_filter.cpp

#include "../..//include/utils/bloom_filter.h"
#include <cstring>
#include <functional>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>

namespace tiny_lsm {

BloomFilter::BloomFilter() {};

// 构造函数，初始化布隆过滤器
// expected_elements: 预期插入的元素数量
// false_positive_rate: 允许的假阳性率
BloomFilter::BloomFilter(size_t expected_elements, double false_positive_rate)
    : expected_elements_(expected_elements),
      false_positive_rate_(false_positive_rate) {
  // 最优位数组长度: m = -n * ln(p) / (ln2)^2
  double m = -static_cast<double>(expected_elements) *
             std::log(false_positive_rate) / std::pow(std::log(2.0), 2);
  num_bits_ = static_cast<size_t>(std::ceil(m));
  if (num_bits_ == 0) {
    num_bits_ = 1;
  }

  // 最优哈希函数个数: k = (m / n) * ln2
  num_hashes_ =
      static_cast<size_t>(std::ceil(m / expected_elements * std::log(2.0)));
  if (num_hashes_ == 0) {
    num_hashes_ = 1;
  }

  bits_.assign(num_bits_, false);
}

BloomFilter::BloomFilter(size_t expected_elements, double false_positive_rate,
                         size_t num_bits)
    : expected_elements_(expected_elements),
      false_positive_rate_(false_positive_rate), num_bits_(num_bits) {
  // 解码时位数组长度已知, 按同样的公式推导哈希函数个数
  num_hashes_ = static_cast<size_t>(std::ceil(
      static_cast<double>(num_bits_) / expected_elements * std::log(2.0)));
  if (num_hashes_ == 0) {
    num_hashes_ = 1;
  }
  bits_.assign(num_bits_, false);
}

void BloomFilter::add(const std::string &key) {
  for (size_t i = 0; i < num_hashes_; ++i) {
    bits_[hash(key, i)] = true;
  }
}

//  如果key可能存在于布隆过滤器中，返回true；否则返回false
bool BloomFilter::possibly_contains(const std::string &key) const {
  if (num_bits_ == 0 || bits_.empty()) {
    return false;
  }
  for (size_t i = 0; i < num_hashes_; ++i) {
    if (!bits_[hash(key, i)]) {
      return false;
    }
  }
  return true;
}

// 清空布隆过滤器
void BloomFilter::clear() { bits_.assign(bits_.size(), false); }

size_t BloomFilter::hash1(const std::string &key) const {
  std::hash<std::string> hasher;
  return hasher(key);
}

size_t BloomFilter::hash2(const std::string &key) const {
  std::hash<std::string> hasher;
  return hasher(key + "salt");
}

size_t BloomFilter::hash(const std::string &key, size_t idx) const {
  // 用 double hashing 派生第 idx 个哈希函数
  auto h1 = hash1(key);
  auto h2 = hash2(key);
  return (h1 + idx * h2) % num_bits_;
}

// 编码布隆过滤器为 std::vector<uint8_t>
std::vector<uint8_t> BloomFilter::encode() {
  std::vector<uint8_t> data;
  auto append = [&data](const void *src, size_t len) {
    const uint8_t *p = reinterpret_cast<const uint8_t *>(src);
    data.insert(data.end(), p, p + len);
  };

  append(&expected_elements_, sizeof(expected_elements_));
  append(&false_positive_rate_, sizeof(false_positive_rate_));
  append(&num_bits_, sizeof(num_bits_));
  append(&num_hashes_, sizeof(num_hashes_));

  size_t num_bytes = (num_bits_ + 7) / 8;
  for (size_t i = 0; i < num_bytes; ++i) {
    uint8_t byte = 0;
    for (size_t j = 0; j < 8; ++j) {
      size_t bit = i * 8 + j;
      if (bit < num_bits_ && bits_[bit]) {
        byte |= static_cast<uint8_t>(1u << j);
      }
    }
    data.push_back(byte);
  }

  return data;
}

// 从 std::vector<uint8_t> 解码布隆过滤器
BloomFilter BloomFilter::decode(const std::vector<uint8_t> &data) {
  BloomFilter bf;
  size_t index = 0;
  auto read = [&data, &index](void *dst, size_t len) {
    if (index + len > data.size()) {
      throw std::runtime_error("BloomFilter data truncated");
    }
    std::memcpy(dst, data.data() + index, len);
    index += len;
  };

  read(&bf.expected_elements_, sizeof(bf.expected_elements_));
  read(&bf.false_positive_rate_, sizeof(bf.false_positive_rate_));
  read(&bf.num_bits_, sizeof(bf.num_bits_));
  read(&bf.num_hashes_, sizeof(bf.num_hashes_));

  bf.bits_.assign(bf.num_bits_, false);
  size_t num_bytes = (bf.num_bits_ + 7) / 8;
  for (size_t i = 0; i < num_bytes; ++i) {
    uint8_t byte = 0;
    read(&byte, sizeof(byte));
    for (size_t j = 0; j < 8; ++j) {
      size_t bit = i * 8 + j;
      if (bit < bf.num_bits_ && ((byte >> j) & 1)) {
        bf.bits_[bit] = true;
      }
    }
  }
  return bf;
}
} // namespace tiny_lsm
