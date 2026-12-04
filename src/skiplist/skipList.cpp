#include "skiplist/skiplist.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <cstdint>
#include <limits>

namespace tiny_lsm {

// ************************ SkipListIterator ************************
BaseIterator &SkipListIterator::operator++() {
  // done: Lab1.2 任务：实现SkipListIterator的++操作符
  // ? current 是当前节点指针, forward_[0] 是最底层链表的下一个节点
  if(current != nullptr) {
    current = current->forward_[0];
  }

  return *this;
}

bool SkipListIterator::operator==(const BaseIterator &other) const {
  // done: Lab1.2 任务：实现SkipListIterator的==操作符
  // ? 需要先通过 get_type() 判断类型再做 dynamic_cast
  if(get_type() != other.get_type())
    return false;

  auto sl_it = dynamic_cast<const SkipListIterator*>(&other);
  return sl_it && sl_it->current == this->current;
}

bool SkipListIterator::operator!=(const BaseIterator &other) const {
  // done: Lab1.2 任务：实现SkipListIterator的!=操作符
  return !(*this == other);
}

SkipListIterator::value_type SkipListIterator::operator*() const {
  // done: Lab1.2 任务：实现SkipListIterator的*操作符
  // ? 若 current 为空需抛出异常
  if (!current) {
        throw std::out_of_range("Cannot dereference SkipListIterator at end()");
    }
  return {current->key_, current->value_};
}

IteratorType SkipListIterator::get_type() const {
  // TODO: Lab1.2 任务：实现SkipListIterator的get_type
  // ? 主要是为了熟悉基类的定义和继承关系, 返回 IteratorType::SkipListIterator
  return IteratorType::SkipListIterator; // placeholder, 请替换为正确实现
}

bool SkipListIterator::is_valid() const {
  return current && !current->key_.empty();
}
bool SkipListIterator::is_end() const { return current == nullptr; }

std::string SkipListIterator::get_key() const { return current->key_; }
std::string SkipListIterator::get_value() const { return current->value_; }
uint64_t SkipListIterator::get_tranc_id() const { return current->tranc_id_; }

// ************************ SkipList ************************
// 构造函数
SkipList::SkipList(int max_lvl) : max_level(max_lvl), current_level(1) {
  head = std::make_shared<SkipListNode>("", "", max_level, 0);
  dis_01 = std::uniform_int_distribution<>(0, 1);
  dis_level = std::uniform_int_distribution<>(0, (1 << max_lvl) - 1);
  gen = std::mt19937(std::random_device()());
}

int SkipList::random_level() {
  // ? 通过"抛硬币"的方式随机生成层数：
  // ? - 每次有50%的概率增加一层
  // ? - 确保层数分布为：第1层100%，第2层50%，第3层25%，以此类推
  // ? - 层数范围限制在[1, max_level]之间，避免浪费内存
  // done: Lab1.1 任务：插入时随机为这一次操作确定其最高连接的链表层数
  auto level = 1;
  while(level < max_level && dis_01(gen) == 1) {
    level++;
  }

  return level;
}

// 插入或更新键值对
void SkipList::put(const std::string &key, const std::string &value,
                   uint64_t tranc_id) {
  spdlog::trace("SkipList--put({}, {}, {})", key, value, tranc_id);

  // TODO: Lab1.1 任务：实现插入或更新键值对
  // ? Hint: 你需要保证不同`Level`的步长从底层到高层逐渐增加
  // ? 你可能需要使用到`random_level`函数以确定层数, 其注释中为你提供一种思路
  // ? tranc_id 为事务id, 直接将其传递到 SkipListNode 的构造函数中即可
  // ? 若key存在且tranc_id相同, 仅更新value; 否则插入新节点
  // ? 注意维护 size_bytes
  
  auto level = random_level();
  auto cur = head;
  std::shared_ptr<SkipListNode> next = nullptr;
  std::vector<std::shared_ptr<SkipListNode>> pres(max_level, head);
  for(auto i = current_level - 1; i >= 0; --i) {
    next = cur->forward_[i];
    // 找出大于等于新kv的第一个位置
    while(next && (next->key_ < key || 
                                (next->key_ == key && next->tranc_id_ > tranc_id))) {
        cur = next;
        next = next->forward_[i];
    }
    pres[i] = cur;
  }

  if(next && next->key_ == key && next->tranc_id_ == tranc_id) {
    // key存在且tranc_id相同, 仅更新value
    auto size_tmp = next->value_.size();
    next->value_ = value;
    size_bytes = size_bytes + value.size() - size_tmp;
    return;
  }
  // 创建新节点
  auto node_new = std::make_shared<SkipListNode>(key, value, level, tranc_id);
  for(auto i = 0; i < level; i++) {
    if(i < current_level) {
        std::shared_ptr<SkipListNode> ptr_c = pres[i];
        std::shared_ptr<SkipListNode> ptr_n = pres[i]->forward_[i];
        if(ptr_n) {
            // 目标节点后不为hullptr
            ptr_c->forward_[i] = node_new;
            node_new->backward_[i] = ptr_c;
            node_new->forward_[i] = ptr_n;
            ptr_n->backward_[i] = node_new;
        } else {
            ptr_c->forward_[i] = node_new;
            node_new->backward_[i] = ptr_c;
            node_new->forward_[i] = nullptr;
        }
    } else {
        // 当前level高于当前跳表最高层
        head->forward_[i] = node_new;
        node_new->backward_[i] = head;
        node_new->forward_[i] = nullptr;
    }
  }

  // update current_level
  if(level > current_level)
    current_level = level;

  // update size_bytes
  size_bytes += key.size() + value.size() + sizeof(tranc_id);
}

// 查找键值对
SkipListIterator SkipList::get(const std::string &key, uint64_t tranc_id) {
  spdlog::trace("SkipList--get({}) called", key);

  // done: Lab1.1 任务：实现查找键值对
  // ? 从最高层开始向下查找, 最终在底层确认 key 是否存在
  // ? 若 tranc_id == 0, 直接比较 key 返回; 否则需满足事务可见性 (tranc_id_ <= tranc_id)
  // TODO: 完成查找后还需要额外实现SkipListIterator中的TODO部分(Lab1.2)
  if(tranc_id == 0)
    tranc_id = std::numeric_limits<std::uint64_t>::max();
  auto cur = head;
  std::shared_ptr<SkipListNode> next = nullptr;
  std::shared_ptr<SkipListNode> dest_node = nullptr; // 本次查询要找的node，使用这个变量构造SkipListIterator返回
  for(auto i = current_level - 1; i >= 0; --i) {
    next = cur->forward_[i];
    // 将next停在大于等于当前key&&tranc_id的第一个node
    while(next && (next->key_ < key || (next->key_ == key && next->tranc_id_ > tranc_id))) {
        cur = next;
        next = next->forward_[i];
    }

    if(next && next->key_ == key) {
        // 找到了要找的node
        dest_node = next;
        break;
    }
  }
  return SkipListIterator(dest_node);
}

// 删除键值对
// ! 这里的 remove 是跳表本身真实的 remove,  lsm 应该使用 put 空值表示删除,
// ! 这里只是为了实现完整的 SkipList 不会真正被上层调用
void SkipList::remove(const std::string &key) {
  // done: Lab1.1 任务：实现删除键值对
  // ? 从最高层开始查找目标节点并更新各层指针
  // ? 注意同时维护 backward_ 指针和 size_bytes
  auto cur = head;
  std::shared_ptr<SkipListNode> next = nullptr;
  std::size_t node_size = 0;
  // std::vector<std::shared_ptr<SkipListNode>> n_ptrs(current_level, nullptr);
  for(auto i = current_level - 1; i >= 0; --i) {
    next = cur->forward_[i];
    // 将next停到本层第一个大于等于key的node上，或者停止到链表结尾
    while(next && next->key_ < key) {
        cur = next;
        next = next->forward_[i];
    }

    if(!next || next->key_ > key)
      continue;

    // 此时next指向第一个等于key的节点上
    // 将next停在第一个大于key的node，或者链表结尾
    while(next && next->key_ == key) {
        std::shared_ptr<SkipListNode> tmp = next->forward_[i];
        // 置空智能指针
        next->forward_[i].reset();
        next->backward_[i].reset();
        if(i == 0) {
            node_size += (next->key_.size() + next->value_.size() + sizeof(next->tranc_id_)); 
        }
        next = tmp;
    }
    if(!next) {
        // case1: next == nullptr
        cur->forward_[i] = nullptr;
        if(i == current_level - 1 && i > 0 && cur == head) {
            // 最顶层 并且key是最顶层唯一的key，删除后将没有这一层
            // i > 0 为了防止删除唯一的最底层
            current_level--;
        }
    } else {
        cur->forward_[i] = next;
        next->backward_[i] = cur;
    }
  }

  size_bytes -= node_size;
}

// 刷盘时可以直接遍历最底层链表
std::vector<std::tuple<std::string, std::string, uint64_t>> SkipList::flush() {
  // std::shared_lock<std::shared_mutex> slock(rw_mutex);
  spdlog::debug("SkipList--flush(): Starting to flush skiplist data");

  std::vector<std::tuple<std::string, std::string, uint64_t>> data;
  auto node = head->forward_[0];
  while (node) {
    data.emplace_back(node->key_, node->value_, node->tranc_id_);
    node = node->forward_[0];
  }

  spdlog::debug("SkipList--flush(): Flushed {} entries", data.size());

  return data;
}

size_t SkipList::get_size() {
  // std::shared_lock<std::shared_mutex> slock(rw_mutex);
  return size_bytes;
}

// 清空跳表，释放内存
void SkipList::clear() {
  // std::unique_lock<std::shared_mutex> lock(rw_mutex);
  head = std::make_shared<SkipListNode>("", "", max_level, 0);
  size_bytes = 0;
}

SkipListIterator SkipList::begin() {
  // return SkipListIterator(head->forward[0], rw_mutex);
  return SkipListIterator(head->forward_[0]);
}

SkipListIterator SkipList::end() {
  return SkipListIterator(); // 使用空构造函数
}

// 找到前缀的起始位置
// 返回第一个前缀匹配或者大于前缀的迭代器
SkipListIterator SkipList::begin_preffix(const std::string &preffix) {
  // done: Lab1.3 任务：实现前缀查询的起始位置
  // ? 从最高层开始查找, 找到第一个 key >= preffix 的节点
  // std::shared_ptr<SkipListNode> dest_node = nullptr;
  auto cur = head;
  std::shared_ptr<SkipListNode> next = nullptr;
  for(auto i = current_level - 1; i >= 0; --i) {
    next = cur->forward_[i];
    // 将next指针停在第一个前缀大于等于preffix的node上
    while(next && next->key_.compare(0, preffix.size(), preffix) < 0) {
        cur = next;
        next = next->forward_[i];
    }
  }
  return SkipListIterator(next);
}

// 找到前缀的终结位置
SkipListIterator SkipList::end_preffix(const std::string &prefix) {
  // done: Lab1.3 任务：实现前缀查询的终结位置
  // ? 找到第一个 key 不以 prefix 开头的节点作为终结位置
  // std::shared_ptr<SkipListNode> dest_node = nullptr;
  auto cur = head;
  std::shared_ptr<SkipListNode> next = nullptr;
  for(auto i = current_level - 1; i >= 0; --i) {
    next = cur->forward_[i];
    // 将next指针停在第一个前缀大于preffix的node上
    while(next && next->key_.compare(0, prefix.size(), prefix) <= 0) {
        cur = next;
        next = next->forward_[i];
    }
  }
  return SkipListIterator(next);
}

// ? 这里单调谓词的含义是, 整个数据库只会有一段连续区间满足此谓词
// ? 例如之前特化的前缀查询，以及后续可能的范围查询，都可以转化为谓词查询
// ? 返回第一个满足谓词的位置和最后一个满足谓词的迭代器
// ? 如果不存在, 返回 nullopt
// ? 谓词作用于key, 且保证满足谓词的结果只在一段连续的区间内, 例如前缀匹配的谓词
// ? predicate返回值:
// ?   0: 满足谓词
// ?   >0: 不满足谓词, 需要向右移动
// ?   <0: 不满足谓词, 需要向左移动
// ! Skiplist 中的谓词查询不会进行事务id的判断, 需要上层自己进行判断
std::optional<std::pair<SkipListIterator, SkipListIterator>>
SkipList::iters_monotony_predicate(
    std::function<int(const std::string &)> predicate) {
  // TODO: Lab1.3 任务：实现谓词查询
  // ? 分两步: 1. 利用多层跳表快速找到谓词满足区间内的一个节点
  // ?         2. 分别向前/向后扩展, 利用 backward_ 和 forward_ 确定区间边界
  // ? 注意: 向前查找时需要利用 backward_ 指针从当前节点的最高层开始回溯
  auto cur = head;
  std::shared_ptr<SkipListNode> next = nullptr;
  std::shared_ptr<SkipListNode> begin = nullptr;
  std::shared_ptr<SkipListNode> end = nullptr;
  for(auto i = current_level - 1; i >= 0; --i) {
    next = cur->forward_[i];
    while(next && predicate(next->key_) > 0) {
        cur = next;
        next = next->forward_[i];
    }

    if(next && predicate(next->key_) == 0) {
        begin = next;
        end = next->forward_[0];
        break;
    }
  }

  // forward
  while(end && predicate(end->key_) == 0) {
      end = end->forward_[0];
  }
  // backward
  while (begin && begin != head && predicate(begin->key_) == 0) {
    begin = begin->backward_[0].lock();
  }
  if(!begin) {
    return std::nullopt;
  }
  return std::pair{SkipListIterator(begin->forward_[0]), SkipListIterator(end)};
}

// ? 打印跳表, 你可以在出错时调用此函数进行调试
void SkipList::print_skiplist() {
  for (int level = 0; level < current_level; level++) {
    std::cout << "Level " << level << ": ";
    auto current = head->forward_[level];
    while (current) {
      std::cout << current->key_;
      current = current->forward_[level];
      if (current) {
        std::cout << " -> ";
      }
    }
    std::cout << std::endl;
  }
  std::cout << std::endl;
}
} // namespace tiny_lsm
