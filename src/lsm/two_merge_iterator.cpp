#include "lsm/two_merge_iterator.h"

#include <stdexcept>
#include <utility>

namespace tiny_lsm {
namespace {
// 辅助函数，用于判断一个迭代器是否还有数据可遍历，无数据可遍历返回true
bool exhausted(const std::shared_ptr<BaseIterator> &it) {
  return !it || it->is_end();
}

bool same_position(const std::shared_ptr<BaseIterator> &lhs,
                   const std::shared_ptr<BaseIterator> &rhs) {
  if (exhausted(lhs) || exhausted(rhs)) {
    return exhausted(lhs) && exhausted(rhs);
  }
  return *lhs == *rhs;
}
} // namespace

TwoMergeIterator::TwoMergeIterator() {}

// it_a应该传入level较小的迭代器，it_b应该传入level较大的迭代器
TwoMergeIterator::TwoMergeIterator(std::shared_ptr<BaseIterator> it_a,
                                   std::shared_ptr<BaseIterator> it_b,
                                   uint64_t max_tranc_id,
                                   bool keep_all_versions)
    : TwoMergeIterator(std::move(it_a), std::move(it_b), max_tranc_id,
                       keep_all_versions ? Mode::AllVersions : Mode::PreferA) {}

TwoMergeIterator::TwoMergeIterator(std::shared_ptr<BaseIterator> it_a,
                                   std::shared_ptr<BaseIterator> it_b,
                                   uint64_t max_tranc_id, Mode mode)
    : it_a(std::move(it_a)), it_b(std::move(it_b)),
      max_tranc_id_(max_tranc_id), mode_(mode) {
  if (mode_ == Mode::LatestVisible) {
    seek_visible();
    return;
  }
  // 先跳过不可见的事务
  skip_by_tranc_id();
  skip_it_b();              // 跳过与 it_a 重复的 key
  choose_a = choose_it_a(); // 决定使用哪个迭代器
}

// 判断当前解引用应该使用哪个迭代器，使用it_a，返回true，否则false
bool TwoMergeIterator::choose_it_a() {
  if (exhausted(it_a)) {
    return false;
  }
  if (exhausted(it_b)) {
    return true;
  }
  auto key_a = (**it_a).first;
  auto key_b = (**it_b).first;
  if (key_a != key_b) {
    return key_a < key_b; // 比较 key
  }
  // 版本相同时优先 A，范围查询中 A 是 MemTable。
  if (mode_ != Mode::PreferA) {
    return it_a->get_tranc_id() >= it_b->get_tranc_id();
  }
  // Normal query mode: prefer it_a (newer, from memtable / higher level).
  return true;
}

// 当两个迭代器的当前 Key 相同时，跳过低优先级迭代器 B 中该 Key 的所有记录，保留高优先级迭代器 A 中的记录
void TwoMergeIterator::skip_it_b() {
  if (mode_ != Mode::PreferA || exhausted(it_a) || exhausted(it_b)) {
    return;
  }
  // 普通模式下 A 覆盖 B 的同名记录，包括删除标记。
  const auto key = (**it_a).first;
  if ((**it_b).first != key) {
    return;
  }
  do {
    ++(*it_b);
  } while (!exhausted(it_b) && (**it_b).first == key);
  // B 前进后，新 key 的第一个版本也可能不可见。
  skip_by_tranc_id();
}

void TwoMergeIterator::skip_by_tranc_id() {
  if (max_tranc_id_ == 0) {
    return;
  }
  for (const auto &it : {it_a, it_b}) {
    while (!exhausted(it) && it->get_tranc_id() > max_tranc_id_) {
      ++(*it);
    }
  }
}

// 两路都要推进，避免返回同一个 key 的旧版本。
void TwoMergeIterator::skip_key(const std::string &key) {
  for (const auto &it : {it_a, it_b}) {
    while (!exhausted(it) && (**it).first == key) {
      ++(*it);
    }
  }
}

// 先确定快照中最新的版本，再处理删除。墓碑必须遮蔽另一侧的旧值。
void TwoMergeIterator::seek_visible() {
  for (;;) {
    skip_by_tranc_id();
    if (is_end()) {
      return;
    }
    choose_a = choose_it_a();
    const auto kv = **(choose_a ? it_a : it_b);
    if (!kv.second.empty()) {
      return;
    }
    skip_key(kv.first);
  }
}

BaseIterator &TwoMergeIterator::operator++() {
  if (is_end()) {
    return *this;
  }

  current.reset();
  const auto &selected = choose_a ? it_a : it_b;
  if (mode_ == Mode::LatestVisible) {
    skip_key((**selected).first);
    seek_visible();
    return *this;
  }
  if (mode_ == Mode::AllVersions) {
    ++(*selected);
  } else {
    // 输入可能保留了多个版本，普通模式每个 key 只输出一次。
    const auto key = (**selected).first;
    do {
      ++(*selected);
    } while (!exhausted(selected) && (**selected).first == key);
  }

  // 先跳过不可见的事务
  skip_by_tranc_id();
  skip_it_b();              // 跳过重复的 key
  choose_a = choose_it_a(); // 重新决定使用哪个迭代器
  return *this;
}

bool TwoMergeIterator::operator==(const BaseIterator &other) const {
  const auto *rhs = dynamic_cast<const TwoMergeIterator *>(&other);
  if (!rhs) {
    return false;
  }
  if (is_end() || rhs->is_end()) {
    return is_end() && rhs->is_end();
  }
  return choose_a == rhs->choose_a && same_position(it_a, rhs->it_a) &&
         same_position(it_b, rhs->it_b);
}

bool TwoMergeIterator::operator!=(const BaseIterator &other) const {
  return !(*this == other);
}

BaseIterator::value_type TwoMergeIterator::operator*() const {
  if (!is_valid()) {
    throw std::runtime_error("Cannot dereference an invalid TwoMergeIterator");
  }
  return choose_a ? **it_a : **it_b;
}

IteratorType TwoMergeIterator::get_type() const {
  return IteratorType::TwoMergeIterator;
}

uint64_t TwoMergeIterator::get_tranc_id() const {
  if (mode_ != Mode::PreferA) {
    if (choose_a && it_a && !it_a->is_end()) {
      return it_a->get_tranc_id();
    }
    if (!choose_a && it_b && !it_b->is_end()) {
      return it_b->get_tranc_id();
    }
  }
  return max_tranc_id_;
}

bool TwoMergeIterator::is_end() const {
  return exhausted(it_a) && exhausted(it_b);
}

bool TwoMergeIterator::is_valid() const {
  const auto &selected = choose_a ? it_a : it_b;
  return selected && selected->is_valid();
}

TwoMergeIterator::pointer TwoMergeIterator::operator->() const {
  update_current();
  return current.get();
}

void TwoMergeIterator::update_current() const {
  if (!current) {
    current = std::make_shared<value_type>(**this);
  }
}
} // namespace tiny_lsm
