#pragma once

#include "block.h"
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <cstddef>
#include <unordered_map>
#include <utility>


namespace tiny_lsm {

// 保留旧版公开类型，ARC 不依赖访问计数。
struct CacheItem {
  int sst_id;
  int block_id;
  std::shared_ptr<Block> cache_block;
  uint64_t access_count;
};

// 自定义哈希函数
struct pair_hash {
  template <class T1, class T2>
  std::size_t operator()(const std::pair<T1, T2> &p) const {
    auto hash1 = std::hash<T1>{}(p.first);
    auto hash2 = std::hash<T2>{}(p.second);
    return hash1 ^ (hash2 + 0x9e3779b9U + (hash1 << 6) + (hash1 >> 2));
  }
};

// 自定义相等比较函数
struct pair_equal {
  template <class T1, class T2>
  bool operator()(const std::pair<T1, T2> &lhs,
                  const std::pair<T1, T2> &rhs) const {
    return lhs.first == rhs.first && lhs.second == rhs.second;
  }
};

// 定义缓存池
class BlockCache {
public:
  // 保留原有 k 参数兼容 LRU-K 配置，ARC 自动调整目标容量。
  BlockCache(size_t capacity, size_t k);
  ~BlockCache();

  // 获取缓存项
  std::shared_ptr<Block> get(int sst_id, int block_id);

  // 插入缓存项
  void put(int sst_id, int block_id, std::shared_ptr<Block> data);

  // 获取缓存命中率
  double hit_rate() const;

private:
  using Key = std::pair<int, int>;
  using Queue = std::list<Key>;
  struct Entry {
    Queue *queue;
    Queue::iterator position;
    std::shared_ptr<Block> block; // 幽灵记录不持有 Block
  };

  // 以下操作均由调用者持锁。四条链表的头部都是最近访问或淘汰的项。
  void move_to_front(Entry &entry, Queue &dest);
  void evict();
  void forget_oldest(Queue &ghost);

  const size_t capacity_;
  size_t mru_target_ = 0;
  Queue mru_, mfu_;             // T1 首次访问，T2 重复访问
  Queue mru_ghost_, mfu_ghost_; // B1、B2 仅记录被淘汰的键
  std::unordered_map<Key, Entry, pair_hash, pair_equal> entries_;
  mutable std::mutex mutex_;
  size_t total_requests_ = 0;
  size_t hit_requests_ = 0;
};
} // namespace tiny_lsm
