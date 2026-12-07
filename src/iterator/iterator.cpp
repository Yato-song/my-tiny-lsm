#include "iterator/iterator.h"
#include <memory>
#include <tuple>
#include <vector>

namespace tiny_lsm {

// *************************** SearchItem ***************************
bool operator<(const SearchItem &a, const SearchItem &b) {
  // done: Lab2.2 实现比较规则
  if(a.key_ != b.key_)
    return a.key_ < b.key_;
  if(a.tranc_id_ != b.tranc_id_)
    return a.tranc_id_ > b.tranc_id_;

  return a.idx_ < b.idx_;
}

bool operator>(const SearchItem &a, const SearchItem &b) {
  // done: Lab2.2 实现比较规则
  if(a.key_ != b.key_)
    return a.key_ > b.key_;
  if(a.tranc_id_ != b.tranc_id_)
    return a.tranc_id_ < b.tranc_id_;

  return a.idx_ > b.idx_;
}

bool operator==(const SearchItem &a, const SearchItem &b) {
  // done: Lab2.2 实现比较规则
  return a.key_ == b.key_ && a.tranc_id_ == b.tranc_id_ && a.idx_ == b.idx_;
}

// *************************** HeapIterator ***************************
HeapIterator::HeapIterator(bool skip_delete, bool keep_all_versions) : skip_delete_(skip_delete), keep_all_versions_(keep_all_versions) {
  // 默认构造函数
  // done: Lab2.2 实现 HeapIterator 构造函数
}
HeapIterator::HeapIterator(std::vector<SearchItem> item_vec,
                           uint64_t max_tranc_id, bool skip_delete,
                           bool keep_all_versions)
    : max_tranc_id_(max_tranc_id), skip_delete_(skip_delete),
      keep_all_versions_(keep_all_versions) {
  // done: Lab2.2 实现 HeapIterator 构造函数

  // push all item into queue
  for(auto& item : item_vec) {
    items.push(item);
  }

  update_current();
  if (!items.empty() && !top_value_legal()) {
      ++(*this);
  }
}

HeapIterator::pointer HeapIterator::operator->() const {
  // done: Lab2.2 实现 -> 重载
  return current.get();
}

HeapIterator::value_type HeapIterator::operator*() const {
  // done: Lab2.2 实现 * 重载
  return *current;
}

BaseIterator &HeapIterator::operator++() {
  // done: Lab2.2 实现 ++ 重载
  // 到结尾了
  if(items.empty()) {
    update_current();
    return *this;
  }

  if(keep_all_versions_ && !skip_delete_) {
    // 所有版本可见 && 不跳过删除节点
    // 单纯步进就好
    step_in();
  } else if(!keep_all_versions_ && skip_delete_) {
    // 只见最新版 && 跳过删除节点
    std::string previous_key = items.top().key_;
    step_in();
    while(!items.empty()) {
      if(current->first == previous_key) {
        // 重复key，跳过
        previous_key = current->first;
        step_in();
        continue;
      }
      if(current->second == "") {
        // 删除值，跳过
        previous_key = current->first;
        step_in();
        continue;
      }

      // 有效值，跳出循环
      break;
    }
  } else if(keep_all_versions_ && skip_delete_) {
    // 所有版本可见 && 跳过删除节点
    step_in();
    while(!items.empty() && current->second == "") {
      step_in();
    }
  } else {
    // 只见最新版本 && 不跳过删除节点
    std::string previous_key = items.top().key_;
    step_in();

    while (!items.empty() && items.top().key_ == previous_key) {
        step_in();
    }
  }

  return *this;
}

bool HeapIterator::operator==(const BaseIterator &other) const {
  // done: Lab2.2 实现 == 重载
  // 判断是否是HeapIterator类型
  const auto* h_it = dynamic_cast<const HeapIterator*>(&other);
  if(!h_it) {
    return false;
  }

  if(items.empty() || h_it->items.empty()) {
    return items.empty() && h_it->items.empty();
  }

  return items.top() == h_it->items.top();
}

bool HeapIterator::operator!=(const BaseIterator &other) const {
  // done: Lab2.2 实现 != 重载
  return !(*this == other);
}

bool HeapIterator::top_value_legal() const {
  // done: Lab2.2 判断顶部元素是否合法
  // ? 被删除的值是不合法
  // ? 不允许访问的事务创建或更改的键值对不合法(暂时忽略)
  auto item_top = items.top();
  if(skip_delete_ && item_top.value_ == "")
    return false;
  return true;
}

void HeapIterator::skip_by_tranc_id() {
  // TODO: Lab2.2 后续的Lab实现, 只是作为标记提醒
}

bool HeapIterator::is_end() const { return items.empty(); }
bool HeapIterator::is_valid() const { return !items.empty(); }

void HeapIterator::update_current() const {
  // current 缓存了当前键值对的值, 你实现 -> 重载时可能需要
  // done: Lab2.2 更新当前缓存值
  if(!items.empty()) {
    auto item_top = items.top();
    current = std::make_shared<value_type>(item_top.key_, item_top.value_);
  } else {
    current = nullptr;
  }
}

void HeapIterator::step_in() {
  if(items.empty()) {
    return;
  }
  items.pop();
  update_current();
}

IteratorType HeapIterator::get_type() const {
  return IteratorType::HeapIterator;
}

uint64_t HeapIterator::get_tranc_id() const {
  if (keep_all_versions_ && !items.empty()) {
    return items.top().tranc_id_;
  }
  return max_tranc_id_;
}
} // namespace tiny_lsm