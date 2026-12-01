#include "../../include/block/block.h"
#include "../../include/block/block_iterator.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

namespace tiny_lsm {
Block::Block(size_t capacity) : capacity(capacity) {}

std::vector<uint8_t> Block::encode() {
  // 内存布局: data | offsets(u16...) | num_elements(u16)
  size_t data_bytes = data.size();
  size_t offset_bytes = offsets.size() * sizeof(uint16_t);
  std::vector<uint8_t> encoded(data_bytes + offset_bytes + sizeof(uint16_t),
                               0);

  if (data_bytes != 0) {
    memcpy(encoded.data(), data.data(), data_bytes);
  }
  if (offset_bytes != 0) {
    memcpy(encoded.data() + data_bytes, offsets.data(), offset_bytes);
  }

  uint16_t num_elements = static_cast<uint16_t>(offsets.size());
  memcpy(encoded.data() + data_bytes + offset_bytes, &num_elements,
         sizeof(uint16_t));

  return encoded;
}

std::shared_ptr<Block> Block::decode(const std::vector<uint8_t> &encoded,
                                     bool with_hash) {
  if (encoded.size() < sizeof(uint16_t)) {
    throw std::runtime_error("Encoded data is too small to hold num_elements");
  }

  size_t num_elements_pos = encoded.size() - sizeof(uint16_t);
  if (with_hash) {
    // 最后 4 字节是 hash, 校验对象为其前面的全部内容
    if (encoded.size() < sizeof(uint16_t) + sizeof(uint32_t)) {
      throw std::runtime_error("Encoded data is too small to hold hash");
    }
    num_elements_pos -= sizeof(uint32_t);

    uint32_t hash_value = 0;
    memcpy(&hash_value, encoded.data() + encoded.size() - sizeof(uint32_t),
           sizeof(uint32_t));
    uint32_t computed_hash = static_cast<uint32_t>(
        std::hash<std::string_view>{}(std::string_view(
            reinterpret_cast<const char *>(encoded.data()),
            encoded.size() - sizeof(uint32_t))));
    if (hash_value != computed_hash) {
      throw std::runtime_error("Block hash verification failed");
    }
  }

  uint16_t num_elements = 0;
  memcpy(&num_elements, encoded.data() + num_elements_pos, sizeof(uint16_t));

  size_t offset_section_bytes = num_elements * sizeof(uint16_t);
  if (num_elements_pos < offset_section_bytes) {
    throw std::runtime_error("Invalid encoded data: offsets overflow");
  }
  size_t offsets_pos = num_elements_pos - offset_section_bytes;

  auto block = std::make_shared<Block>();

  block->offsets.resize(num_elements);
  if (offset_section_bytes != 0) {
    memcpy(block->offsets.data(), encoded.data() + offsets_pos,
           offset_section_bytes);
  }

  block->data.assign(encoded.begin(), encoded.begin() + offsets_pos);

  return block;
}

std::string Block::get_first_key() {
  if (data.empty() || offsets.empty()) {
    return "";
  }

  // 读取第一个key的长度（前2字节）
  uint16_t key_len;
  memcpy(&key_len, data.data(), sizeof(uint16_t));

  // 读取key
  std::string key(reinterpret_cast<char *>(data.data() + sizeof(uint16_t)),
                  key_len);
  return key;
}

size_t Block::get_offset_at(size_t idx) const {
  if (idx > offsets.size()) {
    throw std::runtime_error("idx out of offsets range");
  }
  return offsets[idx];
}

bool Block::add_entry(const std::string &key, const std::string &value,
                      uint64_t tranc_id, bool force_write) {
  // entry 结构: key_len(2B) | key | value_len(2B) | value | tranc_id(8B)
  size_t entry_bytes = sizeof(uint16_t) + key.size() + sizeof(uint16_t) +
                       value.size() + sizeof(uint64_t);

  if (!force_write && !offsets.empty() &&
      cur_size() + entry_bytes > capacity) {
    return false;
  }

  size_t offset = data.size();
  data.resize(offset + entry_bytes);

  uint16_t key_len = static_cast<uint16_t>(key.size());
  memcpy(data.data() + offset, &key_len, sizeof(uint16_t));
  memcpy(data.data() + offset + sizeof(uint16_t), key.data(), key.size());

  size_t value_len_pos = offset + sizeof(uint16_t) + key.size();
  uint16_t value_len = static_cast<uint16_t>(value.size());
  memcpy(data.data() + value_len_pos, &value_len, sizeof(uint16_t));
  memcpy(data.data() + value_len_pos + sizeof(uint16_t), value.data(),
         value.size());

  size_t tranc_id_pos =
      value_len_pos + sizeof(uint16_t) + value.size();
  memcpy(data.data() + tranc_id_pos, &tranc_id, sizeof(uint64_t));

  offsets.push_back(offset);
  return true;
}

// 从指定偏移量获取entry的key
std::string Block::get_key_at(size_t offset) const {
  uint16_t key_len = 0;
  memcpy(&key_len, data.data() + offset, sizeof(uint16_t));
  return std::string(
      reinterpret_cast<const char *>(data.data() + offset + sizeof(uint16_t)),
      key_len);
}

// 从指定偏移量获取entry的value
std::string Block::get_value_at(size_t offset) const {
  uint16_t key_len = 0;
  memcpy(&key_len, data.data() + offset, sizeof(uint16_t));

  size_t value_len_pos = offset + sizeof(uint16_t) + key_len;
  uint16_t value_len = 0;
  memcpy(&value_len, data.data() + value_len_pos, sizeof(uint16_t));

  return std::string(reinterpret_cast<const char *>(
                         data.data() + value_len_pos + sizeof(uint16_t)),
                     value_len);
}

uint16_t Block::get_tranc_id_at(size_t offset) const {
  uint16_t key_len = 0;
  memcpy(&key_len, data.data() + offset, sizeof(uint16_t));

  size_t value_len_pos = offset + sizeof(uint16_t) + key_len;
  uint16_t value_len = 0;
  memcpy(&value_len, data.data() + value_len_pos, sizeof(uint16_t));

  uint64_t tranc_id = 0;
  memcpy(&tranc_id,
         data.data() + value_len_pos + sizeof(uint16_t) + value_len,
         sizeof(uint64_t));
  return static_cast<uint16_t>(tranc_id);
}

// 比较指定偏移量处的key与目标key
int Block::compare_key_at(size_t offset, const std::string &target) const {
  std::string key = get_key_at(offset);
  return key.compare(target);
}

// 相同的key连续分布, 且相同的key的事务id从大到小排布
// 这里的逻辑是找到最接近 tranc_id 的键值对的索引位置
int Block::adjust_idx_by_tranc_id(size_t idx, uint64_t tranc_id) {
  if (idx >= offsets.size()) {
    return -1;
  }
  std::string target_key = get_key_at(offsets[idx]);

  if (tranc_id == 0) {
    // 没有开启事务, 直接返回同一 key 中最新的版本（最靠前的那个）
    size_t first = idx;
    while (first > 0 && is_same_key(first - 1, target_key)) {
      --first;
    }
    return static_cast<int>(first);
  }

  uint64_t cur_tranc_id = get_tranc_id_at(offsets[idx]);
  if (cur_tranc_id <= tranc_id) {
    // 当前版本可见, 继续向前找更新的可见版本
    size_t first = idx;
    while (first > 0 && is_same_key(first - 1, target_key)) {
      --first;
      if (get_tranc_id_at(offsets[first]) > tranc_id) {
        return static_cast<int>(first + 1);
      }
    }
    return static_cast<int>(first);
  }

  // 当前版本还不可见, 向后找第一个可见版本
  size_t next = idx + 1;
  while (next < offsets.size() && is_same_key(next, target_key)) {
    if (get_tranc_id_at(offsets[next]) <= tranc_id) {
      return static_cast<int>(next);
    }
    ++next;
  }
  return -1;
}

bool Block::is_same_key(size_t idx, const std::string &target_key) const {
  if (idx >= offsets.size()) {
    return false; // 索引超出范围
  }
  return get_key_at(offsets[idx]) == target_key;
}

// 使用二分查找获取value
// 要求在插入数据时有序插入
std::optional<std::string> Block::get_value_binary(const std::string &key,
                                                   uint64_t tranc_id) {
  auto idx = get_idx_binary(key, tranc_id);
  if (!idx.has_value()) {
    return std::nullopt;
  }

  return get_value_at(offsets[*idx]);
}

std::optional<size_t> Block::get_idx_binary(const std::string &key,
                                            uint64_t tranc_id) {
  if (offsets.empty()) {
    return std::nullopt;
  }

  int left = 0;
  int right = static_cast<int>(offsets.size()) - 1;

  while (left <= right) {
    int mid = left + (right - left) / 2;
    int cmp = compare_key_at(offsets[mid], key);

    if (cmp == 0) {
      int visible_idx = adjust_idx_by_tranc_id(mid, tranc_id);
      if (visible_idx < 0) {
        return std::nullopt;
      }
      return static_cast<size_t>(visible_idx);
    } else if (cmp < 0) {
      left = mid + 1;
    } else {
      right = mid - 1;
    }
  }

  return std::nullopt;
}

std::optional<
    std::pair<std::shared_ptr<BlockIterator>, std::shared_ptr<BlockIterator>>>
Block::iters_preffix(uint64_t tranc_id, const std::string &preffix) {
  auto predicate = [&preffix](const std::string &key) {
    return -key.compare(0, preffix.size(), preffix);
  };
  return get_monotony_predicate_iters(tranc_id, predicate);
}

// 返回第一个满足谓词的位置和最后一个满足谓词的位置
// 如果不存在, 范围nullptr
// 谓词作用于key, 且保证满足谓词的结果只在一段连续的区间内, 例如前缀匹配的谓词
// 返回的区间是闭区间, 开区间需要手动对返回值自增
// predicate返回值:
//   0: 满足谓词
//   >0: 不满足谓词, 需要向右移动
//   <0: 不满足谓词, 需要向左移动
std::optional<
    std::pair<std::shared_ptr<BlockIterator>, std::shared_ptr<BlockIterator>>>
Block::get_monotony_predicate_iters(
    uint64_t tranc_id, std::function<int(const std::string &)> predicate) {
  if (offsets.empty()) {
    return std::nullopt;
  }

  int left = 0;
  int right = static_cast<int>(offsets.size()) - 1;

  // 1. 二分找到第一个满足谓词的位置（谓词返回值 <= 0 的边界）
  while (left <= right) {
    int mid = left + (right - left) / 2;
    if (predicate(get_key_at(offsets[mid])) > 0) {
      left = mid + 1;
    } else {
      right = mid - 1;
    }
  }
  int first = left;
  if (first >= static_cast<int>(offsets.size()) ||
      predicate(get_key_at(offsets[first])) != 0) {
    return std::nullopt;
  }

  // 2. 二分找到最后一个满足谓词的位置
  left = first;
  right = static_cast<int>(offsets.size()) - 1;
  while (left <= right) {
    int mid = left + (right - left) / 2;
    if (predicate(get_key_at(offsets[mid])) < 0) {
      right = mid - 1;
    } else {
      left = mid + 1;
    }
  }
  int last = left - 1;

  auto it_begin =
      std::make_shared<BlockIterator>(shared_from_this(), first, tranc_id);
  auto it_end =
      std::make_shared<BlockIterator>(shared_from_this(), last + 1, tranc_id);
  return std::make_pair(it_begin, it_end);
}

Block::Entry Block::get_entry_at(size_t offset) const {
  Entry entry;
  entry.key = get_key_at(offset);
  entry.value = get_value_at(offset);
  entry.tranc_id = get_tranc_id_at(offset);
  return entry;
}

size_t Block::size() const { return offsets.size(); }

size_t Block::cur_size() const {
  return data.size() + offsets.size() * sizeof(uint16_t) + sizeof(uint16_t);
}

bool Block::is_empty() const { return offsets.empty(); }

BlockIterator Block::begin(uint64_t tranc_id) {
  return BlockIterator(shared_from_this(), 0, tranc_id);
}

BlockIterator Block::end() {
  return BlockIterator(shared_from_this(), offsets.size(), 0);
}
} // namespace tiny_lsm
