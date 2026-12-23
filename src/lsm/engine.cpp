#include "lsm/engine.h"
#include "config/config.h"
#include "consts.h"
#include "logger/logger.h"
#include "lsm/level_iterator.h"
#include "spdlog/spdlog.h"
#include "sst/concact_iterator.h"
#include "sst/sst.h"
#include "sst/sst_iterator.h"
#include <algorithm>
#include <cassert>
#include <cstddef>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

namespace tiny_lsm {

// *********************** LSMEngine ***********************
LSMEngine::LSMEngine(std::string path) : data_dir(path) {
  // TODO: Lab 4.2 引擎初始化
  // ? 1. 初始化日志: init_spdlog_file()
  // ? 2. 初始化 block_cache (容量和 K 值从 TomlConfig 读取)
  // ? 3. 若目录不存在则创建
  // ? 4. 初始化 VLog: vlog_ = VLog::open(data_dir + "/vlog.data")
  // ? 5. 遍历目录加载所有已存在的 SST 文件:
  // ?    - 文件名格式: sst_{id}.{level}
  // ?    - 调用 SST::open 并记录到 ssts 和 level_sst_ids
  // ?    - 维护 next_sst_id 和 cur_max_level
  // ? 6. next_sst_id 自增
  // ? 7. 对各层 sst_id_list 排序; L0 层需要 reverse (越大的 id 越新, 优先查询)
  init_spdlog_file();
  const auto &config = TomlConfig::getInstance();
  block_cache = std::make_shared<BlockCache>(config.getLsmBlockCacheCapacity(),
                                             config.getLsmBlockCacheK());
  std::filesystem::create_directories(data_dir);
  vlog_ = VLog::open(data_dir + "/vlog.data");

  // 从 sst_{id}.{level} 恢复各层索引，跳过日志等其他文件。
  const std::regex sst_pattern(R"(sst_([0-9]+)\.([0-9]+))");
  for (const auto &entry : std::filesystem::directory_iterator(data_dir)) {
    const auto name = entry.path().filename().string();
    std::smatch match;
    if (!std::regex_match(name, match, sst_pattern) || !entry.is_regular_file()) {
      continue;
    }

    const size_t id = std::stoull(match[1].str());
    const size_t level = std::stoull(match[2].str());
    if (ssts.contains(id)) {
      throw std::runtime_error("Duplicate SST ID: " + name);
    }
    auto file = FileObj::open(entry.path().string(), false);
    ssts.emplace(id, SST::open(id, std::move(file), block_cache, vlog_));
    level_sst_ids[level].push_back(id);
    next_sst_id = std::max(next_sst_id, id);
    cur_max_level = std::max(cur_max_level, level);
  }

  if (next_sst_id == std::numeric_limits<size_t>::max()) {
    throw std::overflow_error("SST ID space exhausted");
  }
  ++next_sst_id;

  // 目录遍历顺序不固定。L0 的 key 范围可能重叠，查询时优先访问新文件。
  for (auto &[level, ids] : level_sst_ids) {
    // 在 Tiny-LSM 当前的 Full Compaction 设计中，新的 SST 按照 Key 从小到大的顺序依次生成，
    // 同时 SST ID 也递增分配，因此可以通过 ID 升序恢复 Key 范围顺序。
    std::sort(ids.begin(), ids.end());
    if (level == 0) {
      std::reverse(ids.begin(), ids.end());
    }
  }
}

LSMEngine::~LSMEngine() = default;

std::optional<std::pair<std::string, uint64_t>>
LSMEngine::get(const std::string &key, uint64_t tranc_id) {
  // TODO: Lab 4.2 查询
  // ? 1. 先查 memtable.get(key, tranc_id), 命中则返回 (value 非空) 或 nullopt (value 为空=删除)
  // ? 2. 加 ssts_mtx 读锁, 遍历 L0 的 sst_ids (越大越新), 通过 sst->get() 查询
  // ? 3. 遍历 L1 及以上各层, 对每层做二分查找确定 key 所在的 SST 文件
  // ? 注意: value 为空字符串表示 key 已被删除, 此时返回 nullopt

  // 查memtable
  auto it_mt = memtable.get(key, tranc_id);
  if(!it_mt.is_end()) {
    auto kv = *it_mt;
    if(kv.second == "") {
      // 已删除
      return std::nullopt;
    }

    return std::make_pair(kv.second, it_mt.get_tranc_id());
  }

  //TODO: 这里这种实现导致get无法和flush和compact并发执行，是严重的性能瓶颈。
  // 后续需要参考leveldb的VersionSet进行优化
  std::shared_lock<std::shared_mutex> lock(ssts_mtx);
  return sst_get_(key, tranc_id);
}

std::vector<
    std::pair<std::string, std::optional<std::pair<std::string, uint64_t>>>>
LSMEngine::get_batch(const std::vector<std::string> &keys, uint64_t tranc_id) {
  // TODO: Lab 4.2 批量查询
  // ? 1. 先从 memtable 批量查询: memtable.get_batch(keys, tranc_id)
  // ? 2. 若有未命中项, 加读锁后依次查 L0 各 SST 文件
  // ? 3. 若仍有未命中, 对各高层 SST 做二分查找补全结果
  auto results = memtable.get_batch(keys, tranc_id);
  std::shared_lock<std::shared_mutex> lock(ssts_mtx, std::defer_lock);
  for (auto &[key, record] : results) {
    if (record) {
      // 命中删除标记也要停止查询，避免读到 SST 中的旧值。
      if (record->first.empty()) {
        record.reset();
      }
      continue;
    }

    // 首次未命中时才加锁，后续查询复用同一把读锁。
    if (!lock.owns_lock()) {
      lock.lock();
    }
    record = sst_get_(key, tranc_id);
  }
  return results;
}

std::optional<std::pair<std::string, uint64_t>>
LSMEngine::sst_get_(const std::string &key, uint64_t tranc_id) {
  // TODO: Lab 4.2 sst 内部查询 (不查 memtable)
  // ? 逻辑与 get() 的 SST 部分相同, 先 L0 后 L1+
  // 调用方已持有 ssts_mtx，避免重复加锁。

  // 查level 0 SST
  // level 0 不存在时，继续查询更高层。
  if (auto l0 = level_sst_ids.find(0); l0 != level_sst_ids.end()) {
    for (auto id : l0->second) {
      auto it_sst = ssts.at(id)->get(key, tranc_id);
      if (it_sst.is_end()) {
        continue;
      }

      auto kv = *it_sst;
      if (kv.second.empty()) {
        return std::nullopt;
      }
      return std::make_pair(kv.second, it_sst.get_cur_tranc_id());
    }
  }

  // 查L1及以上层
  for (const auto &[level, ids] : level_sst_ids) {
    if (level == 0 || ids.empty()) {
      continue;
    }

    // 二分查找本层key对应的sst index
    size_t l = 0;
    size_t r = ids.size() - 1;
    while (l < r) {
      size_t mid = l + (r - l + 1) / 2;
      auto cur_key = ssts.at(ids[mid])->get_first_key();
      if(key < cur_key) {
        r = mid - 1;
      } else {
        l = mid;
      }
    }

    const auto &des_sst = ssts.at(ids[r]);
    if(key < des_sst->get_first_key() || key > des_sst->get_last_key()) {
      // 本层sst中没有 继续下一层
      continue;
    }

    auto it_sst = des_sst->get(key, tranc_id);
    if(it_sst.is_end()) {
      continue;
    }

    auto kv = *it_sst;
    if(kv.second == "") {
      return std::nullopt;
    }

    return std::make_pair(kv.second, it_sst.get_cur_tranc_id());

  }

  // 所有level均为找到
  return std::nullopt;
}

uint64_t LSMEngine::put(const std::string &key, const std::string &value,
                        uint64_t tranc_id) {
  memtable.put(key, value, tranc_id);
  if (memtable.get_total_size() >= TomlConfig::getInstance().getLsmTolMemSizeLimit()) {
    return flush();
  }
  return 0;
}

uint64_t LSMEngine::put_batch(
    const std::vector<std::pair<std::string, std::string>> &kvs,
    uint64_t tranc_id) {
  memtable.put_batch(kvs, tranc_id);
  if (memtable.get_total_size() >= TomlConfig::getInstance().getLsmTolMemSizeLimit()) {
    return flush();
  }
  return 0;
}

uint64_t LSMEngine::remove(const std::string &key, uint64_t tranc_id) {
  memtable.remove(key, tranc_id);
  if (memtable.get_total_size() >= TomlConfig::getInstance().getLsmTolMemSizeLimit()) {
    return flush();
  }
  return 0;
}

uint64_t LSMEngine::remove_batch(const std::vector<std::string> &keys,
                                 uint64_t tranc_id) {
  memtable.remove_batch(keys, tranc_id);
  if (memtable.get_total_size() >= TomlConfig::getInstance().getLsmTolMemSizeLimit()) {
    return flush();
  }
  return 0;
}

void LSMEngine::clear() {
  memtable.clear();
  level_sst_ids.clear();
  ssts.clear();
  // 清空当前文件夹的所有内容
  try {
    for (const auto &entry : std::filesystem::directory_iterator(data_dir)) {
      if (!entry.is_regular_file()) {
        continue;
      }
      std::filesystem::remove(entry.path());

      spdlog::info("LSMEngine--"
                   "clear file {} successfully.",
                   entry.path().string());
    }
  } catch (const std::filesystem::filesystem_error &e) {
    // 处理文件系统错误
    spdlog::error("Error clearing directory: {}", e.what());
  }

  // Re-create the vlog so new writes go to a fresh file
  if (vlog_) {
    vlog_->del_vlog();
    vlog_ = VLog::open(data_dir + "/vlog.data");
  }
}

uint64_t LSMEngine::flush() {
  // TODO: Lab 4.1 刷盘形成sst文件
  // ? 0. 若 memtable 为空直接返回 0
  // ? 1. 加 ssts_mtx 写锁
  // ? 2. 若 L0 层 SST 数量 >= LsmSstLevelRatio, 先触发 full_compact(0)
  // ? 3. 分配新的 sst_id: next_sst_id++
  // ? 4. 构造 SSTBuilder:
  // ?    - 若 WiscKey 阈值 > 0 且 vlog_ 存在, 使用 WiscKey 模式的构造函数
  // ?    - 否则使用普通模式
  // ? 5. 调用 memtable.flush_last() 生成 SST 文件
  // ? 6. 更新 ssts 和 level_sst_ids[0] (push_front 保证新的在前)
  // ? 7. 将 flushed_tranc_ids 通知给 tran_manager
  // ? 8. 返回新 SST 的 max_tranc_id
  if(memtable.get_total_size() == 0) {
    return 0;
  }

  std::unique_lock<std::shared_mutex> lock(ssts_mtx);

  if(level_sst_ids[0].size() >= TomlConfig::getInstance().getLsmSstLevelRatio()) {
    full_compact(0);
  }

  auto new_sst_id = next_sst_id++;
  // 检查sst_id是否已存在
  if(ssts.contains(new_sst_id)) {
    throw std::runtime_error("Duplicate SST ID detected");
  }

  // 构造SSTBuilder
  SSTBuilder builder(TomlConfig::getInstance().getLsmBlockSize(), true);
  auto sst_path = get_sst_path(new_sst_id, 0);
  std::vector<uint64_t> tranc_ids;
  std::shared_ptr<SST> sst = memtable.flush_last(builder, sst_path, new_sst_id, tranc_ids, block_cache);
  if(!sst) {
    // memtable为空，无数据可flush。这种情况可能是两个并发flush导致，所以此处可能出现sst == nullptr的情况
    // 所以做二次检查
    return 0;
  }
  // 更新level_sst_ids && ssts
  level_sst_ids[0].push_front(new_sst_id);
  ssts[new_sst_id] = sst;

  // TODO: 将 flushed_tranc_ids 通知给 tran_manager

  return sst->get_tranc_id_range().second;
}

std::string LSMEngine::get_sst_path(size_t sst_id, size_t target_level) {
  // sst的文件路径格式为: data_dir/sst_<sst_id>，sst_id格式化为32位数字
  std::stringstream ss;
  ss << data_dir << "/sst_" << std::setfill('0') << std::setw(32) << sst_id
     << '.' << target_level;
  return ss.str();
}

std::optional<std::pair<TwoMergeIterator, TwoMergeIterator>>
LSMEngine::lsm_iters_monotony_predicate(
    uint64_t tranc_id, std::function<int(const std::string &)> predicate) {
  // 在同一把读锁下收集内存和磁盘记录，防止查询期间刷盘或压缩改变来源。
  std::shared_lock lock(ssts_mtx);
  auto mem = memtable.iters_monotony_predicate(tranc_id, predicate,
                                                /*keep_all_versions=*/true);
  std::vector<SearchItem> items;
  int priority = 0;
  for (const auto &[level, ids] : level_sst_ids) {
    for (auto id : ids) {
      auto range = sst_iters_monotony_predicate(ssts.at(id), tranc_id, predicate);
      if (range) {
        // 块迭代器已跳过不可见版本。相同版本按层级、L0 文件从新到旧排序。
        const BaseIterator &end = range->second;
        for (auto &it = range->first; it != end; ++it) {
          items.emplace_back(it.key(), it.value(), priority, level,
                             it.get_cur_tranc_id());
        }
      }
      ++priority;
    }
  }
  lock.unlock();

  // 两路都保留删除标记，直到选出同 key 的最新可见版本。
  auto memory = mem ? std::make_shared<HeapIterator>(std::move(mem->first))
                    : nullptr;
  auto disk = std::make_shared<HeapIterator>(std::move(items), tranc_id,
                                             /*skip_delete=*/false,
                                             /*keep_all_versions=*/true);
  TwoMergeIterator begin(std::move(memory), std::move(disk), tranc_id,
                         TwoMergeIterator::Mode::LatestVisible);
  if (begin.is_end()) {
    return std::nullopt;
  }
  return std::make_pair(std::move(begin), TwoMergeIterator{});
}

Level_Iterator LSMEngine::begin(uint64_t tranc_id) {
  return Level_Iterator(shared_from_this(), tranc_id);
}

Level_Iterator LSMEngine::end() { return Level_Iterator{}; }

void LSMEngine::full_compact(size_t src_level) {
  // TODO: Lab 4.5 负责完成整个 full compact
  // ? 1. 递归判断下一级 level 是否需要 compact (level_sst_ids[src_level+1].size() >= ratio)
  // ? 2. 根据 src_level 是否为 0 分别调用 full_l0_l1_compact 或 full_common_compact
  // ? 3. 删除旧 SST 文件并从 ssts/level_sst_ids 中移除记录
  // ? 4. 将新的 SST 加入 level_sst_ids[src_level+1] 并排序
  // ? 5. 更新 cur_max_level
  // flush() 已持有 ssts_mtx 写锁，递归时沿用这把锁。
  auto src = level_sst_ids.find(src_level);
  if (src == level_sst_ids.end() || src->second.empty()) {
    return;
  }

  const auto ratio = TomlConfig::getInstance().getLsmSstLevelRatio();
  if (ratio <= 0) {
    throw std::invalid_argument("LSM_SST_LEVEL_RATIO must be positive");
  }
  const size_t dst_level = src_level + 1;
  auto &dst = level_sst_ids[dst_level];
  if (dst.size() >= static_cast<size_t>(ratio)) {
    full_compact(dst_level);
  }

  // 递归可能已经将目标层移到更深层，必须在递归返回后再取 ID。
  std::vector<size_t> src_ids(src->second.begin(), src->second.end());
  std::vector<size_t> dst_ids(dst.begin(), dst.end());
  auto outputs = src_level == 0
                     ? full_l0_l1_compact(src_ids, dst_ids)
                     : full_common_compact(src_ids, dst_ids, dst_level);

  // 新文件全部生成后再替换两层索引，最后回收旧文件。
  std::deque<size_t> new_ids;
  for (const auto &sst : outputs) {
    new_ids.push_back(sst->get_sst_id());
  }
  std::sort(new_ids.begin(), new_ids.end());
  for (const auto &sst : outputs) {
    ssts.emplace(sst->get_sst_id(), sst);
  }
  src->second.clear();
  dst.swap(new_ids);
  cur_max_level = std::max(cur_max_level, dst_level);

  auto remove_old = [&](const std::vector<size_t> &ids) {
    for (auto id : ids) {
      ssts.at(id)->del_sst();
      ssts.erase(id);
    }
  };
  remove_old(src_ids);
  remove_old(dst_ids);
}

std::vector<std::shared_ptr<SST>>
LSMEngine::full_l0_l1_compact(std::vector<size_t> &l0_ids,
                              std::vector<size_t> &l1_ids) {
  // TODO: Lab 4.5 负责完成 l0 和 l1 的 full compact
  // ? L0 各 SST 的 key 有重叠, 需要先通过 SstIterator::merge_sst_iterator 合并
  // ? 再用 TwoMergeIterator 与 L1 的 ConcactIterator 合并
  // ? 最后调用 gen_sst_from_iter 生成新的 SST 文件 (目标大小 = PerMemSizeLimit * SstLevelRatio)

  // Compact 不限制事务可见范围，各级迭代器都要保留历史版本和删除标记。
  constexpr uint64_t tranc_id = 0;
  constexpr bool keep_all_versions = true;
  std::vector<SstIterator> l0_iters;
  l0_iters.reserve(l0_ids.size());
  for (auto id : l0_ids) {
    l0_iters.push_back(ssts.at(id)->begin(tranc_id, keep_all_versions));
  }
  auto l0_range = SstIterator::merge_sst_iterator(
      std::move(l0_iters), tranc_id, keep_all_versions);
  auto l0_iter = std::make_shared<HeapIterator>(std::move(l0_range.first));

  // L1 的 SST 已按 key 范围排好序，直接串联。
  std::vector<std::shared_ptr<SST>> l1_ssts;
  l1_ssts.reserve(l1_ids.size());
  for (auto id : l1_ids) {
    l1_ssts.push_back(ssts.at(id));
  }
  auto l1_iter = std::make_shared<ConcactIterator>(
      std::move(l1_ssts), tranc_id, keep_all_versions);

  TwoMergeIterator merged(l0_iter, l1_iter, tranc_id, keep_all_versions);
  return gen_sst_from_iter(merged, get_sst_size(1), 1);
}

std::vector<std::shared_ptr<SST>>
LSMEngine::full_common_compact(std::vector<size_t> &lx_ids,
                               std::vector<size_t> &ly_ids, size_t level_y) {
  // TODO: Lab 4.5 负责完成其他相邻 level 的 full compact
  // ? Lx 和 Ly 都是有序不重叠的 SST, 直接用 ConcactIterator 遍历
  // ? 通过 TwoMergeIterator 合并后调用 gen_sst_from_iter
  constexpr uint64_t tranc_id = 0;
  constexpr bool keep_all_versions = true;
  auto make_level_iter = [&](const std::vector<size_t> &ids) {
    std::vector<std::shared_ptr<SST>> level_ssts;
    level_ssts.reserve(ids.size());
    for (auto id : ids) {
      level_ssts.push_back(ssts.at(id));
    }
    return std::make_shared<ConcactIterator>(
        std::move(level_ssts), tranc_id, keep_all_versions);
  };

  auto lx_iter = make_level_iter(lx_ids);
  auto ly_iter = make_level_iter(ly_ids);
  TwoMergeIterator merged(lx_iter, ly_iter, tranc_id, keep_all_versions);
  return gen_sst_from_iter(merged, get_sst_size(level_y), level_y);
}

// 从一个有序数据迭代器中生成SST。该函数必须在持锁条件下被调用
std::vector<std::shared_ptr<SST>>
LSMEngine::gen_sst_from_iter(BaseIterator &iter, size_t target_sst_size,
                             size_t target_level) {
  // TODO: Lab 4.5 实现从迭代器构造新的 SST
  // ? 循环从迭代器取 key-value 写入 SSTBuilder
  // ? 当 estimated_size >= target_sst_size 时 (注意不能在相同 key 的不同版本之间切分)
  // ?   调用 builder.build() 生成 SST 并重置 builder
  // ? 迭代结束后若 builder 非空则再次 build
  // ? 注意: WiscKey 模式下需使用带 vlog 参数的 SSTBuilder 构造函数
  std::vector<std::shared_ptr<SST>> res;
  const auto block_size = TomlConfig::getInstance().getLsmBlockSize();

  // 每轮构建一张非空 SST，最后一张即使未达到目标容量也要写盘。
  while (!iter.is_end()) {
    SSTBuilder builder(block_size, true);
    std::optional<std::string> last_key;
    while (!iter.is_end()) {
      auto [key, value] = *iter;
      if (last_key && builder.estimated_size() >= target_sst_size &&
          key != *last_key) {
        // 保留当前位置，下一张 SST 从这个新 key 开始。
        break;
      }
      builder.add(key, value, iter.get_tranc_id());
      last_key = std::move(key);
      ++iter;
    }

    const auto sst_id = next_sst_id++;
    const auto path = get_sst_path(sst_id, target_level);
    res.push_back(builder.build(sst_id, path, block_cache));
  }

  return res;
}

size_t LSMEngine::get_sst_size(size_t level) {
  if (level == 0) {
    return TomlConfig::getInstance().getLsmPerMemSizeLimit();
  } else {
    return TomlConfig::getInstance().getLsmPerMemSizeLimit() *
           static_cast<size_t>(std::pow(
               TomlConfig::getInstance().getLsmSstLevelRatio(), level));
  }
}

void LSMEngine::set_tran_manager(std::shared_ptr<TranManager> tran_manager) {
  this->tran_manager = tran_manager;
}

// *********************** LSM ***********************
LSM::LSM(std::string path)
    : engine(std::make_shared<LSMEngine>(path)),
      tran_manager_(std::make_shared<TranManager>(path)) {
  // TODO: Lab 5.5 控制WAL重放与组件的初始化
  // ? 1. 绑定 tran_manager 与 engine: 互相 set
  // ? 2. 调用 tran_manager_->check_recover() 获取需要重放的事务记录
  // ? 3. 遍历返回的 map<tranc_id, records>:
  // ?    - 若该 tranc_id 已在 flushed_tranc_ids 中则跳过 (已刷盘无需重放)
  // ?    - 否则根据 record.getOperationType() 调用 engine->put() 或 engine->remove()
  // ? 4. 调用 tran_manager_->init_new_wal() 开启新的 WAL 文件准备接收新写入
}

LSM::~LSM() {
  flush_all();
  tran_manager_->write_tranc_id_file();
}

std::optional<std::string> LSM::get(const std::string &key) {
  auto tranc_id = tran_manager_->getNextTransactionId();
  auto res = engine->get(key, tranc_id);

  if (res.has_value()) {
    return res.value().first;
  }
  return std::nullopt;
}

std::vector<std::pair<std::string, std::optional<std::string>>>
LSM::get_batch(const std::vector<std::string> &keys) {
  // 1. 获取事务ID
  auto tranc_id = tran_manager_->getNextTransactionId();

  // 2. 调用 engine 的批量查询接口
  auto batch_results = engine->get_batch(keys, tranc_id);

  // 3. 构造最终结果
  std::vector<std::pair<std::string, std::optional<std::string>>> results;
  for (const auto &[key, value] : batch_results) {
    if (value.has_value()) {
      results.emplace_back(key, value->first); // 提取值部分
    } else {
      results.emplace_back(key, std::nullopt); // 键不存在
    }
  }

  return results;
}

void LSM::put(const std::string &key, const std::string &value) {
  auto tranc_id = tran_manager_->getNextTransactionId();
  engine->put(key, value, tranc_id);
}

void LSM::put_batch(
    const std::vector<std::pair<std::string, std::string>> &kvs) {
  auto tranc_id = tran_manager_->getNextTransactionId();
  engine->put_batch(kvs, tranc_id);
}
void LSM::remove(const std::string &key) {
  auto tranc_id = tran_manager_->getNextTransactionId();
  engine->remove(key, tranc_id);
}

void LSM::remove_batch(const std::vector<std::string> &keys) {
  auto tranc_id = tran_manager_->getNextTransactionId();
  engine->remove_batch(keys, tranc_id);
}

void LSM::clear() { engine->clear(); }

void LSM::flush() { auto max_tranc_id = engine->flush(); }

void LSM::flush_all() {
  while (engine->memtable.get_total_size() > 0) {
    auto max_tranc_id = engine->flush();
    // tran_manager_->update_checkpoint_tranc_id(max_tranc_id);
  }
}

LSM::LSMIterator LSM::begin(uint64_t tranc_id) {
  return engine->begin(tranc_id);
}

LSM::LSMIterator LSM::end() { return engine->end(); }

std::optional<std::pair<TwoMergeIterator, TwoMergeIterator>>
LSM::lsm_iters_monotony_predicate(
    uint64_t tranc_id, std::function<int(const std::string &)> predicate) {
  return engine->lsm_iters_monotony_predicate(tranc_id, predicate);
}

// 开启一个事务
std::shared_ptr<TranContext>
LSM::begin_tran(const IsolationLevel &isolation_level) {
  auto tranc_context = tran_manager_->new_tranc(isolation_level);

  spdlog::info("LSM--"
               "lsm_iters_monotony_predicate: Starting query for tranc_id={}",
               tranc_context->tranc_id_);

  return tranc_context;
}

void LSM::set_log_level(const std::string &level) { reset_log_level(level); }
} // namespace tiny_lsm
