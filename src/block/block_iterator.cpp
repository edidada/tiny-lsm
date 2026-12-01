#include "../../include/block/block_iterator.h"
#include "../../include/block/block.h"
#include <cstdint>
#include <memory>
#include <stdexcept>

class Block;

namespace tiny_lsm {
BlockIterator::BlockIterator(std::shared_ptr<Block> b, size_t index,
                             uint64_t tranc_id)
    : block(b), current_index(index), tranc_id_(tranc_id),
      cached_value(std::nullopt) {
  skip_by_tranc_id();
}

BlockIterator::BlockIterator(std::shared_ptr<Block> b, const std::string &key,
                             uint64_t tranc_id)
    : block(b), tranc_id_(tranc_id), cached_value(std::nullopt) {
  // 借助二分查找把迭代器直接定位到指定 key 的可见版本
  auto idx = block->get_idx_binary(key, tranc_id);
  current_index = idx.has_value() ? idx.value() : block->offsets.size();
}

// BlockIterator::BlockIterator(std::shared_ptr<Block> b, uint64_t tranc_id)
//     : block(b), current_index(0), tranc_id_(tranc_id),
//       cached_value(std::nullopt) {
//   skip_by_tranc_id();
// }

BlockIterator::pointer BlockIterator::operator->() const {
  update_current();
  return cached_value.has_value() ? &cached_value.value() : nullptr;
}

BlockIterator &BlockIterator::operator++() {
  if (block && current_index < block->size()) {
    auto prev_offset = block->get_offset_at(current_index);
    std::string prev_key = block->get_key_at(prev_offset);

    ++current_index;

    // 同一个 key 的多个事务版本在 block 中连续存放, 遍历时只保留最新可见的一个
    while (current_index < block->size()) {
      auto cur_offset = block->get_offset_at(current_index);
      if (block->get_key_at(cur_offset) != prev_key) {
        break;
      }
      ++current_index;
    }

    cached_value = std::nullopt;
    skip_by_tranc_id();
  }
  return *this;
}

bool BlockIterator::operator==(const BlockIterator &other) const {
  if (block == nullptr || other.block == nullptr) {
    return block == other.block;
  }
  return block == other.block && current_index == other.current_index;
}

bool BlockIterator::operator!=(const BlockIterator &other) const {
  return !(*this == other);
}

BlockIterator::value_type BlockIterator::operator*() const {
  if (!block || current_index >= block->size()) {
    throw std::out_of_range("BlockIterator out of range");
  }
  if (!cached_value.has_value()) {
    size_t offset = block->get_offset_at(current_index);
    cached_value =
        std::make_pair(block->get_key_at(offset), block->get_value_at(offset));
  }
  return *cached_value;
}

bool BlockIterator::is_end() { return current_index == block->offsets.size(); }

void BlockIterator::update_current() const {
  if (!cached_value.has_value() && block &&
      current_index < block->size()) {
    size_t offset = block->get_offset_at(current_index);
    cached_value =
        std::make_pair(block->get_key_at(offset), block->get_value_at(offset));
  }
}

void BlockIterator::skip_by_tranc_id() {
  if (tranc_id_ == 0 || !block) {
    cached_value = std::nullopt;
    return;
  }
  while (current_index < block->offsets.size()) {
    size_t offset = block->get_offset_at(current_index);
    if (block->get_tranc_id_at(offset) <= tranc_id_) {
      break;
    }
    ++current_index;
  }
  cached_value = std::nullopt;
}
} // namespace tiny_lsm
