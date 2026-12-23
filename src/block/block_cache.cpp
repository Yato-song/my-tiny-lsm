#include "block/block_cache.h"
#include <algorithm>

namespace tiny_lsm {
BlockCache::BlockCache(size_t capacity, size_t /*k*/) : capacity_(capacity) {}

BlockCache::~BlockCache() = default;

void BlockCache::move_to_front(Entry &entry, Queue &dest) {
  // splice 不会使 position 失效，跨链表移动也不需要重建索引。
  dest.splice(dest.begin(), *entry.queue, entry.position);
  entry.queue = &dest;
}

std::shared_ptr<Block> BlockCache::get(int sst_id, int block_id) {
  std::lock_guard lock(mutex_);
  ++total_requests_;
  auto it = entries_.find({sst_id, block_id});
  if (it == entries_.end() || !it->second.block) {
    // 幽灵命中仍需读盘，等 put 回填成功后才调整目标容量。
    return nullptr;
  }
  ++hit_requests_;
  move_to_front(it->second, mfu_);
  return it->second.block;
}

void BlockCache::evict() {
  // 沿用 BusTub 的边界规则：MRU 达到目标时优先淘汰 MRU 尾部。
  // 外部读者持有独立的 shared_ptr，移除缓存引用无需等待它们释放。
  const bool from_mru = !mru_.empty() &&
                        (mfu_.empty() || mru_.size() >= mru_target_);
  auto &victims = from_mru ? mru_ : mfu_;
  auto &entry = entries_.at(victims.back());
  entry.block.reset();
  move_to_front(entry, from_mru ? mru_ghost_ : mfu_ghost_);
}

void BlockCache::forget_oldest(Queue &ghost) {
  entries_.erase(ghost.back());
  ghost.pop_back();
}

void BlockCache::put(int sst_id, int block_id, std::shared_ptr<Block> block) {
  if (!capacity_ || !block) {
    return;
  }
  std::lock_guard lock(mutex_);
  const Key key{sst_id, block_id};
  auto it = entries_.find(key);
  if (it != entries_.end() && it->second.block) {
    it->second.block = std::move(block);
    move_to_front(it->second, mfu_);
    return;
  }

  if (it != entries_.end()) {
    // B1 命中说明近期数据被过早淘汰，增大 T1 目标。B2 命中则反向调整。
    const auto b1 = mru_ghost_.size();
    const auto b2 = mfu_ghost_.size();
    if (it->second.queue == &mru_ghost_) {
      const auto step = std::max<size_t>(1, b2 / b1);
      mru_target_ += std::min(step, capacity_ - mru_target_);
    } else {
      const auto step = std::max<size_t>(1, b1 / b2);
      mru_target_ -= std::min(step, mru_target_);
    }
    // 出现幽灵记录后驻留区始终满，回填到 T2 前先腾出一个位置。
    evict();
    it->second.block = std::move(block);
    move_to_front(it->second, mfu_);
    return;
  }

  if (mru_.size() + mfu_.size() == capacity_) {
    evict();
  }
  // 新键进入 T1 之前，保证 T1+B1 不超过容量，B1+B2 也不超过容量。
  if (mru_.size() + mru_ghost_.size() == capacity_) {
    forget_oldest(mru_ghost_);
  } else if (mru_ghost_.size() + mfu_ghost_.size() > capacity_) {
    forget_oldest(mfu_ghost_);
  }
  mru_.push_front(key);
  entries_.emplace(key, Entry{&mru_, mru_.begin(), std::move(block)});
}

double BlockCache::hit_rate() const {
  std::lock_guard lock(mutex_);
  return total_requests_ == 0
             ? 0.0
             : static_cast<double>(hit_requests_) / total_requests_;
}
} // namespace tiny_lsm
