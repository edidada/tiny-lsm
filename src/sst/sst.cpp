#include "../../include/sst/sst.h"
#include "../../include/config/config.h"
#include "../../include/consts.h"
#include "../../include/sst/sst_iterator.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>

namespace tiny_lsm {

// **************************************************
// SST
// **************************************************

std::shared_ptr<SST> SST::open(size_t sst_id, FileObj file,
                               std::shared_ptr<BlockCache> block_cache) {
  auto sst = std::make_shared<SST>();
  sst->sst_id = sst_id;
  sst->file = std::move(file);
  sst->block_cache = block_cache;

  size_t file_size = sst->file.size();
  // 文件尾部布局: meta_offset(4B) | bloom_offset(4B) | min_tranc(8B) | max_tranc(8B)
  if (file_size < sizeof(uint32_t) * 2 + sizeof(uint64_t) * 2) {
    throw std::runtime_error("Invalid SST file: too small");
  }

  // 1. 读取最大与最小事务 id
  auto max_tranc_id_bytes =
      sst->file.read_to_slice(file_size - sizeof(uint64_t), sizeof(uint64_t));
  memcpy(&sst->max_tranc_id_, max_tranc_id_bytes.data(), sizeof(uint64_t));

  auto min_tranc_id_bytes = sst->file.read_to_slice(
      file_size - sizeof(uint64_t) * 2, sizeof(uint64_t));
  memcpy(&sst->min_tranc_id_, min_tranc_id_bytes.data(), sizeof(uint64_t));

  // 2. 读取 metadata 和 bloom filter 的偏移量
  auto bloom_offset_bytes = sst->file.read_to_slice(
      file_size - sizeof(uint64_t) * 2 - sizeof(uint32_t), sizeof(uint32_t));
  memcpy(&sst->bloom_offset, bloom_offset_bytes.data(), sizeof(uint32_t));

  auto meta_offset_bytes = sst->file.read_to_slice(
      file_size - sizeof(uint64_t) * 2 - sizeof(uint32_t) * 2,
      sizeof(uint32_t));
  memcpy(&sst->meta_block_offset, meta_offset_bytes.data(), sizeof(uint32_t));

  // 3. 读取 bloom filter (存在 bloom_offset < 文件尾部起点 才表示有布隆过滤器)
  size_t tail_start = file_size - sizeof(uint64_t) * 2 - sizeof(uint32_t) * 2;
  if (sst->bloom_offset < tail_start &&
      sst->bloom_offset >= sst->meta_block_offset) {
    uint32_t bloom_size = static_cast<uint32_t>(tail_start - sst->bloom_offset);
    auto bloom_bytes = sst->file.read_to_slice(sst->bloom_offset, bloom_size);
    auto bloom = BloomFilter::decode(bloom_bytes);
    sst->bloom_filter = std::make_shared<BloomFilter>(std::move(bloom));
  }

  // 4. 读取并解码 metadata
  uint32_t meta_size = sst->bloom_offset - sst->meta_block_offset;
  if (meta_size == 0 || sst->meta_block_offset + meta_size > tail_start) {
    throw std::runtime_error("Invalid SST file: bad metadata range");
  }
  auto meta_bytes = sst->file.read_to_slice(sst->meta_block_offset, meta_size);
  sst->meta_entries = BlockMeta::decode_meta_from_slice(meta_bytes);

  // 5. 首尾 key
  if (!sst->meta_entries.empty()) {
    sst->first_key = sst->meta_entries.front().first_key;
    sst->last_key = sst->meta_entries.back().last_key;
  }

  return sst;
}

void SST::del_sst() { file.del_file(); }

std::shared_ptr<SST> SST::create_sst_with_meta_only(
    size_t sst_id, size_t file_size, const std::string &first_key,
    const std::string &last_key, std::shared_ptr<BlockCache> block_cache) {
  auto sst = std::make_shared<SST>();
  sst->file.set_size(file_size);
  sst->sst_id = sst_id;
  sst->first_key = first_key;
  sst->last_key = last_key;
  sst->meta_block_offset = 0;
  sst->block_cache = block_cache;

  return sst;
}

std::shared_ptr<Block> SST::read_block(size_t block_idx) {
  if (block_idx >= meta_entries.size()) {
    throw std::out_of_range("Block index out of range");
  }

  // 先查缓存
  if (block_cache != nullptr) {
    auto cached = block_cache->get(static_cast<int>(sst_id),
                                   static_cast<int>(block_idx));
    if (cached != nullptr) {
      return cached;
    }
  }

  const auto &meta = meta_entries[block_idx];
  size_t block_size = (block_idx + 1 < meta_entries.size())
                          ? meta_entries[block_idx + 1].offset - meta.offset
                          : meta_block_offset - meta.offset;

  auto block_data = file.read_to_slice(meta.offset, block_size);
  auto block = Block::decode(block_data, true);

  if (block_cache != nullptr) {
    block_cache->put(static_cast<int>(sst_id), static_cast<int>(block_idx),
                     block);
  }
  return block;
}

size_t SST::find_block_idx(const std::string &key) {
  // 先在布隆过滤器上快速排除
  if (bloom_filter != nullptr && !bloom_filter->possibly_contains(key)) {
    return static_cast<size_t>(-1);
  }

  // metadata 按 first_key 有序, 二分查找第一个 last_key >= key 的 block
  size_t left = 0;
  size_t right = meta_entries.size();
  while (left < right) {
    size_t mid = left + (right - left) / 2;
    if (key > meta_entries[mid].last_key) {
      left = mid + 1;
    } else if (key < meta_entries[mid].first_key) {
      right = mid;
    } else {
      return mid;
    }
  }

  if (left >= meta_entries.size()) {
    return static_cast<size_t>(-1);
  }
  return left;
}

SstIterator SST::get(const std::string &key, uint64_t tranc_id) {
  if (meta_entries.empty() || key < first_key || key > last_key) {
    return this->end();
  }
  if (bloom_filter != nullptr && !bloom_filter->possibly_contains(key)) {
    return this->end();
  }
  return SstIterator(shared_from_this(), key, tranc_id);
}

size_t SST::num_blocks() const { return meta_entries.size(); }

std::string SST::get_first_key() const { return first_key; }

std::string SST::get_last_key() const { return last_key; }

size_t SST::sst_size() const { return file.size(); }

size_t SST::get_sst_id() const { return sst_id; }

SstIterator SST::begin(uint64_t tranc_id) {
  return SstIterator(shared_from_this(), tranc_id);
}

SstIterator SST::end() {
  SstIterator res(shared_from_this(), 0);
  res.m_block_idx = meta_entries.size();
  res.m_block_it = nullptr;
  return res;
}

std::pair<uint64_t, uint64_t> SST::get_tranc_id_range() const {
  return std::make_pair(min_tranc_id_, max_tranc_id_);
}

// **************************************************
// SSTBuilder
// **************************************************

SSTBuilder::SSTBuilder(size_t block_size, bool has_bloom) : block(block_size) {
  // 初始化第一个block
  if (has_bloom) {
    bloom_filter = std::make_shared<BloomFilter>(
        TomlConfig::getInstance().getBloomFilterExpectedSize(),
        TomlConfig::getInstance().getBloomFilterExpectedErrorRate());
  }
  meta_entries.clear();
  data.clear();
  first_key.clear();
  last_key.clear();
}

void SSTBuilder::add(const std::string &key, const std::string &value,
                     uint64_t tranc_id) {
  // 记录第一个key
  if (first_key.empty()) {
    first_key = key;
  }

  if (bloom_filter != nullptr) {
    bloom_filter->add(key);
  }

  max_tranc_id_ = std::max(max_tranc_id_, tranc_id);
  min_tranc_id_ = std::min(min_tranc_id_, tranc_id);

  // 同一个 key 的多个版本不能跨 block 存放
  bool force_write = (key == last_key);

  if (block.add_entry(key, value, tranc_id, force_write)) {
    last_key = key;
    return;
  }

  // 当前 block 写满, 先落盘再写入新 block
  finish_block();
  block.add_entry(key, value, tranc_id, false);
  first_key = key;
  last_key = key;
}

size_t SSTBuilder::estimated_size() const { return data.size(); }

void SSTBuilder::finish_block() {
  // 落盘后必须重置 block, 否则同一批数据会被重复编码进文件
  auto old_block = std::move(this->block);
  auto encoded_block = old_block.encode();

  meta_entries.emplace_back(data.size(), first_key, last_key);

  // 每个 block 后面紧跟 4 字节哈希, 用于读取时校验
  auto block_hash = static_cast<uint32_t>(std::hash<std::string_view>{}(
      std::string_view(reinterpret_cast<const char *>(encoded_block.data()),
                       encoded_block.size())));

  data.insert(data.end(), encoded_block.begin(), encoded_block.end());
  size_t hash_pos = data.size();
  data.resize(hash_pos + sizeof(uint32_t));
  memcpy(data.data() + hash_pos, &block_hash, sizeof(uint32_t));
}

std::shared_ptr<SST>
SSTBuilder::build(size_t sst_id, const std::string &path,
                  std::shared_ptr<BlockCache> block_cache) {
  if (!block.is_empty()) {
    finish_block();
  }

  if (meta_entries.empty()) {
    throw std::runtime_error("Cannot build empty SST");
  }

  std::vector<uint8_t> meta_block;
  BlockMeta::encode_meta_to_slice(meta_entries, meta_block);

  uint32_t meta_offset = static_cast<uint32_t>(data.size());
  std::vector<uint8_t> file_content = std::move(data);

  // 1. metadata
  file_content.insert(file_content.end(), meta_block.begin(), meta_block.end());

  // 2. bloom filter
  uint32_t bloom_offset = static_cast<uint32_t>(file_content.size());
  if (bloom_filter != nullptr) {
    auto bf_data = bloom_filter->encode();
    file_content.insert(file_content.end(), bf_data.begin(), bf_data.end());
  }

  // 3. 尾部固定区域: meta_offset | bloom_offset | min_tranc_id | max_tranc_id
  size_t extra_len = sizeof(uint32_t) * 2 + sizeof(uint64_t) * 2;
  file_content.resize(file_content.size() + extra_len);
  uint8_t *tail = file_content.data() + file_content.size() - extra_len;

  memcpy(tail, &meta_offset, sizeof(uint32_t));
  memcpy(tail + sizeof(uint32_t), &bloom_offset, sizeof(uint32_t));
  memcpy(tail + sizeof(uint32_t) * 2, &min_tranc_id_, sizeof(uint64_t));
  memcpy(tail + sizeof(uint32_t) * 2 + sizeof(uint64_t), &max_tranc_id_,
         sizeof(uint64_t));

  FileObj file = FileObj::create_and_write(path, file_content);

  auto res = std::make_shared<SST>();
  res->sst_id = sst_id;
  res->file = std::move(file);
  res->first_key = meta_entries.front().first_key;
  res->last_key = meta_entries.back().last_key;
  res->meta_block_offset = meta_offset;
  res->bloom_filter = this->bloom_filter;
  res->bloom_offset = bloom_offset;
  res->meta_entries = std::move(meta_entries);
  res->block_cache = block_cache;
  res->max_tranc_id_ = max_tranc_id_;
  res->min_tranc_id_ = min_tranc_id_;

  return res;
}
} // namespace tiny_lsm
