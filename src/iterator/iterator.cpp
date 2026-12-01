#include "../../include/iterator/iterator.h"
#include <tuple>
#include <vector>

namespace tiny_lsm {

// *************************** SearchItem ***************************
// 排序规则: key 升序; key 相同时事务 id 大的在前(更新的版本优先);
// 然后按层号、来源序号择优, 保证同一 key 只保留最"新"的那一份
bool operator<(const SearchItem &a, const SearchItem &b) {
  if (a.key_ != b.key_) {
    return a.key_ < b.key_;
  }
  if (a.tranc_id_ != b.tranc_id_) {
    return a.tranc_id_ > b.tranc_id_;
  }
  if (a.level_ != b.level_) {
    return a.level_ < b.level_;
  }
  return a.idx_ < b.idx_;
}

bool operator>(const SearchItem &a, const SearchItem &b) {
  if (a.key_ != b.key_) {
    return a.key_ > b.key_;
  }
  if (a.tranc_id_ != b.tranc_id_) {
    return a.tranc_id_ < b.tranc_id_;
  }
  if (a.level_ != b.level_) {
    return a.level_ < b.level_;
  }
  return a.idx_ > b.idx_;
}

bool operator==(const SearchItem &a, const SearchItem &b) {
  return a.idx_ == b.idx_ && a.key_ == b.key_;
}

// *************************** HeapIterator ***************************
HeapIterator::HeapIterator(std::vector<SearchItem> item_vec,
                           uint64_t max_tranc_id)
    : max_tranc_id_(max_tranc_id) {
  for (auto &item : item_vec) {
    items.push(item);
  }

  while (!top_value_legal()) {
    // 1. 跳过当前事务不可见的元素
    skip_by_tranc_id();

    // 2. 跳过墓碑(空 value)标记的 key
    while (!items.empty() && items.top().value_.empty()) {
      auto del_key = items.top().key_;
      while (!items.empty() && items.top().key_ == del_key) {
        items.pop();
      }
    }
  }
}

HeapIterator::pointer HeapIterator::operator->() const {
  update_current();
  return current.get();
}

HeapIterator::value_type HeapIterator::operator*() const {
  if (items.empty()) {
    return {"", ""};
  }
  return std::make_pair(items.top().key_, items.top().value_);
}

BaseIterator &HeapIterator::operator++() {
  if (items.empty()) {
    return *this;
  }

  auto old_key = items.top().key_;
  items.pop();

  // 同一个 key 的其余版本(来自其他表/迭代器)一并丢弃
  while (!items.empty() && items.top().key_ == old_key) {
    items.pop();
  }

  while (!top_value_legal()) {
    skip_by_tranc_id();

    while (!items.empty() && items.top().value_.empty()) {
      auto del_key = items.top().key_;
      while (!items.empty() && items.top().key_ == del_key) {
        items.pop();
      }
    }
  }

  return *this;
}

bool HeapIterator::operator==(const BaseIterator &other) const {
  if (other.get_type() != IteratorType::HeapIterator) {
    return false;
  }
  const HeapIterator &other2 = static_cast<const HeapIterator &>(other);
  if (items.empty() || other2.items.empty()) {
    return items.empty() && other2.items.empty();
  }
  return items.top().key_ == other2.items.top().key_ &&
         items.top().value_ == other2.items.top().value_;
}

bool HeapIterator::operator!=(const BaseIterator &other) const {
  return !(*this == other);
}

bool HeapIterator::top_value_legal() const {
  if (items.empty()) {
    return true;
  }
  // value 为空表示被删除, 不合法; 事务不可见的记录也不合法
  if (max_tranc_id_ != 0 && items.top().tranc_id_ > max_tranc_id_) {
    return false;
  }
  return !items.top().value_.empty();
}

void HeapIterator::skip_by_tranc_id() {
  if (max_tranc_id_ == 0) {
    return;
  }
  while (!items.empty() && items.top().tranc_id_ > max_tranc_id_) {
    items.pop();
  }
}

bool HeapIterator::is_end() const { return items.empty(); }
bool HeapIterator::is_valid() const { return !items.empty(); }

void HeapIterator::update_current() const {
  if (!items.empty()) {
    current = std::make_shared<value_type>(items.top().key_, items.top().value_);
  } else {
    current.reset();
  }
}

IteratorType HeapIterator::get_type() const {
  return IteratorType::HeapIterator;
}

uint64_t HeapIterator::get_tranc_id() const { return max_tranc_id_; }
} // namespace tiny_lsm
