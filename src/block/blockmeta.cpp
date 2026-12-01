#include "../../include/block/blockmeta.h"
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string_view>

namespace tiny_lsm {
BlockMeta::BlockMeta() : offset(0), first_key(""), last_key("") {}

BlockMeta::BlockMeta(size_t offset, const std::string &first_key,
                     const std::string &last_key)
    : offset(offset), first_key(first_key), last_key(last_key) {}

void BlockMeta::encode_meta_to_slice(std::vector<BlockMeta> &meta_entries,
                                     std::vector<uint8_t> &metadata) {
  // 布局: num_entries(4B) | (offset(4B) | first_key_len(2B) | first_key |
  //       last_key_len(2B) | last_key)* | hash(4B)
  uint32_t num_entries = static_cast<uint32_t>(meta_entries.size());
  size_t total_size = sizeof(uint32_t) + sizeof(uint32_t); // 头部与 hash
  for (const auto &meta : meta_entries) {
    total_size += sizeof(uint32_t) + sizeof(uint16_t) + meta.first_key.size() +
                  sizeof(uint16_t) + meta.last_key.size();
  }

  metadata.resize(total_size);
  uint8_t *ptr = metadata.data();

  memcpy(ptr, &num_entries, sizeof(uint32_t));
  ptr += sizeof(uint32_t);

  for (const auto &meta : meta_entries) {
    uint32_t offset32 = static_cast<uint32_t>(meta.offset);
    memcpy(ptr, &offset32, sizeof(uint32_t));
    ptr += sizeof(uint32_t);

    uint16_t first_key_len = static_cast<uint16_t>(meta.first_key.size());
    memcpy(ptr, &first_key_len, sizeof(uint16_t));
    ptr += sizeof(uint16_t);
    if (first_key_len != 0) {
      memcpy(ptr, meta.first_key.data(), first_key_len);
      ptr += first_key_len;
    }

    uint16_t last_key_len = static_cast<uint16_t>(meta.last_key.size());
    memcpy(ptr, &last_key_len, sizeof(uint16_t));
    ptr += sizeof(uint16_t);
    if (last_key_len != 0) {
      memcpy(ptr, meta.last_key.data(), last_key_len);
      ptr += last_key_len;
    }
  }

  // hash 只覆盖 num_entries 之后的数组部分
  size_t hash_data_len = static_cast<size_t>(ptr - (metadata.data() + sizeof(uint32_t)));
  uint32_t hash = static_cast<uint32_t>(std::hash<std::string_view>{}(
      std::string_view(reinterpret_cast<const char *>(metadata.data() +
                                                      sizeof(uint32_t)),
                       hash_data_len)));
  memcpy(ptr, &hash, sizeof(uint32_t));
}

std::vector<BlockMeta>
BlockMeta::decode_meta_from_slice(const std::vector<uint8_t> &metadata) {
  std::vector<BlockMeta> meta_entries;
  if (metadata.size() < sizeof(uint32_t) * 2) {
    throw std::runtime_error("Metadata too small");
  }

  uint32_t num_entries = 0;
  const uint8_t *ptr = metadata.data();
  memcpy(&num_entries, ptr, sizeof(uint32_t));
  ptr += sizeof(uint32_t);

  const uint8_t *hash_pos = metadata.data() + metadata.size() - sizeof(uint32_t);

  meta_entries.reserve(num_entries);
  for (uint32_t i = 0; i < num_entries; ++i) {
    if (static_cast<size_t>(hash_pos - ptr) < sizeof(uint32_t) + sizeof(uint16_t)) {
      throw std::runtime_error("Metadata truncated");
    }

    BlockMeta meta;
    uint32_t offset32 = 0;
    memcpy(&offset32, ptr, sizeof(uint32_t));
    meta.offset = offset32;
    ptr += sizeof(uint32_t);

    uint16_t first_key_len = 0;
    memcpy(&first_key_len, ptr, sizeof(uint16_t));
    ptr += sizeof(uint16_t);
    if (ptr + first_key_len > hash_pos) {
      throw std::runtime_error("Metadata truncated at first_key");
    }
    meta.first_key.assign(reinterpret_cast<const char *>(ptr), first_key_len);
    ptr += first_key_len;

    uint16_t last_key_len = 0;
    memcpy(&last_key_len, ptr, sizeof(uint16_t));
    ptr += sizeof(uint16_t);
    if (ptr + last_key_len > hash_pos) {
      throw std::runtime_error("Metadata truncated at last_key");
    }
    meta.last_key.assign(reinterpret_cast<const char *>(ptr), last_key_len);
    ptr += last_key_len;

    meta_entries.push_back(meta);
  }

  uint32_t stored_hash = 0;
  memcpy(&stored_hash, ptr, sizeof(uint32_t));

  size_t hash_data_len =
      static_cast<size_t>(ptr - (metadata.data() + sizeof(uint32_t)));
  uint32_t computed_hash = static_cast<uint32_t>(std::hash<std::string_view>{}(
      std::string_view(reinterpret_cast<const char *>(metadata.data() +
                                                      sizeof(uint32_t)),
                       hash_data_len)));

  if (stored_hash != computed_hash) {
    throw std::runtime_error("Metadata hash mismatch");
  }

  return meta_entries;
}
} // namespace tiny_lsm
