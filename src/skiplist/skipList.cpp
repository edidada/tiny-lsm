#include "../../include/skiplist/skiplist.h"
#include <cstdint>
#include <iostream>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace tiny_lsm {

// 节点在跳表中的先后顺序：key 升序，key 相同时 transaction id 降序
// （即同一 key 的最新版本排在最前面）
static bool before(const std::string &key, uint64_t tranc_id,
                   const SkipListNode &node) {
  if (node.key_ != key) {
    return node.key_ < key;
  }
  return node.tranc_id_ > tranc_id;
}

// ************************ SkipListIterator ************************
BaseIterator &SkipListIterator::operator++() {
  if (current) {
    current = current->forward_[0];
  }
  return *this;
}

bool SkipListIterator::operator==(const BaseIterator &other) const {
  if (other.get_type() != IteratorType::SkipListIterator) {
    return false;
  }
  const SkipListIterator &o = static_cast<const SkipListIterator &>(other);
  return current == o.current;
}

bool SkipListIterator::operator!=(const BaseIterator &other) const {
  return !(*this == other);
}

SkipListIterator::value_type SkipListIterator::operator*() const {
  if (!current) {
    return {"", ""};
  }
  return {current->key_, current->value_};
}

IteratorType SkipListIterator::get_type() const {
  return IteratorType::SkipListIterator;
}

bool SkipListIterator::is_valid() const {
  return current && !current->key_.empty();
}
bool SkipListIterator::is_end() const { return current == nullptr; }

std::string SkipListIterator::get_key() const { return current->key_; }
std::string SkipListIterator::get_value() const { return current->value_; }
uint64_t SkipListIterator::get_tranc_id() const { return current->tranc_id_; }

// ************************ SkipList ************************
// 构造函数
SkipList::SkipList(int max_lvl) : max_level(max_lvl), current_level(1) {
  head = std::make_shared<SkipListNode>("", "", max_level, 0);
  dis_01 = std::uniform_int_distribution<>(0, 1);
  dis_level = std::uniform_int_distribution<>(0, (1 << max_lvl) - 1);
  gen = std::mt19937(std::random_device()());
}

int SkipList::random_level() {
  // 抛硬币：每次 50% 的概率再升一层，最高不超过 max_level
  int level = 1;
  while (level < max_level && dis_01(gen) == 1) {
    ++level;
  }
  return level;
}

// 插入或更新键值对
void SkipList::put(const std::string &key, const std::string &value,
                   uint64_t tranc_id) {
  spdlog::trace("SkipList--put({}, {}, {})", key, value, tranc_id);

  std::vector<std::shared_ptr<SkipListNode>> update(max_level, nullptr);
  auto cur = head;
  for (int i = current_level - 1; i >= 0; --i) {
    while (cur->forward_[i] && before(key, tranc_id, *cur->forward_[i])) {
      cur = cur->forward_[i];
    }
    update[i] = cur;
  }

  auto next = cur->forward_[0];
  if (next && next->key_ == key && next->tranc_id_ == tranc_id) {
    // 同一个 key 与同一个事务 id 再次写入，视为原地更新
    size_bytes = size_bytes - next->value_.size() + value.size();
    next->value_ = value;
    return;
  }

  int level = random_level();
  if (level > current_level) {
    for (int i = current_level; i < level; ++i) {
      update[i] = head;
    }
    current_level = level;
  }

  auto node = std::make_shared<SkipListNode>(key, value, level, tranc_id);
  for (int i = 0; i < level; ++i) {
    node->forward_[i] = update[i]->forward_[i];
    if (node->forward_[i]) {
      node->forward_[i]->backward_[i] = node;
    }
    update[i]->forward_[i] = node;
    if (update[i] != head) {
      node->backward_[i] = update[i];
    }
  }

  size_bytes += key.size() + value.size() + sizeof(uint64_t);
}

// 查找键值对
SkipListIterator SkipList::get(const std::string &key, uint64_t tranc_id) {
  // spdlog::trace("SkipList--get({}) called", key);

  auto cur = head;
  for (int i = current_level - 1; i >= 0; --i) {
    while (cur->forward_[i] && cur->forward_[i]->key_ < key) {
      cur = cur->forward_[i];
    }
  }

  // 同一 key 的多个版本按 tranc_id 从大到小排列，取第一个可见的版本
  auto node = cur->forward_[0];
  while (node && node->key_ == key) {
    if (tranc_id == 0 || node->tranc_id_ <= tranc_id) {
      return SkipListIterator(node);
    }
    node = node->forward_[0];
  }
  return SkipListIterator{};
}

