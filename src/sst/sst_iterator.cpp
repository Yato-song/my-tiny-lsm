#include "sst/sst_iterator.h"
#include "sst/sst.h"
#include <algorithm>
#include <cstddef>
#include <optional>
#include <stdexcept>

namespace tiny_lsm {

// predicate返回值:
//   0: 谓词
//   >0: 不满足谓词, 需要向右移动
//   <0: 不满足谓词, 需要向左移动
std::optional<std::pair<SstIterator, SstIterator>> sst_iters_monotony_predicate(
    std::shared_ptr<SST> sst, uint64_t tranc_id,
    std::function<int(const std::string &)> predicate) {
  if (!sst || sst->meta_entries.empty()) {
    return std::nullopt;
  }

  // 先在内存中排除整块偏左或偏右的情况，得到候选块区间 [first, limit)。
  const auto &metas = sst->meta_entries;
  auto first = std::partition_point(metas.begin(), metas.end(),
      [&](const BlockMeta &meta) { return predicate(meta.last_key) > 0; });
  auto limit = std::partition_point(first, metas.end(),
      [&](const BlockMeta &meta) { return predicate(meta.first_key) >= 0; });

  // 从两端向内查找可见记录，中间的块留到迭代时再读取。
  const auto query_block = [&](size_t idx) {
    return sst->read_block(idx)->get_monotony_predicate_iters(tranc_id, predicate);
  };
  while (first != limit) {
    const size_t first_idx = first - metas.begin();
    auto range = query_block(first_idx);
    if (!range) {
      ++first;
      continue;
    }

    // 直接复用块内迭代器，避免构造时额外读取 SST 的首块。
    SstIterator begin(nullptr, tranc_id);
    begin.m_sst = sst;
    begin.set_block_idx(first_idx);
    begin.set_block_it(range->first);

    size_t last_idx = first_idx;
    auto block_end = range->second;
    while (--limit != first) {
      const size_t idx = limit - metas.begin();
      if (auto last_range = query_block(idx)) {
        last_idx = idx;
        block_end = last_range->second;
        break;
      }
    }

    // 块内的尾后位置要转换为 SST 的下一条可见记录，才能与 ++ 的结果相等。
    SstIterator end(nullptr, tranc_id);
    end.m_sst = sst;
    if (block_end->is_end()) {
      end.seek_first_visible_block(last_idx + 1);
    } else {
      end.set_block_idx(last_idx);
      end.set_block_it(std::move(block_end));
    }
    return std::make_pair(std::move(begin), std::move(end));
  }
  return std::nullopt;
}

SstIterator::SstIterator(std::shared_ptr<SST> sst, uint64_t tranc_id,
                         bool keep_all_versions)
    : m_sst(sst), m_block_idx(0), m_block_it(nullptr), max_tranc_id_(tranc_id),
      keep_all_versions_(keep_all_versions) {
  if (m_sst) {
    seek_first();
  }
}

SstIterator::SstIterator(std::shared_ptr<SST> sst, const std::string &key,
                         uint64_t tranc_id, bool keep_all_versions)
    : m_sst(sst), m_block_idx(0), m_block_it(nullptr), max_tranc_id_(tranc_id),
      keep_all_versions_(keep_all_versions) {
  if (m_sst) {
    seek(key);
  }
}

void SstIterator::set_block_idx(size_t idx) { m_block_idx = idx; }
void SstIterator::set_block_it(std::shared_ptr<BlockIterator> it) {
  m_block_it = std::move(it);
  cached_value.reset();
}

void SstIterator::seek_first() {
  seek_first_visible_block(0);
}

// start表示sst中的Block的index，从此Bolck开始找出第一个可访问的Block并构造SstIterator
void SstIterator::seek_first_visible_block(size_t start) {
  const size_t count = m_sst ? m_sst->num_blocks() : 0;
  // 一个块中的所有版本都可能不可见，继续向后找，直到遇到可读记录。
  for (size_t idx = start; idx < count; ++idx) {
    // 读取下一个block
    auto block = m_sst->read_block(idx);
    auto it = std::make_shared<BlockIterator>(block, 0, max_tranc_id_,
                                              keep_all_versions_);
    if (!it->is_end()) {
      m_block_idx = idx;
      set_block_it(std::move(it));
      return;
    }
  }

  // 没有下一个block
  m_block_idx = count;
  set_block_it(nullptr);
}

void SstIterator::seek(const std::string &key) {
  if (!m_sst) {
    return;
  }

  // 先定位候选块，再由 BlockIterator 精确匹配 key 和可见版本。
  const int64_t idx = m_sst->find_block_idx(key);
  if (idx >= 0) {
    auto block = m_sst->read_block(idx);
    auto it = std::make_shared<BlockIterator>(block, key, max_tranc_id_,
                                              keep_all_versions_);
    if (!it->is_end()) {
      m_block_idx = idx;
      set_block_it(std::move(it));
      return;
    }
    // block 中找不到
  }
  // 置为 end
  // TODO: 这个边界情况需要添加单元测试
  m_block_idx = m_sst->num_blocks();
  set_block_it(nullptr);
}

std::string SstIterator::key() {
  if (!m_block_it) {
    throw std::runtime_error("Iterator is invalid");
  }
  return (*m_block_it)->first;
}

std::string SstIterator::value() {
  if (!m_block_it) {
    throw std::runtime_error("Iterator is invalid");
  }
  return m_sst->resolve_value((*m_block_it)->second);
}

BaseIterator &SstIterator::operator++() {
  if (!m_block_it) { 
    // block iterator为nullptr表示当前所在位置是end()
    return *this;
  }

  // 设计：写时复制
  // 复制出来的 SST 迭代器可以独立移动，底层 Block 仍然共享。
  if (m_block_it.use_count() > 1) {
    // SstIterator默认拷贝构造函数不会进行深拷贝
    // 进行过拷贝构造，有不同的SstIterator在使用底层同一个BlockIterator对象。所以此时为了保持多个SstIterator相互独立，要进行深拷贝
    m_block_it = std::make_shared<BlockIterator>(*m_block_it);
  }
  cached_value.reset();
  ++(*m_block_it);
  if (m_block_it->is_end()) {
    seek_first_visible_block(m_block_idx + 1);
  }
  return *this;
}

bool SstIterator::operator==(const BaseIterator &other) const {
  if (other.get_type() != IteratorType::SstIterator) {
    return false;
  }
  const auto &other2 = dynamic_cast<const SstIterator &>(other);
  if (m_sst != other2.m_sst || m_block_idx != other2.m_block_idx) {
    return false;
  }

  if (!m_block_it && !other2.m_block_it) {
    return true;
  }

  if (!m_block_it || !other2.m_block_it) {
    return false;
  }

  // 同一个块可能被分别解码成不同的对象，比较块内索引即可。
  return m_block_it->index() == other2.m_block_it->index();
}

bool SstIterator::operator!=(const BaseIterator &other) const {
  return !(*this == other);
}

SstIterator::value_type SstIterator::operator*() const {
  update_current();
  return *cached_value;
}

IteratorType SstIterator::get_type() const { return IteratorType::SstIterator; }

uint64_t SstIterator::get_tranc_id() const {
  if (keep_all_versions_ && m_block_it) {
    return m_block_it->get_cur_tranc_id();
  }
  return max_tranc_id_;
}
bool SstIterator::is_end() const { return !m_block_it; }

bool SstIterator::is_valid() const {
  return m_block_it && !m_block_it->is_end() &&
         m_block_idx < m_sst->num_blocks();
}
SstIterator::pointer SstIterator::operator->() const {
  update_current();
  return &(*cached_value);
}

void SstIterator::update_current() const {
  if (!is_valid()) {
    throw std::runtime_error("Iterator is invalid");
  }
  if (!cached_value) {
    auto raw = *(*m_block_it);
    raw.second = m_sst->resolve_value(raw.second);
    cached_value = raw;
  }
}

uint64_t SstIterator::get_cur_tranc_id() const {
  if (!m_block_it) {
    return 0;
  }
  return m_block_it->get_cur_tranc_id();
}

std::pair<HeapIterator, HeapIterator>
SstIterator::merge_sst_iterator(std::vector<SstIterator> iter_vec,
                                uint64_t tranc_id, bool keep_all_versions) {
  if (iter_vec.empty()) {
    return std::make_pair(HeapIterator(), HeapIterator());
  }

  HeapIterator it_begin(false, keep_all_versions); // 不跳过删除元素
  for (auto &iter : iter_vec) {
    while (iter.is_valid() && !iter.is_end()) {
      it_begin.items.emplace(
          iter.key(), iter.m_sst->resolve_value(iter.m_block_it->operator*().second),
          -iter.m_sst->get_sst_id(), 0,
          iter.get_cur_tranc_id()); // ! 此处的level暂时没有作用, 都作用于同一层的比较
      ++iter;
    }
  }
  // 直接填充堆后，首次解引用前需要同步堆顶的 KV 缓存。
  it_begin.update_current();
  return std::make_pair(std::move(it_begin), HeapIterator());
}
} // namespace tiny_lsm
