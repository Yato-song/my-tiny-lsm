#pragma once

#include "iterator/iterator.h"
#include "sst/sst_iterator.h"

#include <memory>

namespace tiny_lsm {

class TwoMergeIterator : public BaseIterator {
public:
  /*
  PreferA: 无实际使用场景，仅供测试使用。该模式下归并只保留
  AllVersions：对应compact场景，要保留全部版本供mvcc使用（TODO MVCC-GC）
  LatestVisible：对应查询场景，只保留max_tranc_id可见的最新版数据
   */
  enum class Mode { PreferA, AllVersions, LatestVisible };

private:
  std::shared_ptr<BaseIterator> it_a; // 高优先级
  std::shared_ptr<BaseIterator> it_b; // 低优先级
  bool choose_a = false;
  mutable std::shared_ptr<value_type> current; // 用于存储当前元素
  uint64_t max_tranc_id_ = 0;
  Mode mode_ = Mode::PreferA;

  void seek_visible();
  void skip_key(const std::string &key);

  void update_current() const;

public:
  TwoMergeIterator();
  TwoMergeIterator(std::shared_ptr<BaseIterator> it_a,
                   std::shared_ptr<BaseIterator> it_b, uint64_t max_tranc_id,
                   bool keep_all_versions = false);
  // LatestVisible 要求两路输入按 key 升序、版本降序排列，并保留墓碑和真实版本号。
  TwoMergeIterator(std::shared_ptr<BaseIterator> it_a,
                   std::shared_ptr<BaseIterator> it_b, uint64_t max_tranc_id,
                   Mode mode);
  bool choose_it_a();
  // 跳过当前不可见事务的id (如果开启了事务功能)
  void skip_by_tranc_id();
  void skip_it_b();

  virtual BaseIterator &operator++() override;
  virtual bool operator==(const BaseIterator &other) const override;
  virtual bool operator!=(const BaseIterator &other) const override;
  virtual value_type operator*() const override;
  virtual IteratorType get_type() const override;
  virtual uint64_t get_tranc_id() const override;
  virtual bool is_end() const override;
  virtual bool is_valid() const override;

  pointer operator->() const;
};
} // namespace tiny_lsm