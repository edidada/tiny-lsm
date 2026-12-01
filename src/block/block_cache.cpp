#include "../../include/block/block_cache.h"
#include "../../include/block/block.h"
#include <chrono>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace tiny_lsm {
BlockCache::BlockCache(size_t capacity, size_t k)
    : capacity_(capacity), k_(k) {}

BlockCache::~BlockCache() = default;

std::shared_ptr<Block> BlockCache::get(int sst_id, int block_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++total_requests_;

  auto key = std::make_pair(sst_id, block_id);
  auto it = cache_map_.find(key);
  if (it == cache_map_.end()) {
    return nullptr; // 未命中
  }

  ++hit_requests_;
  update_access_count(it->second);
  return it->second->cache_block;
}

void BlockCache::put(int sst_id, int block_id, std::shared_ptr<Block> block) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto key = std::make_pair(sst_id, block_id);
  auto it = cache_map_.find(key);

  if (it != cache_map_.end()) {
    // block 本身不可变, 这里只是防御性更新
    it->second->cache_block = block;
    update_access_count(it->second);
    return;
  }

  while (cache_map_.size() >= capacity_ && !cache_list_less_k.empty()) {
    // LRU-K: 优先淘汰访问次数不足 k 次的项中最近最久未使用的（链表尾部）
    auto victim = cache_list_less_k.back();
    cache_map_.erase(std::make_pair(victim.sst_id, victim.block_id));
    cache_list_less_k.pop_back();
  }
  while (cache_map_.size() >= capacity_ && !cache_list_greater_k.empty()) {
    auto victim = cache_list_greater_k.back();
    cache_map_.erase(std::make_pair(victim.sst_id, victim.block_id));
    cache_list_greater_k.pop_back();
  }

  cache_list_less_k.push_front(CacheItem{sst_id, block_id, block, 1});
  cache_map_[key] = cache_list_less_k.begin();
}

double BlockCache::hit_rate() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return total_requests_ == 0
             ? 0.0
             : static_cast<double>(hit_requests_) / total_requests_;
}

void BlockCache::update_access_count(std::list<CacheItem>::iterator it) {
  ++it->access_count;

  if (it->access_count < k_) {
    // 依然属于低频链表, 移到头部
    cache_list_less_k.splice(cache_list_less_k.begin(), cache_list_less_k, it);
  } else if (it->access_count == k_) {
    // 达到 k 次访问, 升级到高频链表
    CacheItem item = *it;
    cache_list_less_k.erase(it);
    cache_list_greater_k.push_front(item);
    cache_map_[std::make_pair(item.sst_id, item.block_id)] =
        cache_list_greater_k.begin();
  } else {
    // 已在高频链表, 移到头部
    cache_list_greater_k.splice(cache_list_greater_k.begin(),
                                cache_list_greater_k, it);
  }
}
} // namespace tiny_lsm