// 删除键值对
// ! 这里的 remove 是跳表本身真实的 remove,  lsm 应该使用 put 空值表示删除,
// ! 这里只是为了实现完整的 SkipList 不会真正被上层调用
void SkipList::remove(const std::string &key) {
  std::vector<std::shared_ptr<SkipListNode>> update(max_level, nullptr);
  auto cur = head;
  for (int i = current_level - 1; i >= 0; --i) {
    while (cur->forward_[i] && cur->forward_[i]->key_ < key) {
      cur = cur->forward_[i];
    }
    update[i] = cur;
  }

  auto node = cur->forward_[0];
  if (!node || node->key_ != key) {
    return;
  }

  for (int i = 0; i < current_level; ++i) {
    if (update[i]->forward_[i] != node) {
      break; // 该节点没有这么高的层级
    }
    update[i]->forward_[i] = node->forward_[i];
    if (node->forward_[i]) {
      node->forward_[i]->backward_[i] = update[i];
    }
  }

  size_bytes -= node->key_.size() + node->value_.size() + sizeof(uint64_t);
}

// 刷盘时可以直接遍历最底层链表
std::vector<std::tuple<std::string, std::string, uint64_t>> SkipList::flush() {
  // std::shared_lock<std::shared_mutex> slock(rw_mutex);
  spdlog::debug("SkipList--flush(): Starting to flush skiplist data");

  std::vector<std::tuple<std::string, std::string, uint64_t>> data;
  auto node = head->forward_[0];
  while (node) {
    data.emplace_back(node->key_, node->value_, node->tranc_id_);
    node = node->forward_[0];
  }

  spdlog::debug("SkipList--flush(): Flushed {} entries", data.size());

  return data;
}

size_t SkipList::get_size() {
  // std::shared_lock<std::shared_mutex> slock(rw_mutex);
  return size_bytes;
}

// 清空跳表，释放内存
void SkipList::clear() {
  // std::unique_lock<std::shared_mutex> lock(rw_mutex);
  head = std::make_shared<SkipListNode>("", "", max_level, 0);
  size_bytes = 0;
}

SkipListIterator SkipList::begin() {
  // return SkipListIterator(head->forward[0], rw_mutex);
  return SkipListIterator(head->forward_[0]);
}

SkipListIterator SkipList::end() {
  return SkipListIterator(); // 使用空构造函数
}

// 找到前缀的起始位置
// 返回第一个前缀匹配或者大于前缀的迭代器
SkipListIterator SkipList::begin_preffix(const std::string &preffix) {
  auto cur = head;
  for (int i = current_level - 1; i >= 0; --i) {
    while (cur->forward_[i] && cur->forward_[i]->key_ < preffix) {
      cur = cur->forward_[i];
    }
  }
  return SkipListIterator(cur->forward_[0]);
}

// 找到前缀的终结位置
SkipListIterator SkipList::end_preffix(const std::string &prefix) {
  auto cur = head;
  for (int i = current_level - 1; i >= 0; --i) {
    while (cur->forward_[i] && cur->forward_[i]->key_ < prefix) {
      cur = cur->forward_[i];
    }
  }

  auto node = cur->forward_[0];
  while (node && node->key_.compare(0, prefix.size(), prefix) == 0) {
    node = node->forward_[0];
  }
  return SkipListIterator(node);
}

// ? 这里单调谓词的含义是, 整个数据库只会有一段连续区间满足此谓词
// ? 例如之前特化的前缀查询，以及后续可能的范围查询，都可以转化为谓词查询
// ? 返回第一个满足谓词的位置和最后一个满足谓词的迭代器
// ? 如果不存在, 范围nullptr
// ? 谓词作用于key, 且保证满足谓词的结果只在一段连续的区间内, 例如前缀匹配的谓词
// ? predicate返回值:
// ?   0: 满足谓词
// ?   >0: 不满足谓词, 需要向右移动
// ?   <0: 不满足谓词, 需要向左移动
// ! Skiplist 中的谓词查询不会进行事务id的判断, 需要上层自己进行判断
std::optional<std::pair<SkipListIterator, SkipListIterator>>
SkipList::iters_monotony_predicate(
    std::function<int(const std::string &)> predicate) {
  auto cur = head;
  for (int i = current_level - 1; i >= 0; --i) {
    while (cur->forward_[i] && predicate(cur->forward_[i]->key_) > 0) {
      cur = cur->forward_[i];
    }
  }

  auto node = cur->forward_[0];
  if (!node || predicate(node->key_) != 0) {
    return std::nullopt;
  }

  SkipListIterator begin_iter(node);
  while (node && predicate(node->key_) == 0) {
    node = node->forward_[0];
  }
  return std::make_pair(begin_iter, SkipListIterator(node));
}

// ? 打印跳表, 你可以在出错时调用此函数进行调试
void SkipList::print_skiplist() {
  for (int level = 0; level < current_level; level++) {
    std::cout << "Level " << level << ": ";
    auto current = head->forward_[level];
    while (current) {
      std::cout << current->key_;
      current = current->forward_[level];
      if (current) {
        std::cout << " -> ";
      }
    }
    std::cout << std::endl;
  }
  std::cout << std::endl;
}
} // namespace tiny_lsm
