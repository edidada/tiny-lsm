#include "../../include/lsm/engine.h"
#include "../../include/lsm/transaction.h"
#include "../../include/utils/files.h"
#include "spdlog/spdlog.h"
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

namespace tiny_lsm {

inline std::string isolation_level_to_string(const IsolationLevel &level) {
  switch (level) {
  case IsolationLevel::READ_UNCOMMITTED:
    return "READ_UNCOMMITTED";
  case IsolationLevel::READ_COMMITTED:
    return "READ_COMMITTED";
  case IsolationLevel::REPEATABLE_READ:
    return "REPEATABLE_READ";
  case IsolationLevel::SERIALIZABLE:
    return "SERIALIZABLE";
  default:
    return "UNKNOWN";
  }
}

// *********************** TranContext ***********************
TranContext::TranContext(uint64_t tranc_id, std::shared_ptr<LSMEngine> engine,
                         std::shared_ptr<TranManager> tranManager,
                         const enum IsolationLevel &isolation_level)
    : tranc_id_(tranc_id), engine_(std::move(engine)),
      tranManager_(std::move(tranManager)), isolation_level_(isolation_level) {
  // 事务创建时即写入一条 CREATE 记录
  operations.emplace_back(Record::createRecord(tranc_id_));
}

void TranContext::put(const std::string &key, const std::string &value) {
  auto isolation_level = get_isolation_level();
  operations.emplace_back(Record::putRecord(tranc_id_, key, value));

  if (isolation_level == IsolationLevel::READ_UNCOMMITTED) {
    // 读未提交: 直接写入 memtable, 同时记录旧值以便回滚
    rollback_map_[key] = engine_->get(key, 0);
    engine_->put(key, value, tranc_id_);
    return;
  }

  // 其他隔离级别先暂存, 提交时统一应用
  temp_map_[key] = value;
}

void TranContext::remove(const std::string &key) {
  auto isolation_level = get_isolation_level();
  operations.emplace_back(Record::deleteRecord(tranc_id_, key));

  if (isolation_level == IsolationLevel::READ_UNCOMMITTED) {
    rollback_map_[key] = engine_->get(key, 0);
    engine_->remove(key, tranc_id_);
    return;
  }

  // 空 value 作为墓碑标记
  temp_map_[key] = "";
}

std::optional<std::string> TranContext::get(const std::string &key) {
  auto isolation_level = get_isolation_level();

  // 1. 先读本事务的暂存修改
  auto it = temp_map_.find(key);
  if (it != temp_map_.end()) {
    return it->second;
  }

  std::optional<std::pair<std::string, uint64_t>> query;
  if (isolation_level == IsolationLevel::READ_UNCOMMITTED) {
    // 读未提交: 直接拿最新值
    query = engine_->get(key, 0);
  } else if (isolation_level == IsolationLevel::READ_COMMITTED) {
    // 读已提交: 每次按当前事务 id 判定可见性
    query = engine_->get(key, tranc_id_);
  } else {
    // 可重复读 / 串行化: 首次读取后缓存, 保证事务内看到同一份快照
    auto cached = read_map_.find(key);
    if (cached != read_map_.end()) {
      query = cached->second;
    } else {
      query = engine_->get(key, tranc_id_);
      read_map_[key] = query;
    }
  }

  if (!query.has_value()) {
    return std::nullopt;
  }
  return query->first;
}

bool TranContext::commit(bool test_fail) {
  spdlog::info("TranContext--commit(): Starting commit for transaction ID={}",
               tranc_id_);

  auto isolation_level = get_isolation_level();

  if (isolation_level == IsolationLevel::READ_UNCOMMITTED) {
    // 改动已实时生效, 只需补一条提交记录并落 WAL
    operations.emplace_back(Record::commitRecord(tranc_id_));

    if (!tranManager_->write_to_wal(operations)) {
      spdlog::error(
          "TranContext--commit(): Failed to write WAL for transaction ID={}",
          tranc_id_);
      throw std::runtime_error("write to wal failed");
    }
    isCommited = true;
    tranManager_->update_max_finished_tranc_id(tranc_id_);
    return true;
  }

  // 校验冲突与写库必须原子, 因此同时持有 frozen/active 两个写锁
  MemTable &memtable = engine_->memtable;
  std::unique_lock<std::shared_mutex> wlock1(memtable.frozen_mtx);
  std::unique_lock<std::shared_mutex> wlock2(memtable.cur_mtx);

  if (isolation_level == IsolationLevel::REPEATABLE_READ ||
      isolation_level == IsolationLevel::SERIALIZABLE) {
    std::shared_lock<std::shared_mutex> rlock3(engine_->ssts_mtx);

    for (auto &[k, v] : temp_map_) {
      // 1. 内存表中是否已有更晚事务写入的同名 key
      auto mem_res = memtable.get_(k, 0);
      if (mem_res.is_valid() && mem_res.get_tranc_id() > tranc_id_) {
        isAborted = true;
        spdlog::warn("TranContext--commit(): Conflict on key={}, aborting "
                     "transaction ID={}",
                     k, tranc_id_);
        return false;
      }

      // 2. 若已刷盘的 sst 中存在更新的版本, 同样视为冲突
      if (tranManager_->get_max_flushed_tranc_id() <= tranc_id_) {
        continue;
      }
      auto sst_res = engine_->sst_get_(k, 0);
      if (sst_res.has_value() && sst_res.value().second > tranc_id_) {
        isAborted = true;
        spdlog::warn("TranContext--commit(): SST conflict on key={}, aborting "
                     "transaction ID={}",
                     k, tranc_id_);
        return false;
      }
    }
  }

  operations.emplace_back(Record::commitRecord(tranc_id_));

  // 先落 WAL, 再改内存表, 保证崩溃后可重放
  if (!tranManager_->write_to_wal(operations)) {
    spdlog::error(
        "TranContext--commit(): Failed to write WAL for transaction ID={}",
        tranc_id_);
    throw std::runtime_error("write to wal failed");
  }

  if (!test_fail) {
    // 已持有写锁, 使用无锁版本的 put_
    for (auto &[k, v] : temp_map_) {
      memtable.put_(k, v, tranc_id_);
    }
  }

  isCommited = true;
  tranManager_->update_max_finished_tranc_id(tranc_id_);

  spdlog::info("TranContext--commit(): Transaction ID={} committed",
               tranc_id_);
  return true;
}

bool TranContext::abort() {
  auto isolation_level = get_isolation_level();
  spdlog::info("TranContext--abort(): Aborting transaction ID={}", tranc_id_);

  if (isolation_level == IsolationLevel::READ_UNCOMMITTED) {
    // 已经实时写入, 需要按旧值回滚
    for (auto &[k, res] : rollback_map_) {
      if (res.has_value()) {
        engine_->put(k, res.value().first, res.value().second);
      } else {
        engine_->remove(k, tranc_id_);
      }
    }
  }
  // 其他隔离级别的改动都还在 temp_map_, 直接丢弃即可

  isAborted = true;
  return true;
}

enum IsolationLevel TranContext::get_isolation_level() {
  return isolation_level_;
}

// *********************** TranManager ***********************
TranManager::TranManager(std::string data_dir) : data_dir_(data_dir) {
  auto file_path = get_tranc_id_file_path();

  if (!std::filesystem::exists(file_path)) {
    tranc_id_file_ = FileObj::open(file_path, true);
  } else {
    tranc_id_file_ = FileObj::open(file_path, false);
    read_tranc_id_file();
  }
}

void TranManager::init_new_wal() {
  // 启动时旧的 WAL 已经被重放一遍, 清理后重新开始
  for (const auto &entry : std::filesystem::directory_iterator(data_dir_)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    if (entry.path().filename().string().find("wal.") == 0) {
      std::filesystem::remove(entry.path());
    }
  }
  wal = std::make_shared<WAL>(data_dir_, 128, max_finished_tranc_id_, 1, 4096);
}

void TranManager::set_engine(std::shared_ptr<LSMEngine> engine) {
  engine_ = std::move(engine);
}

TranManager::~TranManager() { write_tranc_id_file(); }

void TranManager::write_tranc_id_file() {
  std::vector<uint8_t> buf(3 * sizeof(uint64_t), 0);
  uint64_t next_id = nextTransactionId_.load();
  uint64_t max_flushed = max_flushed_tranc_id_.load();
  uint64_t max_finished = max_finished_tranc_id_.load();

  memcpy(buf.data(), &next_id, sizeof(uint64_t));
  memcpy(buf.data() + sizeof(uint64_t), &max_flushed, sizeof(uint64_t));
  memcpy(buf.data() + 2 * sizeof(uint64_t), &max_finished, sizeof(uint64_t));

  tranc_id_file_.write(0, buf);
  tranc_id_file_.sync();
}

void TranManager::read_tranc_id_file() {
  nextTransactionId_ = tranc_id_file_.read_uint64(0);
  max_flushed_tranc_id_ = tranc_id_file_.read_uint64(sizeof(uint64_t));
  max_finished_tranc_id_ = tranc_id_file_.read_uint64(sizeof(uint64_t) * 2);
}

void TranManager::update_max_finished_tranc_id(uint64_t tranc_id) {
  // 已完成事务 id 只用于内存判断, 无需刷盘
  uint64_t expected = max_finished_tranc_id_.load(std::memory_order_relaxed);
  while (tranc_id > expected) {
    if (max_finished_tranc_id_.compare_exchange_weak(
            expected, tranc_id, std::memory_order_acq_rel,
            std::memory_order_relaxed)) {
      break;
    }
  }
}

void TranManager::update_max_flushed_tranc_id(uint64_t tranc_id) {
  // 已刷盘的事务 id 决定崩溃恢复范围, 必须立即持久化
  uint64_t expected = max_flushed_tranc_id_.load(std::memory_order_relaxed);
  while (tranc_id > expected) {
    if (max_flushed_tranc_id_.compare_exchange_weak(
            expected, tranc_id, std::memory_order_acq_rel,
            std::memory_order_relaxed)) {
      break;
    }
  }
  write_tranc_id_file();
}

uint64_t TranManager::getNextTransactionId() {
  return nextTransactionId_.fetch_add(1, std::memory_order_relaxed);
}

uint64_t TranManager::get_max_flushed_tranc_id() {
  return max_flushed_tranc_id_.load();
}

uint64_t TranManager::get_max_finished_tranc_id_() {
  return max_finished_tranc_id_.load();
}

std::shared_ptr<TranContext>
TranManager::new_tranc(const IsolationLevel &isolation_level) {
  std::unique_lock<std::mutex> lock(mutex_);

  auto tranc_id = getNextTransactionId();
  activeTrans_[tranc_id] = std::make_shared<TranContext>(
      tranc_id, engine_, shared_from_this(), isolation_level);
  return activeTrans_[tranc_id];
}

std::string TranManager::get_tranc_id_file_path() {
  if (data_dir_.empty()) {
    data_dir_ = "./";
  }
  return data_dir_ + "/tranc_id";
}

std::map<uint64_t, std::vector<Record>> TranManager::check_recover() {
  spdlog::info("TranManager--check_recover(): Starting recovery from WAL");

  auto wal_records = WAL::recover(data_dir_, max_flushed_tranc_id_);

  spdlog::info("TranManager--check_recover(): Recovered {} transactions",
               wal_records.size());
  return wal_records;
}

bool TranManager::write_to_wal(const std::vector<Record> &records) {
  try {
    wal->log(records, true);
  } catch (const std::exception &e) {
    spdlog::error("TranManager--write_to_wal(): Exception occurred: {}",
                  e.what());
    return false;
  }
  return true;
}

} // namespace tiny_lsm
