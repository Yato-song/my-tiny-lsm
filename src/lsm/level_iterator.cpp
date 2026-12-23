#include "lsm/level_iterator.h"
#include "lsm/engine.h"
#include "sst/concact_iterator.h"
#include "sst/sst.h"
#include <stdexcept>
#include <utility>

namespace tiny_lsm {
Level_Iterator::Level_Iterator(std::shared_ptr<LSMEngine> engine,
                               uint64_t max_tranc_id)
    : engine_(std::move(engine)), max_tranc_id_(max_tranc_id),
      rlock_(engine_->ssts_mtx) {
  // 同 key 时先加入的来源优先。删除标记必须保留到跨层归并之后。
  iter_vec.push_back(std::make_shared<HeapIterator>(
      engine_->memtable.begin(max_tranc_id_, /*skip_delete=*/false)));

  for (const auto &[level, ids] : engine_->level_sst_ids) {
    if (level == 0) {
      // L0 的 SST 范围可能重叠，按从新到旧的顺序分别参与归并。
      for (auto id : ids) {
        iter_vec.push_back(std::make_shared<SstIterator>(
            engine_->ssts.at(id), max_tranc_id_));
      }
      continue;
    }

    // 其他层内部有序且不重叠，每层只需要一路迭代器。
    std::vector<std::shared_ptr<SST>> ssts;
    ssts.reserve(ids.size());
    for (auto id : ids) {
      ssts.push_back(engine_->ssts.at(id));
    }
    iter_vec.push_back(std::make_shared<ConcactIterator>(
        std::move(ssts), max_tranc_id_));
  }
  seek_visible();
}

// 从各子迭代器的当前位置选出全局最小的可见键值对，供构造函数和 operator++ 使用。
// 1. 清空缓存，逐路比较有效子迭代器的当前 key。相同 key 保留先遇到的记录，
//    因为 iter_vec 已按 MemTable、L0（从新到旧）、L1 及更高层的顺序排列。
// 2. 若所有来源都已耗尽，缓存保持为空，表示遍历结束。若选中普通记录，
//    则将其留在 cached_value 中返回，等调用方执行 ++ 时再推进。
// 3. 若选中删除标记（空 value），调用 skip_key 跳过所有来源中的同名记录，
//    避免低优先级的旧值重新出现，然后重复上述过程。
void Level_Iterator::seek_visible() {
  for (;;) {
    cached_value.reset();
    for (const auto &iter : iter_vec) {
      if (!iter->is_valid()) {
        continue;
      }
      auto kv = **iter;
      // 子迭代器已按快照过滤版本。严格小于保证同 key 时保留高优先级来源。
      if (!cached_value || kv.first < cached_value->first) {
        cached_value = std::move(kv);
      }
    }
    // 所有迭代器都已失效 或者 找到了非空记录： 直接返回（记录在cached_value中保存）
    if (!cached_value || !cached_value->second.empty()) {
      return;
    }

    // 找到记录但已删除 所有迭代器都跳过这个key
    skip_key(cached_value->first);
  }
}

// 跳过已返回或已被删除的全局最小 key，保证每个 key 最多输出一次。
// 逐路检查当前记录，只要 key 仍相同就继续推进，以跳过同一路中的连续版本。
// 各路均按 key 升序排列，因此遇到不同的 key 就停下，留给下一轮归并。
void Level_Iterator::skip_key(const std::string &key) {
  for (const auto &iter : iter_vec) {
    while (iter->is_valid() && (**iter).first == key) {
      ++(*iter);
    }
  }
}

BaseIterator &Level_Iterator::operator++() {
  if (is_valid()) {
    skip_key(cached_value->first);
    seek_visible();
  }
  return *this;
}

bool Level_Iterator::operator==(const BaseIterator &other) const {
  const auto *rhs = dynamic_cast<const Level_Iterator *>(&other);
  if (!rhs || is_end() || rhs->is_end()) {
    return rhs && is_end() && rhs->is_end();
  }
  return engine_ == rhs->engine_ && max_tranc_id_ == rhs->max_tranc_id_ &&
         cached_value == rhs->cached_value;
}

bool Level_Iterator::operator!=(const BaseIterator &other) const {
  return !(*this == other);
}

BaseIterator::value_type Level_Iterator::operator*() const {
  return *operator->();
}

BaseIterator::pointer Level_Iterator::operator->() const {
  if (is_end()) {
    throw std::runtime_error("Level_Iterator is invalid");
  }
  return &*cached_value;
}

IteratorType Level_Iterator::get_type() const {
  return IteratorType::LevelIterator;
}

uint64_t Level_Iterator::get_tranc_id() const { return max_tranc_id_; }

bool Level_Iterator::is_end() const { return !cached_value; }

bool Level_Iterator::is_valid() const { return cached_value.has_value(); }
} // namespace tiny_lsm
