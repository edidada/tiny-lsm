// src/wal/record.cpp

#include "../../include/wal/record.h"
#include <cstddef>
#include <cstring>

namespace tiny_lsm {

namespace {
constexpr size_t kFixedLen = sizeof(uint16_t) + sizeof(uint64_t) + sizeof(uint8_t);
}

Record Record::createRecord(uint64_t tranc_id) {
  Record record;
  record.operation_type_ = OperationType::CREATE;
  record.tranc_id_ = tranc_id;
  record.record_len_ = static_cast<uint16_t>(kFixedLen);
  return record;
}
Record Record::commitRecord(uint64_t tranc_id) {
  Record record;
  record.operation_type_ = OperationType::COMMIT;
  record.tranc_id_ = tranc_id;
  record.record_len_ = static_cast<uint16_t>(kFixedLen);
  return record;
}
Record Record::rollbackRecord(uint64_t tranc_id) {
  Record record;
  record.operation_type_ = OperationType::ROLLBACK;
  record.tranc_id_ = tranc_id;
  record.record_len_ = static_cast<uint16_t>(kFixedLen);
  return record;
}
Record Record::putRecord(uint64_t tranc_id, const std::string &key,
                         const std::string &value) {
  Record record;
  record.operation_type_ = OperationType::PUT;
  record.tranc_id_ = tranc_id;
  record.key_ = key;
  record.value_ = value;
  record.record_len_ = static_cast<uint16_t>(
      kFixedLen + sizeof(uint16_t) + key.size() + sizeof(uint16_t) +
      value.size());
  return record;
}
Record Record::deleteRecord(uint64_t tranc_id, const std::string &key) {
  Record record;
  record.operation_type_ = OperationType::DELETE;
  record.tranc_id_ = tranc_id;
  record.key_ = key;
  record.record_len_ =
      static_cast<uint16_t>(kFixedLen + sizeof(uint16_t) + key.size());
  return record;
}

std::vector<uint8_t> Record::encode() const {
  // 布局: record_len(2B) | tranc_id(8B) | op(1B) | [key_len(2B) | key |
  //       value_len(2B) | value]
  std::vector<uint8_t> record(record_len_, 0);
  if (record_len_ < kFixedLen) {
    throw std::runtime_error("Invalid record length");
  }

  std::memcpy(record.data(), &record_len_, sizeof(uint16_t));
  std::memcpy(record.data() + sizeof(uint16_t), &tranc_id_, sizeof(uint64_t));

  uint8_t type_byte = static_cast<uint8_t>(operation_type_);
  std::memcpy(record.data() + sizeof(uint16_t) + sizeof(uint64_t), &type_byte,
              sizeof(uint8_t));

  size_t key_len_pos = kFixedLen;
  if (operation_type_ == OperationType::PUT ||
      operation_type_ == OperationType::DELETE) {
    uint16_t key_len = static_cast<uint16_t>(key_.size());
    std::memcpy(record.data() + key_len_pos, &key_len, sizeof(uint16_t));
    std::memcpy(record.data() + key_len_pos + sizeof(uint16_t), key_.data(),
                key_.size());
  }

  if (operation_type_ == OperationType::PUT) {
    size_t value_len_pos = key_len_pos + sizeof(uint16_t) + key_.size();
    uint16_t value_len = static_cast<uint16_t>(value_.size());
    std::memcpy(record.data() + value_len_pos, &value_len, sizeof(uint16_t));
    std::memcpy(record.data() + value_len_pos + sizeof(uint16_t),
                value_.data(), value_.size());
  }

  return record;
}

std::vector<Record> Record::decode(const std::vector<uint8_t> &data) {
  std::vector<Record> records;
  size_t pos = 0;

  while (pos < data.size()) {
    if (pos + sizeof(uint16_t) > data.size()) {
      break;
    }

    uint16_t record_len = 0;
    std::memcpy(&record_len, data.data() + pos, sizeof(uint16_t));
    if (record_len < kFixedLen || pos + record_len > data.size()) {
      throw std::runtime_error("Data length does not match record length");
    }

    size_t record_end = pos + record_len;
    pos += sizeof(uint16_t);

    uint64_t tranc_id = 0;
    std::memcpy(&tranc_id, data.data() + pos, sizeof(uint64_t));
    pos += sizeof(uint64_t);

    uint8_t op_type = data[pos++];
    OperationType operation_type = static_cast<OperationType>(op_type);

    Record record;
    record.tranc_id_ = tranc_id;
    record.operation_type_ = operation_type;
    record.record_len_ = record_len;

    if (operation_type == OperationType::PUT ||
        operation_type == OperationType::DELETE) {
      uint16_t key_len = 0;
      std::memcpy(&key_len, data.data() + pos, sizeof(uint16_t));
      pos += sizeof(uint16_t);
      record.key_ = std::string(
          reinterpret_cast<const char *>(data.data() + pos), key_len);
      pos += key_len;
    }

    if (operation_type == OperationType::PUT) {
      uint16_t value_len = 0;
      std::memcpy(&value_len, data.data() + pos, sizeof(uint16_t));
      pos += sizeof(uint16_t);
      record.value_ = std::string(
          reinterpret_cast<const char *>(data.data() + pos), value_len);
      pos += value_len;
    }

    // 跳过记录尾部可能存在的填充
    pos = record_end;
    records.push_back(record);
  }
  return records;
}
void Record::print() const {
  std::cout << "Record: tranc_id=" << tranc_id_
            << ", operation_type=" << static_cast<int>(operation_type_)
            << ", key=" << key_ << ", value=" << value_ << std::endl;
}

bool Record::operator==(const Record &other) const {
  if (tranc_id_ != other.tranc_id_ ||
      operation_type_ != other.operation_type_) {
    return false;
  }

  // 不需要 key 和 value 比较的情况
  if (operation_type_ == OperationType::CREATE ||
      operation_type_ == OperationType::COMMIT ||
      operation_type_ == OperationType::ROLLBACK) {
    return true;
  }

  // 需要 key 比较的情况
  if (operation_type_ == OperationType::DELETE) {
    return key_ == other.key_;
  }

  // 需要 key 和 value 比较的情况
  return key_ == other.key_ && value_ == other.value_;
}

bool Record::operator!=(const Record &other) const { return !(*this == other); }
} // namespace tiny_lsm
