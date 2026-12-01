#include "../../include/lsm/two_merge_iterator.h"

namespace tiny_lsm {

TwoMergeIterator::TwoMergeIterator() {}

TwoMergeIterator::TwoMergeIterator(std::shared_ptr<BaseIterator> it_a,
                                   std::shared_ptr<BaseIterator> it_b,
                                   uint64_t max_tranc_id)
    : it_a(std::move(it_a)), it_b(std::move(it_b)),
      max_tranc_id_(max_tranc_id) {
  // 先跳过不可见的事务
  skip_by_tranc_id();
  skip_it_b();              // 跳过与 it_a 重复的 key
  choose_a = choose_it_a(); // 决定使用哪个迭代器
}

bool TwoMergeIterator::choose_it_a() {
  // it_a 代表更新的数据(例如 memtable / 更高层), 相同 key 优先保留 it_a
  if (it_a == nullptr || it_a->is_end()) {
    return false;
  }
  if (it_b == nullptr || it_b->is_end()) {
    return true;
  }
  return (**it_a).first < (**it_b).first;
}

void TwoMergeIterator::skip_it_b() {
  while (it_a != nullptr && it_b != nullptr && !it_a->is_end() &&
         !it_b->is_end() && (**it_a).first == (**it_b).first) {
    ++(*it_b);
  }
}

void TwoMergeIterator::skip_by_tranc_id() {
  if (max_tranc_id_ == 0) {
    return;
  }
  if (it_a != nullptr) {
    while (!it_a->is_end() && it_a->get_tranc_id() > max_tranc_id_) {
      ++(*it_a);
    }
  }
  if (it_b != nullptr) {
    while (!it_b->is_end() && it_b->get_tranc_id() > max_tranc_id_) {
      ++(*it_b);
    }
  }
}

BaseIterator &TwoMergeIterator::operator++() {
  if (is_end()) {
    return *this;
  }
  if (choose_a) {
    ++(*it_a);
  } else {
    ++(*it_b);
  }

  skip_by_tranc_id();
  skip_it_b();
  choose_a = choose_it_a();
  current.reset();
  return *this;
}

bool TwoMergeIterator::operator==(const BaseIterator &other) const {
  if (other.get_type() != IteratorType::TwoMergeIterator) {
    return false;
  }
  const TwoMergeIterator &other2 = static_cast<const TwoMergeIterator &>(other);
  if (is_end() && other2.is_end()) {
    return true;
  }
  if (is_end() || other2.is_end()) {
    return false;
  }
  return it_a == other2.it_a && it_b == other2.it_b &&
         choose_a == other2.choose_a;
}

bool TwoMergeIterator::operator!=(const BaseIterator &other) const {
  return !(*this == other);
}

BaseIterator::value_type TwoMergeIterator::operator*() const {
  if (choose_a) {
    return **it_a;
  }
  return **it_b;
}

IteratorType TwoMergeIterator::get_type() const {
  return IteratorType::TwoMergeIterator;
}

uint64_t TwoMergeIterator::get_tranc_id() const { return max_tranc_id_; }

bool TwoMergeIterator::is_end() const {
  if (it_a == nullptr && it_b == nullptr) {
    return true;
  }
  if (it_a == nullptr) {
    return it_b->is_end();
  }
  if (it_b == nullptr) {
    return it_a->is_end();
  }
  return it_a->is_end() && it_b->is_end();
}

bool TwoMergeIterator::is_valid() const {
  if (it_a == nullptr && it_b == nullptr) {
    return false;
  }
  if (it_a == nullptr) {
    return it_b->is_valid();
  }
  if (it_b == nullptr) {
    return it_a->is_valid();
  }
  return it_a->is_valid() || it_b->is_valid();
}

TwoMergeIterator::pointer TwoMergeIterator::operator->() const {
  update_current();
  return current.get();
}

void TwoMergeIterator::update_current() const {
  if (is_end()) {
    current.reset();
    return;
  }
  if (choose_a) {
    current = std::make_shared<value_type>(**it_a);
  } else {
    current = std::make_shared<value_type>(**it_b);
  }
}
} // namespace tiny_lsm
