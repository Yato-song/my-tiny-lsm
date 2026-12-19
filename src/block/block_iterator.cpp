#include "block/block_iterator.h"
#include "block/block.h"
#include <cstdint>
#include <memory>
#include <stdexcept>

namespace tiny_lsm {
BlockIterator::BlockIterator(std::shared_ptr<Block> b, size_t index,
                             uint64_t tranc_id, bool keep_all_versions)
    : block(std::move(b)), current_index(index), tranc_id_(tranc_id),
      cached_value(std::nullopt), keep_all_versions_(keep_all_versions) {
  skip_by_tranc_id();
}

BlockIterator::BlockIterator(std::shared_ptr<Block> b, const std::string &key,
                             uint64_t tranc_id, bool keep_all_versions)
    : block(std::move(b)), current_index(0), tranc_id_(tranc_id),
      keep_all_versions_(keep_all_versions) {
  // 二分查找已处理事务可见性，找不到指定 key 时直接指向尾后位置。
  if (block) {
    current_index = block->get_idx_binary(key, tranc_id).value_or(block->size());
  }
}

BlockIterator::pointer BlockIterator::operator->() const {
  update_current();
  return &(*cached_value);
}

BlockIterator &BlockIterator::operator++() {
  if (is_end()) {
    return *this;
  }

  // 普通遍历每个 key 只返回一个版本，保留全部版本时逐条前进。
  if (keep_all_versions_) {
    ++current_index;
  } else {
    const auto key = block->get_key_at(block->get_offset_at(current_index));
    do {
      ++current_index;
    } while (block->is_same_key(current_index, key));
  }

  cached_value.reset();
  skip_by_tranc_id();
  return *this;
}

bool BlockIterator::operator==(const BlockIterator &other) const {
  return block == other.block && (!block || current_index == other.current_index);
}

bool BlockIterator::operator!=(const BlockIterator &other) const {
  return !(*this == other);
}

BlockIterator::value_type BlockIterator::operator*() const {
  update_current();
  return *cached_value;
}

bool BlockIterator::is_end() const {
  return !block || current_index >= block->size();
}

uint64_t BlockIterator::get_cur_tranc_id() const {
  if (is_end()) {
    return 0;
  }
  return block->get_tranc_id_at(block->get_offset_at(current_index));
}

void BlockIterator::update_current() const {
  if (is_end()) {
    throw std::out_of_range("Iterator out of range");
  }

  // * 和 -> 共用当前键值对，只有移动迭代器后才需要重新解码。
  if (!cached_value) {
    const size_t offset = block->get_offset_at(current_index);
    cached_value.emplace(block->get_key_at(offset), block->get_value_at(offset));
  }
}

void BlockIterator::skip_by_tranc_id() {
  // 事务 ID 为 0 时所有版本都可见，否则跳过查询事务之后写入的记录。
  if (tranc_id_ == 0) {
    return;
  }
  while (!is_end() && get_cur_tranc_id() > tranc_id_) {
    ++current_index;
  }
}
} // namespace tiny_lsm
