#include "sst/concact_iterator.h"
#include <utility>

namespace tiny_lsm {

ConcactIterator::ConcactIterator(std::vector<std::shared_ptr<SST>> ssts,
                                 uint64_t tranc_id, bool keep_all_versions)
    : cur_iter(nullptr, tranc_id), cur_idx(0), ssts(std::move(ssts)),
      max_tranc_id_(tranc_id), keep_all_versions_(keep_all_versions) {
  seek_visible_sst();
}

void ConcactIterator::seek_visible_sst() {
  // 一张 SST 的所有记录都可能超出当前事务的可见范围。
  while (cur_idx < ssts.size()) {
    cur_iter = ssts[cur_idx]->begin(max_tranc_id_, keep_all_versions_);
    if (cur_iter.is_valid()) {
      return;
    }
    ++cur_idx;
  }
  cur_iter = SstIterator(nullptr, max_tranc_id_);
}

BaseIterator &ConcactIterator::operator++() {
  if (is_end()) {
    return *this;
  }
  ++cur_iter;
  if (cur_iter.is_end()) {
    ++cur_idx;
    seek_visible_sst();
  }
  return *this;
}

bool ConcactIterator::operator==(const BaseIterator &other) const {
  const auto *rhs = dynamic_cast<const ConcactIterator *>(&other);
  return rhs && cur_iter == rhs->cur_iter;
}

bool ConcactIterator::operator!=(const BaseIterator &other) const {
  return !(*this == other);
}

ConcactIterator::value_type ConcactIterator::operator*() const {
  return *cur_iter;
}

IteratorType ConcactIterator::get_type() const {
  return IteratorType::ConcactIterator;
}

uint64_t ConcactIterator::get_tranc_id() const {
  if (keep_all_versions_) {
    return cur_iter.get_tranc_id();
  }
  return max_tranc_id_;
}

bool ConcactIterator::is_end() const {
  return cur_iter.is_end();
}

bool ConcactIterator::is_valid() const {
  return cur_iter.is_valid();
}

ConcactIterator::pointer ConcactIterator::operator->() const {
  return cur_iter.operator->();
}

std::string ConcactIterator::key() { return cur_iter.key(); }

std::string ConcactIterator::value() { return cur_iter.value(); }
} // namespace tiny_lsm
