// src/wal/wal.cpp

#include "../../include/wal/wal.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace tiny_lsm {

// 从零开始的初始化流程
WAL::WAL(const std::string &log_dir, size_t buffer_size,
         uint64_t max_finished_tranc_id, uint64_t clean_interval,
         uint64_t file_size_limit)
    : file_size_limit_(file_size_limit), buffer_size_(buffer_size),
      max_finished_tranc_id_(max_finished_tranc_id),
      clean_interval_(clean_interval) {
  if (!std::filesystem::exists(log_dir)) {
    std::filesystem::create_directories(log_dir);
  }

  // 追加写而不是 truncate, 否则重启后正在使用的 wal 会被清空
  active_log_path_ = log_dir + "/wal.0";
  if (!std::filesystem::exists(active_log_path_)) {
    log_file_ = FileObj::create_and_write(active_log_path_, {});
  } else {
    log_file_ = FileObj::open(active_log_path_, false);
  }

  cleaner_thread_ = std::thread(&WAL::cleaner, this);
}

WAL::~WAL() {
  // 退出前把缓冲区里的记录全部落盘
  try {
    log({}, true);
    log_file_.sync();
  } catch (...) {
  }

  stop_cleaner_.store(true);
  if (cleaner_thread_.joinable()) {
    cleaner_thread_.join();
  }
}

std::map<uint64_t, std::vector<Record>>
WAL::recover(const std::string &log_dir, uint64_t max_flushed_tranc_id) {
  std::map<uint64_t, std::vector<Record>> tranc_records;

  if (!std::filesystem::exists(log_dir)) {
    return tranc_records;
  }

  std::vector<std::pair<uint64_t, std::string>> wal_paths;
  for (const auto &entry : std::filesystem::directory_iterator(log_dir)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    std::string filename = entry.path().filename().string();
    if (filename.substr(0, 4) != "wal.") {
      continue;
    }
    uint64_t seq = std::stoull(filename.substr(filename.find_last_of('.') + 1));
    wal_paths.emplace_back(seq, entry.path().string());
  }

  // 按 seq 升序重放
  std::sort(wal_paths.begin(), wal_paths.end(),
            [](const std::pair<uint64_t, std::string> &a,
               const std::pair<uint64_t, std::string> &b) {
              return a.first < b.first;
            });

  for (auto &[seq, wal_path] : wal_paths) {
    auto wal_file = FileObj::open(wal_path, false);
    size_t file_size = wal_file.size();
    if (file_size == 0) {
      continue;
    }
    auto slice = wal_file.read_to_slice(0, file_size);
    auto records = Record::decode(slice);
    for (const auto &record : records) {
      if (record.getTrancId() > max_flushed_tranc_id) {
        tranc_records[record.getTrancId()].push_back(record);
      }
    }
  }

  return tranc_records;
}

void WAL::log(const std::vector<Record> &records, bool force_flush) {
  std::unique_lock<std::mutex> lock(mutex_);

  for (const auto &record : records) {
    log_buffer_.push_back(record);
  }

  if (log_buffer_.size() < buffer_size_ && !force_flush) {
    return;
  }
  if (log_buffer_.empty()) {
    return;
  }

  auto pending = std::move(log_buffer_);
  log_buffer_.clear();
  for (const auto &record : pending) {
    std::vector<uint8_t> encoded = record.encode();
    log_file_.append(encoded);
  }
  if (!log_file_.sync()) {
    throw std::runtime_error("Failed to sync WAL file");
  }

  if (log_file_.size() > file_size_limit_) {
    reset_file();
  }
}

// commit 时 强制写入
void WAL::flush() {
  std::unique_lock<std::mutex> lock(mutex_);
  auto pending = std::move(log_buffer_);
  log_buffer_.clear();
  for (const auto &record : pending) {
    std::vector<uint8_t> encoded = record.encode();
    log_file_.append(encoded);
  }
  if (!log_file_.sync()) {
    throw std::runtime_error("Failed to sync WAL file");
  }
}

void WAL::cleaner() {
  while (!stop_cleaner_.load()) {
    // 以较短的粒度睡眠, 便于析构时快速退出
    for (uint64_t slept = 0; slept < clean_interval_ && !stop_cleaner_.load();
         ++slept) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (stop_cleaner_.load()) {
      break;
    }
    cleanWALFile();
  }
}

void WAL::cleanWALFile() {
  std::string dir_path;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t pos = active_log_path_.find_last_of('/');
    dir_path = (pos == std::string::npos) ? "./"
                                          : active_log_path_.substr(0, pos + 1);
  }

  std::vector<std::pair<uint64_t, std::string>> wal_paths;
  for (const auto &entry : std::filesystem::directory_iterator(dir_path)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    std::string filename = entry.path().filename().string();
    if (filename.substr(0, 4) != "wal.") {
      continue;
    }
    uint64_t seq = std::stoull(filename.substr(filename.find_last_of('.') + 1));
    wal_paths.emplace_back(seq, entry.path().string());
  }
  if (wal_paths.size() <= 1) {
    return;
  }
  std::sort(wal_paths.begin(), wal_paths.end(),
            [](const std::pair<uint64_t, std::string> &a,
               const std::pair<uint64_t, std::string> &b) {
              return a.first < b.first;
            });

  uint64_t finished_id = max_finished_tranc_id_;

  // 除了最新的一个文件, 其余只要不含未完成事务就可以删除
  for (size_t idx = 0; idx + 1 < wal_paths.size(); ++idx) {
    const std::string &path = wal_paths[idx].second;
    auto file = FileObj::open(path, false);
    size_t size = file.size();
    bool has_unfinished = false;
    size_t offset = 0;
    while (offset + sizeof(uint16_t) + sizeof(uint64_t) <= size) {
      uint16_t record_size = 0;
      uint64_t tranc_id = 0;
      {
        auto buf = file.read_to_slice(offset, sizeof(uint16_t));
        memcpy(&record_size, buf.data(), sizeof(uint16_t));
        buf = file.read_to_slice(offset + sizeof(uint16_t), sizeof(uint64_t));
        memcpy(&tranc_id, buf.data(), sizeof(uint64_t));
      }
      if (record_size == 0) {
        break;
      }
      if (tranc_id > finished_id) {
        has_unfinished = true;
        break;
      }
      offset += record_size;
    }
    if (!has_unfinished) {
      file.del_file();
    }
  }
}

void WAL::reset_file() {
  // 当前文件写满, 切换到下一个 seq 的文件
  size_t dot = active_log_path_.find_last_of('.');
  uint64_t seq = std::stoull(active_log_path_.substr(dot + 1)) + 1;
  active_log_path_ = active_log_path_.substr(0, dot + 1) + std::to_string(seq);
  log_file_ = FileObj::create_and_write(active_log_path_, {});
}

} // namespace tiny_lsm
