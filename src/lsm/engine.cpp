#include "../../include/lsm/engine.h"
#include "../../include/config/config.h"
#include "../../include/consts.h"
#include "../../include/logger/logger.h"
#include "../../include/lsm/level_iterator.h"
#include "../../include/sst/concact_iterator.h"
#include "../../include/sst/sst.h"
#include "../../include/sst/sst_iterator.h"
#include "spdlog/spdlog.h"
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <utility>
#include <vector>

namespace tiny_lsm {

// *********************** LSMEngine ***********************
LSMEngine::LSMEngine(std::string path) : data_dir(path) {
  // 初始化日志
  init_spdlog_file();

  block_cache = std::make_shared<BlockCache>(
      TomlConfig::getInstance().getLsmBlockCacheCapacity(),
      TomlConfig::getInstance().getLsmBlockCacheK());

  if (!std::filesystem::exists(path)) {
    spdlog::info("LSMEngine--DB path does not exist, creating: {}", path);
    std::filesystem::create_directories(path);
    return;
  }

  // 从数据目录恢复已存在的 SST
  spdlog::info("LSMEngine--Loading data directory: {} ...", path);
  std::unique_lock<std::shared_mutex> lock(ssts_mtx);
  for (const auto &entry : std::filesystem::directory_iterator(path)) {
    if (!entry.is_regular_file()) {
      continue;
    }

    std::string filename = entry.path().filename().string();
    // 文件名格式: sst_{id}.level
    if (filename.rfind("sst_", 0) != 0) {
      continue;
    }

    size_t dot_pos = filename.find('.');
    if (dot_pos == std::string::npos || dot_pos + 1 >= filename.size()) {
      continue;
    }

    size_t level = std::stoull(filename.substr(dot_pos + 1));
    size_t sst_id = std::stoull(filename.substr(4, dot_pos - 4));

    next_sst_id = std::max(sst_id, next_sst_id);
    cur_max_level = std::max(level, cur_max_level);

    std::string sst_path = get_sst_path(sst_id, level);
    auto sst = SST::open(sst_id, FileObj::open(sst_path, false), block_cache);
    ssts[sst_id] = sst;
    level_sst_ids[level].push_back(sst_id);

    spdlog::info("LSMEngine--Loaded SST: {} successfully", sst_path);
  }
  next_sst_id++;

  for (auto &[level, sst_id_list] : level_sst_ids) {
    std::sort(sst_id_list.begin(), sst_id_list.end());
    if (level == 0) {
      // L0 内 sst 之间 key 有重叠, id 越大越新, 需要排在前面
      std::reverse(sst_id_list.begin(), sst_id_list.end());
    }
  }
}

LSMEngine::~LSMEngine() = default;

std::optional<std::pair<std::string, uint64_t>>
LSMEngine::get(const std::string &key, uint64_t tranc_id) {
  // 1. memtable
  auto mem_res = memtable.get(key, tranc_id);
  if (mem_res.is_valid()) {
    if (!mem_res.get_value().empty()) {
      return std::make_pair(mem_res.get_value(), mem_res.get_tranc_id());
    }
    // 空值代表墓碑, 说明该 key 已被删除
    return std::nullopt;
  }

  // 2. L0 (key 有重叠, 新的 sst 优先)
  std::shared_lock<std::shared_mutex> rlock(ssts_mtx);
  auto l0_it = level_sst_ids.find(0);
  if (l0_it != level_sst_ids.end()) {
    for (auto &sst_id : l0_it->second) {
      auto &sst = ssts[sst_id];
      auto it = sst->get(key, tranc_id);
      if (it != sst->end()) {
        if (!it->second.empty()) {
          return std::make_pair(it->second, it.get_tranc_id());
        }
        return std::nullopt;
      }
    }
  }

  // 3. 其他层 (层内 key 无重叠, 可二分)
  for (size_t level = 1; level <= cur_max_level; ++level) {
    auto level_it = level_sst_ids.find(level);
    if (level_it == level_sst_ids.end()) {
      continue;
    }
    const std::deque<size_t> &ids = level_it->second;

    size_t left = 0;
    size_t right = ids.size();
    while (left < right) {
      size_t mid = left + (right - left) / 2;
      auto &sst = ssts[ids[mid]];
      if (key < sst->get_first_key()) {
        right = mid;
      } else if (key > sst->get_last_key()) {
        left = mid + 1;
      } else {
        auto it = sst->get(key, tranc_id);
        if (it.is_valid()) {
          if (!it->second.empty()) {
            return std::make_pair(it->second, it.get_tranc_id());
          }
          return std::nullopt;
        }
        break;
      }
    }
  }

  return std::nullopt;
}

std::vector<
    std::pair<std::string, std::optional<std::pair<std::string, uint64_t>>>>
LSMEngine::get_batch(const std::vector<std::string> &keys, uint64_t tranc_id) {
  auto results = memtable.get_batch(keys, tranc_id);

  // 是否还有未在 memtable 命中的 key
  bool need_search_sst = std::any_of(
      results.begin(), results.end(),
      [](const auto &result) { return !result.second.has_value(); });
  if (!need_search_sst) {
    return results;
  }

  std::shared_lock<std::shared_mutex> rlock(ssts_mtx);

  // 1. L0
  auto l0_it = level_sst_ids.find(0);
  if (l0_it != level_sst_ids.end()) {
    for (auto &[key, value] : results) {
      if (value.has_value()) {
        continue;
      }
      for (auto &sst_id : l0_it->second) {
        auto &sst = ssts[sst_id];
        auto it = sst->get(key, tranc_id);
        if (it == sst->end()) {
          continue;
        }
        if (!it->second.empty()) {
          value = std::make_pair(it->second, it.get_tranc_id());
        }
        break;
      }
    }
  }

  // 2. 其他层
  for (size_t level = 1; level <= cur_max_level; ++level) {
    auto level_it = level_sst_ids.find(level);
    if (level_it == level_sst_ids.end()) {
      continue;
    }
    const std::deque<size_t> &ids = level_it->second;

    for (auto &[key, value] : results) {
      if (value.has_value()) {
        continue;
      }
      size_t left = 0;
      size_t right = ids.size();
      while (left < right) {
        size_t mid = left + (right - left) / 2;
        auto &sst = ssts[ids[mid]];
        if (key < sst->get_first_key()) {
          right = mid;
        } else if (key > sst->get_last_key()) {
          left = mid + 1;
        } else {
          auto it = sst->get(key, tranc_id);
          if (it.is_valid() && !it->second.empty()) {
            value = std::make_pair(it->second, it.get_tranc_id());
          }
          break;
        }
      }
    }
  }

  return results;
}

std::optional<std::pair<std::string, uint64_t>>
LSMEngine::sst_get_(const std::string &key, uint64_t tranc_id) {
  std::shared_lock<std::shared_mutex> rlock(ssts_mtx);

  auto l0_it = level_sst_ids.find(0);
  if (l0_it != level_sst_ids.end()) {
    for (auto &sst_id : l0_it->second) {
      auto &sst = ssts[sst_id];
      auto it = sst->get(key, tranc_id);
      if (it != sst->end()) {
        if (!it->second.empty()) {
          return std::make_pair(it->second, it.get_tranc_id());
        }
        return std::nullopt;
      }
    }
  }

  for (size_t level = 1; level <= cur_max_level; ++level) {
    auto level_it = level_sst_ids.find(level);
    if (level_it == level_sst_ids.end()) {
      continue;
    }
    const std::deque<size_t> &ids = level_it->second;

    size_t left = 0;
    size_t right = ids.size();
    while (left < right) {
      size_t mid = left + (right - left) / 2;
      auto &sst = ssts[ids[mid]];
      if (key < sst->get_first_key()) {
        right = mid;
      } else if (key > sst->get_last_key()) {
        left = mid + 1;
      } else {
        auto it = sst->get(key, tranc_id);
        if (it.is_valid()) {
          if (!it->second.empty()) {
            return std::make_pair(it->second, it.get_tranc_id());
          }
          return std::nullopt;
        }
        break;
      }
    }
  }

  return std::nullopt;
}

uint64_t LSMEngine::put(const std::string &key, const std::string &value,
                        uint64_t tranc_id) {
  memtable.put(key, value, tranc_id);

  if (memtable.get_total_size() >=
      TomlConfig::getInstance().getLsmTolMemSizeLimit()) {
    return flush();
  }
  return 0;
}

uint64_t LSMEngine::put_batch(
    const std::vector<std::pair<std::string, std::string>> &kvs,
    uint64_t tranc_id) {
  memtable.put_batch(kvs, tranc_id);

  if (memtable.get_total_size() >=
      TomlConfig::getInstance().getLsmTolMemSizeLimit()) {
    return flush();
  }
  return 0;
}

uint64_t LSMEngine::remove(const std::string &key, uint64_t tranc_id) {
  // LSM 中的删除即写入空值墓碑
  memtable.remove(key, tranc_id);

  if (memtable.get_total_size() >=
      TomlConfig::getInstance().getLsmTolMemSizeLimit()) {
    return flush();
  }
  return 0;
}

uint64_t LSMEngine::remove_batch(const std::vector<std::string> &keys,
                                 uint64_t tranc_id) {
  memtable.remove_batch(keys, tranc_id);

  if (memtable.get_total_size() >=
      TomlConfig::getInstance().getLsmTolMemSizeLimit()) {
    return flush();
  }
  return 0;
}

void LSMEngine::clear() {
  memtable.clear();
  level_sst_ids.clear();
  ssts.clear();
  // 清空当前文件夹的所有内容
  try {
    for (const auto &entry : std::filesystem::directory_iterator(data_dir)) {
      if (!entry.is_regular_file()) {
        continue;
      }
      std::filesystem::remove(entry.path());
      spdlog::info("LSMEngine--clear file {} successfully.",
                   entry.path().string());
    }
  } catch (const std::filesystem::filesystem_error &e) {
    spdlog::error("Error clearing directory: {}", e.what());
  }
}

uint64_t LSMEngine::flush() {
  if (memtable.get_total_size() == 0) {
    return 0;
  }

  std::unique_lock<std::shared_mutex> lock(ssts_mtx);

  // 1. L0 的 sst 数量达到阈值, 需要先 compaction 到 L1
  auto l0_it = level_sst_ids.find(0);
  if (l0_it != level_sst_ids.end() &&
      l0_it->second.size() >=
          static_cast<size_t>(
              TomlConfig::getInstance().getLsmSstLevelRatio())) {
    full_compact(0);
  }

  size_t new_sst_id = next_sst_id++;
  SSTBuilder builder(TomlConfig::getInstance().getLsmBlockSize(), true);

  std::string sst_path = get_sst_path(new_sst_id, 0);
  auto new_sst =
      memtable.flush_last(builder, sst_path, new_sst_id, block_cache);
  if (new_sst == nullptr) {
    return 0;
  }

  ssts[new_sst_id] = new_sst;
  level_sst_ids[0].push_front(new_sst_id);

  spdlog::info("LSMEngine--Flush: Memtable flushed to SST with new sst_id={}, "
               "level=0",
               new_sst_id);

  return new_sst->get_tranc_id_range().second;
}

std::string LSMEngine::get_sst_path(size_t sst_id, size_t target_level) {
  // sst的文件路径格式为: data_dir/sst_<sst_id>，sst_id格式化为32位数字
  std::stringstream ss;
  ss << data_dir << "/sst_" << std::setfill('0') << std::setw(32) << sst_id
     << '.' << target_level;
  return ss.str();
}

std::optional<std::pair<TwoMergeIterator, TwoMergeIterator>>
LSMEngine::lsm_iters_monotony_predicate(
    uint64_t tranc_id, std::function<int(const std::string &)> predicate) {
  auto mem_result = memtable.iters_monotony_predicate(tranc_id, predicate);

  std::vector<SearchItem> item_vec;
  for (auto &[sst_level, sst_ids] : level_sst_ids) {
    for (auto &sst_id : sst_ids) {
      auto sst = ssts[sst_id];
      auto result = sst_iters_monotony_predicate(sst, tranc_id, predicate);
      if (!result.has_value()) {
        continue;
      }

      auto [it_begin, it_end] = result.value();
      for (; it_begin != it_end && it_begin.is_valid(); ++it_begin) {
        if (tranc_id != 0 && it_begin.get_tranc_id() > tranc_id) {
          continue;
        }
        if (!item_vec.empty() && item_vec.back().key_ == it_begin.key()) {
          continue;
        }
        // sst_id 越大表示越新, 取反使其优先位于堆顶
        item_vec.emplace_back(it_begin.key(), it_begin.value(), -sst_id,
                              sst_level, it_begin.get_tranc_id());
      }
    }
  }

  std::shared_ptr<HeapIterator> sst_iter_ptr =
      std::make_shared<HeapIterator>(item_vec, tranc_id);

  if (!mem_result.has_value() && item_vec.empty()) {
    return std::nullopt;
  }

  if (mem_result.has_value()) {
    auto [mem_start, mem_end] = mem_result.value();
    std::shared_ptr<HeapIterator> mem_start_ptr =
        std::make_shared<HeapIterator>();
    *mem_start_ptr = mem_start;
    auto start = TwoMergeIterator(mem_start_ptr, sst_iter_ptr, tranc_id);
    return std::make_optional<std::pair<TwoMergeIterator, TwoMergeIterator>>(
        start, TwoMergeIterator{});
  }

  auto start = TwoMergeIterator(std::make_shared<HeapIterator>(), sst_iter_ptr,
                                tranc_id);
  return std::make_optional<std::pair<TwoMergeIterator, TwoMergeIterator>>(
      start, TwoMergeIterator{});
}

Level_Iterator LSMEngine::begin(uint64_t tranc_id) {
  return Level_Iterator(shared_from_this(), tranc_id);
}

Level_Iterator LSMEngine::end() { return Level_Iterator{}; }

void LSMEngine::full_compact(size_t src_level) {
  // 递归地把下一层也压实, 避免下一层超限
  auto next_it = level_sst_ids.find(src_level + 1);
  if (next_it != level_sst_ids.end() &&
      next_it->second.size() >=
          static_cast<size_t>(
              TomlConfig::getInstance().getLsmSstLevelRatio())) {
    full_compact(src_level + 1);
  }

  spdlog::debug("LSMEngine--Compaction: from level{} to level{}", src_level,
                src_level + 1);

  auto old_level_id_x = level_sst_ids[src_level];
  auto old_level_id_y = level_sst_ids[src_level + 1];

  std::vector<size_t> lx_ids(old_level_id_x.begin(), old_level_id_x.end());
  std::vector<size_t> ly_ids(old_level_id_y.begin(), old_level_id_y.end());

  std::vector<std::shared_ptr<SST>> new_ssts;
  if (src_level == 0) {
    // L0 内 key 有重叠, 需要先归并
    new_ssts = full_l0_l1_compact(lx_ids, ly_ids);
  } else {
    new_ssts = full_common_compact(lx_ids, ly_ids, src_level + 1);
  }

  // 删除旧的 sst 文件与索引
  for (auto &old_sst_id : old_level_id_x) {
    if (ssts.count(old_sst_id)) {
      ssts[old_sst_id]->del_sst();
      ssts.erase(old_sst_id);
    }
  }
  for (auto &old_sst_id : old_level_id_y) {
    if (ssts.count(old_sst_id)) {
      ssts[old_sst_id]->del_sst();
      ssts.erase(old_sst_id);
    }
  }
  level_sst_ids[src_level].clear();
  level_sst_ids[src_level + 1].clear();

  cur_max_level = std::max(cur_max_level, src_level + 1);

  for (auto &new_sst : new_ssts) {
    level_sst_ids[src_level + 1].push_back(new_sst->get_sst_id());
    ssts[new_sst->get_sst_id()] = new_sst;
  }
  std::sort(level_sst_ids[src_level + 1].begin(),
            level_sst_ids[src_level + 1].end());

  spdlog::debug("LSMEngine--Compaction: finished, new SSTs at level{}",
                src_level + 1);
}

std::vector<std::shared_ptr<SST>>
LSMEngine::full_l0_l1_compact(std::vector<size_t> &l0_ids,
                              std::vector<size_t> &l1_ids) {
  std::vector<SstIterator> l0_iters;
  std::vector<std::shared_ptr<SST>> l1_ssts;

  for (auto id : l0_ids) {
    l0_iters.push_back(ssts[id]->begin(0));
  }
  for (auto id : l1_ids) {
    l1_ssts.push_back(ssts[id]);
  }

  // L0 内部先按 sst_id 归并(新的优先)
  auto [l0_begin, l0_end] = SstIterator::merge_sst_iterator(l0_iters, 0);
  std::shared_ptr<HeapIterator> l0_begin_ptr = std::make_shared<HeapIterator>();
  *l0_begin_ptr = l0_begin;

  std::shared_ptr<ConcactIterator> old_l1_begin_ptr =
      std::make_shared<ConcactIterator>(l1_ssts, 0);

  // L0 整体比 L1 新, 因此 L0 作为 it_a
  TwoMergeIterator l0_l1_begin(l0_begin_ptr, old_l1_begin_ptr, 0);

  return gen_sst_from_iter(
      l0_l1_begin,
      TomlConfig::getInstance().getLsmPerMemSizeLimit() *
          static_cast<size_t>(TomlConfig::getInstance().getLsmSstLevelRatio()),
      1);
}

std::vector<std::shared_ptr<SST>>
LSMEngine::full_common_compact(std::vector<size_t> &lx_ids,
                               std::vector<size_t> &ly_ids, size_t level_y) {
  std::vector<std::shared_ptr<SST>> lx_ssts;
  std::vector<std::shared_ptr<SST>> ly_ssts;

  for (auto id : lx_ids) {
    lx_ssts.push_back(ssts[id]);
  }
  for (auto id : ly_ids) {
    ly_ssts.push_back(ssts[id]);
  }

  std::shared_ptr<ConcactIterator> old_lx_begin_ptr =
      std::make_shared<ConcactIterator>(lx_ssts, 0);
  std::shared_ptr<ConcactIterator> old_ly_begin_ptr =
      std::make_shared<ConcactIterator>(ly_ssts, 0);

  // 上层(level_y-1)数据更新, 作为 it_a
  TwoMergeIterator lx_ly_begin(old_lx_begin_ptr, old_ly_begin_ptr, 0);

  return gen_sst_from_iter(lx_ly_begin, LSMEngine::get_sst_size(level_y),
                           level_y);
}

std::vector<std::shared_ptr<SST>>
LSMEngine::gen_sst_from_iter(BaseIterator &iter, size_t target_sst_size,
                             size_t target_level) {
  std::vector<std::shared_ptr<SST>> new_ssts;
  SSTBuilder new_sst_builder(TomlConfig::getInstance().getLsmBlockSize(), true);

  while (iter.is_valid() && !iter.is_end()) {
    new_sst_builder.add((*iter).first, (*iter).second, 0);
    ++iter;

    if (new_sst_builder.estimated_size() >= target_sst_size) {
      size_t sst_id = next_sst_id++;
      std::string sst_path = get_sst_path(sst_id, target_level);
      new_ssts.push_back(new_sst_builder.build(sst_id, sst_path, block_cache));
      spdlog::debug("LSMEngine--Compaction: generated SST{} at level{}", sst_id,
                    target_level);
      new_sst_builder =
          SSTBuilder(TomlConfig::getInstance().getLsmBlockSize(), true);
    }
  }

  if (new_sst_builder.estimated_size() > 0) {
    size_t sst_id = next_sst_id++;
    std::string sst_path = get_sst_path(sst_id, target_level);
    new_ssts.push_back(new_sst_builder.build(sst_id, sst_path, block_cache));
    spdlog::debug("LSMEngine--Compaction: generated SST{} at level{}", sst_id,
                  target_level);
  }

  return new_ssts;
}

size_t LSMEngine::get_sst_size(size_t level) {
  if (level == 0) {
    return TomlConfig::getInstance().getLsmPerMemSizeLimit();
  }
  return TomlConfig::getInstance().getLsmPerMemSizeLimit() *
         static_cast<size_t>(
             std::pow(TomlConfig::getInstance().getLsmSstLevelRatio(), level));
}

// *********************** LSM ***********************
LSM::LSM(std::string path)
    : engine(std::make_shared<LSMEngine>(path)),
      tran_manager_(std::make_shared<TranManager>(path)) {
  tran_manager_->set_engine(engine);

  // 重放 WAL 中尚未刷盘的已提交事务
  auto recover_res = tran_manager_->check_recover();
  for (auto &[tranc_id, records] : recover_res) {
    tran_manager_->update_max_finished_tranc_id(tranc_id);
    for (auto &record : records) {
      if (record.getOperationType() == OperationType::PUT) {
        engine->put(record.getKey(), record.getValue(), tranc_id);
      } else if (record.getOperationType() == OperationType::DELETE) {
        engine->remove(record.getKey(), tranc_id);
      }
    }
    spdlog::debug("LSM--Recover: recovered transaction with tranc_id={}",
                  tranc_id);
  }
  tran_manager_->init_new_wal();
}

LSM::~LSM() {
  flush_all();
  tran_manager_->write_tranc_id_file();
}

std::optional<std::string> LSM::get(const std::string &key, bool tranc_off) {
  auto tranc_id = tranc_off ? 0 : tran_manager_->getNextTransactionId();
  auto res = engine->get(key, tranc_id);

  if (res.has_value()) {
    return res.value().first;
  }
  return std::nullopt;
}

std::vector<std::pair<std::string, std::optional<std::string>>>
LSM::get_batch(const std::vector<std::string> &keys) {
  // 1. 获取事务ID
  auto tranc_id = tran_manager_->getNextTransactionId();

  // 2. 调用 engine 的批量查询接口
  auto batch_results = engine->get_batch(keys, tranc_id);

  // 3. 构造最终结果
  std::vector<std::pair<std::string, std::optional<std::string>>> results;
  for (const auto &[key, value] : batch_results) {
    if (value.has_value()) {
      results.emplace_back(key, value->first); // 提取值部分
    } else {
      results.emplace_back(key, std::nullopt); // 键不存在
    }
  }

  return results;
}

void LSM::put(const std::string &key, const std::string &value,
              bool tranc_off) {
  auto tranc_id = tranc_off ? 0 : tran_manager_->getNextTransactionId();
  engine->put(key, value, tranc_id);
}

void LSM::put_batch(
    const std::vector<std::pair<std::string, std::string>> &kvs) {
  auto tranc_id = tran_manager_->getNextTransactionId();
  engine->put_batch(kvs, tranc_id);
}
void LSM::remove(const std::string &key) {
  auto tranc_id = tran_manager_->getNextTransactionId();
  engine->remove(key, tranc_id);
}

void LSM::remove_batch(const std::vector<std::string> &keys) {
  auto tranc_id = tran_manager_->getNextTransactionId();
  engine->remove_batch(keys, tranc_id);
}

void LSM::clear() { engine->clear(); }

void LSM::flush() {
  auto max_tranc_id = engine->flush();
  if (max_tranc_id != 0) {
    tran_manager_->update_max_flushed_tranc_id(max_tranc_id);
  }
}

void LSM::flush_all() {
  while (engine->memtable.get_total_size() > 0) {
    auto max_tranc_id = engine->flush();
    tran_manager_->update_max_flushed_tranc_id(max_tranc_id);
  }
}

LSM::LSMIterator LSM::begin(uint64_t tranc_id) {
  return engine->begin(tranc_id);
}

LSM::LSMIterator LSM::end() { return engine->end(); }

std::optional<std::pair<TwoMergeIterator, TwoMergeIterator>>
LSM::lsm_iters_monotony_predicate(
    uint64_t tranc_id, std::function<int(const std::string &)> predicate) {
  return engine->lsm_iters_monotony_predicate(tranc_id, predicate);
}

// 开启一个事务
std::shared_ptr<TranContext>
LSM::begin_tran(const IsolationLevel &isolation_level) {
  auto tranc_context = tran_manager_->new_tranc(isolation_level);
  spdlog::info("LSM--begin_tran: started transaction with tranc_id={}",
               tranc_context->tranc_id_);
  return tranc_context;
}

void LSM::set_log_level(const std::string &level) { reset_log_level(level); }
} // namespace tiny_lsm
