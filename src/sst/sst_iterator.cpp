#include "../../include/sst/sst_iterator.h"
#include "../../include/sst/sst.h"
#include <cstddef>
#include <optional>
#include <stdexcept>

namespace tiny_lsm {

// predicate返回值:
//   0: 谓词
//   >0: 不满足谓词, 需要向右移动
//   <0: 不满足谓词, 需要向左移动
std::optional<std::pair<SstIterator, SstIterator>> sst_iters_monotony_predicate(
    std::shared_ptr<SST> sst, uint64_t tranc_id,
    std::function<int(const std::string &)> predicate) {
  std::optional<SstIterator> final_begin;
  std::optional<SstIterator> final_end;
  bool end_inside_block = false;

  // 逐个 block 判断是否与谓词区间相交, 命中则在其内部二分
  for (size_t block_idx = 0; block_idx < sst->meta_entries.size();
       ++block_idx) {
    const BlockMeta &meta = sst->meta_entries[block_idx];
    if (predicate(meta.first_key) < 0) {
      break; // 后续 block 都位于区间右侧
    }
    if (predicate(meta.last_key) > 0) {
      continue; // 该 block 都位于区间左侧
    }

    auto block = sst->read_block(block_idx);
    auto result = block->get_monotony_predicate_iters(tranc_id, predicate);
    if (!result.has_value()) {
      continue;
    }

    auto [local_begin, local_end] = result.value();
    if (!final_begin.has_value()) {
      SstIterator begin_it(sst, tranc_id);
      begin_it.set_block_idx(block_idx);
      begin_it.set_block_it(local_begin);
      final_begin = begin_it;
    }

    if (!local_end->is_end()) {
      // 区间在这个 block 内结束
      SstIterator end_it(sst, tranc_id);
      end_it.set_block_idx(block_idx);
      end_it.set_block_it(local_end);
      final_end = end_it;
      end_inside_block = true;
      break;
    }
  }

  if (!final_begin.has_value()) {
    return std::nullopt;
  }
  if (!end_inside_block) {
    // 区间一直延续到 sst 末尾
    final_end = sst->end();
  }
  return std::make_pair(final_begin.value(), final_end.value());
}

SstIterator::SstIterator(std::shared_ptr<SST> sst, uint64_t tranc_id)
    : m_sst(sst), m_block_idx(0), m_block_it(nullptr), max_tranc_id_(tranc_id) {
  if (m_sst) {
    seek_first();
  }
}

SstIterator::SstIterator(std::shared_ptr<SST> sst, const std::string &key,
                         uint64_t tranc_id)
    : m_sst(sst), m_block_idx(0), m_block_it(nullptr), max_tranc_id_(tranc_id) {
  if (m_sst) {
    seek(key);
  }
}

void SstIterator::set_block_idx(size_t idx) { m_block_idx = idx; }
void SstIterator::set_block_it(std::shared_ptr<BlockIterator> it) {
  m_block_it = it;
}

void SstIterator::seek_first() {
  if (!m_sst || m_sst->num_blocks() == 0) {
    m_block_it = nullptr;
    return;
  }
  m_block_idx = 0;
  auto block = m_sst->read_block(0);
  m_block_it = std::make_shared<BlockIterator>(block, 0, max_tranc_id_);
  if (m_block_it->is_end()) {
    // 第一个 block 中的记录都不可见, 继续向后找
    operator++();
  }
}

void SstIterator::seek(const std::string &key) {
  if (!m_sst) {
    m_block_it = nullptr;
    return;
  }

  size_t idx = m_sst->find_block_idx(key);
  if (m_sst->num_blocks() == 0 || idx >= m_sst->num_blocks()) {
    m_block_idx = m_sst->num_blocks();
    m_block_it = nullptr;
    return;
  }

  m_block_idx = idx;
  auto block = m_sst->read_block(idx);
  m_block_it = std::make_shared<BlockIterator>(block, key, max_tranc_id_);
  if (m_block_it->is_end()) {
    // 该 block 中不存在目标 key 之后的内容, 直接视为 end
    m_block_idx = m_sst->num_blocks();
    m_block_it = nullptr;
  }
}

std::string SstIterator::key() {
  if (!m_block_it) {
    throw std::runtime_error("Iterator is invalid");
  }
  return (*m_block_it)->first;
}

std::string SstIterator::value() {
  if (!m_block_it) {
    throw std::runtime_error("Iterator is invalid");
  }
  return (*m_block_it)->second;
}

BaseIterator &SstIterator::operator++() {
  if (!m_block_it) {
    return *this;
  }

  ++(*m_block_it);
  if (m_block_it->is_end()) {
    ++m_block_idx;
    // 当前 block 遍历完, 跳到下一个 block 的起始位置
    while (m_block_idx < m_sst->num_blocks()) {
      auto next_block = m_sst->read_block(m_block_idx);
      auto new_it = BlockIterator(next_block, 0, max_tranc_id_);
      if (!new_it.is_end()) {
        (*m_block_it) = new_it;
        cached_value = std::nullopt;
        return *this;
      }
      ++m_block_idx;
    }
    m_block_idx = m_sst->num_blocks();
    m_block_it = nullptr;
  }
  cached_value = std::nullopt;
  return *this;
}

bool SstIterator::operator==(const BaseIterator &other) const {
  if (other.get_type() != IteratorType::SstIterator) {
    return false;
  }
  const SstIterator &other2 = static_cast<const SstIterator &>(other);
  if (m_sst != other2.m_sst) {
    return false;
  }
  if (!m_block_it && !other2.m_block_it) {
    return true;
  }
  if (!m_block_it || !other2.m_block_it) {
    return false;
  }
  if (m_block_idx != other2.m_block_idx) {
    return false;
  }
  return *m_block_it == *other2.m_block_it;
}

bool SstIterator::operator!=(const BaseIterator &other) const {
  return !(*this == other);
}

SstIterator::value_type SstIterator::operator*() const {
  if (!m_block_it) {
    return {"", ""};
  }
  return (**m_block_it);
}

IteratorType SstIterator::get_type() const { return IteratorType::SstIterator; }

uint64_t SstIterator::get_tranc_id() const { return max_tranc_id_; }
bool SstIterator::is_end() const { return !m_block_it; }

bool SstIterator::is_valid() const {
  return m_block_it && !m_block_it->is_end() &&
         m_block_idx < m_sst->num_blocks();
}
SstIterator::pointer SstIterator::operator->() const {
  update_current();
  return &(*cached_value);
}

void SstIterator::update_current() const {
  if (!cached_value && m_block_it && !m_block_it->is_end()) {
    cached_value = *(*m_block_it);
  }
}

std::pair<HeapIterator, HeapIterator>
SstIterator::merge_sst_iterator(std::vector<SstIterator> iter_vec,
                                uint64_t tranc_id) {
  if (iter_vec.empty()) {
    return std::make_pair(HeapIterator(), HeapIterator());
  }

  HeapIterator it_begin;
  for (auto &iter : iter_vec) {
    while (iter.is_valid() && !iter.is_end()) {
      it_begin.items.emplace(
          iter.key(), iter.value(), -iter.m_sst->get_sst_id(), 0,
          tranc_id); // ! 此处的level暂时没有作用, 都作用于同一层的比较
      ++iter;
    }
  }
  return std::make_pair(it_begin, HeapIterator());
}
} // namespace tiny_lsm
