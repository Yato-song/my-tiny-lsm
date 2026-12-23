#include "config/config.h"
#include "consts.h"
#include "logger/logger.h"
#include "lsm/engine.h"
#include "lsm/level_iterator.h"
#include "lsm/transaction.h"
#include "lsm/two_merge_iterator.h"
#include "sst/concact_iterator.h"
#include <cstdlib>
#include <filesystem>
#include <gtest/gtest.h>
#include <iostream>
#include <iomanip>
#include <memory>
#include <sstream>

using namespace ::tiny_lsm;

class CompactTest : public ::testing::Test {
protected:
  void SetUp() override {
    // Create a temporary test directory
    test_dir = "dir_test_compact_data";
    if (std::filesystem::exists(test_dir)) {
      std::filesystem::remove_all(test_dir);
    }
    std::filesystem::create_directory(test_dir);
  }

  void TearDown() override {
    // Clean up test directory
    if (std::filesystem::exists(test_dir)) {
      std::filesystem::remove_all(test_dir);
    }
  }

  // Build a fully-wired LSMEngine + TranManager pair (mirrors LSM::LSM).
  std::pair<std::shared_ptr<LSMEngine>, std::shared_ptr<TranManager>>
  make_engine() {
    auto eng = std::make_shared<LSMEngine>(test_dir);
    auto mgr = std::make_shared<TranManager>(test_dir);
    mgr->set_engine(eng);
    eng->set_tran_manager(mgr);
    mgr->init_new_wal();
    return {eng, mgr};
  }

  std::string test_dir;
};

// Helper: write N filler keys through LSMEngine with auto-incrementing tranc
// ids so each put uses a fresh id (avoids MVCC collisions with the test keys).
static void write_filler_keys(LSMEngine &eng, TranManager &mgr, int count,
                               int start_idx = 0) {
  for (int i = start_idx; i < start_idx + count; ++i) {
    std::ostringstream k, v;
    k << "filler_" << std::setw(6) << std::setfill('0') << i;
    v << "fval_" << i;
    eng.put(k.str(), v.str(), mgr.getNextTransactionId());
  }
}

TEST_F(CompactTest, RecursiveCompactionReplacesOldFiles) {
  const int ratio = TomlConfig::getInstance().getLsmSstLevelRatio();
  ASSERT_GT(ratio, 0);
  auto key_for = [](size_t id) {
    std::ostringstream key;
    key << "key" << std::setw(10) << std::setfill('0') << id;
    return key.str();
  };
  std::vector<std::string> old_paths;
  {
    // 预先写满 L0 和 L1，保证下一次 flush 需要先合并 L1 和 L2。
    LSMEngine seed(test_dir);
    for (int level : {0, 1}) {
      for (int i = 0; i < ratio; ++i) {
        const auto id = seed.next_sst_id++;
        auto path = seed.get_sst_path(id, level);
        SSTBuilder builder(64, false);
        builder.add(key_for(id), "value", id);
        builder.build(id, path, seed.block_cache);
        old_paths.push_back(path);
      }
    }
  }
  {
    LSMEngine engine(test_dir);
    engine.put("latest", "new", 100);
    engine.flush();
    ASSERT_EQ(engine.cur_max_level, 2u);
    for (auto level : {0, 1, 2}) {
      EXPECT_FALSE(engine.level_sst_ids.at(level).empty());
    }
    for (const auto &path : old_paths) {
      EXPECT_FALSE(std::filesystem::exists(path));
    }
  }
  LSMEngine reopened(test_dir);
  EXPECT_EQ(reopened.cur_max_level, 2u);
  ASSERT_TRUE(reopened.get("latest", 0).has_value());
  for (int id = 1; id <= 2 * ratio; ++id) {
    auto key = key_for(id);
    auto result = reopened.get(key, 0);
    ASSERT_TRUE(result.has_value()) << key;
    EXPECT_EQ(result->second, id);
  }
}

TEST_F(CompactTest, Persistence) {
  std::unordered_map<std::string, std::string> kvs;
  int num = 100000;
  {
    LSM lsm(test_dir);
    for (int i = 0; i < num; ++i) {
      std::ostringstream oss_key, oss_value;
      oss_key << "key" << std::setw(6) << std::setfill('0') << i;
      oss_value << "value" << std::setw(6) << std::setfill('0') << i;
      std::string key = oss_key.str();
      std::string value = oss_value.str();
      lsm.put(key, value);
      kvs[key] = value;

      // 删除之前被10整除的key
      if (i % 10 == 0 && i != 0) {
        std::ostringstream oss_del_key;
        oss_del_key << "key" << std::setw(6) << std::setfill('0') << (i - 10);
        std::string del_key = oss_del_key.str();
        lsm.remove(del_key);
        kvs.erase(del_key);
      }
    }
  } // LSM destructor called here

  std::cout << "LSM destructor called here" << std::endl;

  // Create new LSM instance
  LSM lsm(test_dir);
  for (int i = 0; i < num; ++i) {
    std::ostringstream oss_key;
    oss_key << "key" << std::setw(6) << std::setfill('0') << i;
    std::string key = oss_key.str();
    if (kvs.find(key) != kvs.end()) {
      auto res = lsm.get(key);
      EXPECT_EQ(res.has_value(), true);
      if (!res.has_value()) {
        std::cout << "key: " << key << " not found" << std::endl;
        exit(-1);
      }
    } else {
      EXPECT_FALSE(lsm.get(key).has_value());
    }
  }

  // Query a not exist key
  EXPECT_FALSE(lsm.get("nonexistent").has_value());
}

// ──────────────────────────────────────────────────────────────────────────────
// Test: after L0→L1 compaction, all per-key MVCC versions must still be
// readable with the corresponding tranc_id.
//
// Strategy:
//   1. Shrink mem/block limits so every put flushes a new L0 SST.
//   2. Write the same key ("mvcc_key") three times with large tranc_ids
//      (V1=1000, V2=2000, V3=3000), interleaved with filler puts that use
//      auto-assigned ids (1, 2, 3...), avoiding any tranc_id collision.
//   3. Accumulate > lsm_sst_level_ratio L0 SSTs to trigger L0→L1 compaction.
//   4. Verify engine->get("mvcc_key", id) returns the correct version for
//      each snapshot, and that an id just below V1 returns nothing.
// ──────────────────────────────────────────────────────────────────────────────
TEST_F(CompactTest, MultiVersionSurvivedAfterL0Compact) {
  auto &cfg = const_cast<TomlConfig &>(TomlConfig::getInstance());
  cfg.modify_lsm_tol_mem_size_limit(1);
  cfg.modify_lsm_block_size(64);

  auto [eng, mgr] = make_engine();

  // Use large tranc_ids for MVCC versions so they don't collide with the
  // auto-incrementing ids used by filler writes (which start from 1).
  const uint64_t V1 = 1000, V2 = 2000, V3 = 3000;

  // Write mvcc_key with three explicit tranc_ids, each separated by a filler
  // put that triggers a flush so the versions land in different SSTs.
  eng->put("mvcc_key", "version_1", V1);
  write_filler_keys(*eng, *mgr, 1, 0); // flush → L0 SST

  eng->put("mvcc_key", "version_2", V2);
  write_filler_keys(*eng, *mgr, 1, 1); // flush → L0 SST

  eng->put("mvcc_key", "version_3", V3);
  write_filler_keys(*eng, *mgr, 1, 2); // flush → L0 SST

  // Push enough additional SSTs so L0 exceeds lsm_sst_level_ratio (default 4)
  // and the next flush triggers L0→L1 compaction.
  write_filler_keys(*eng, *mgr, 3, 10);

  // Flush any remaining memtable data.
  while (eng->memtable.get_total_size() > 0) {
    eng->flush();
  }

  // L1 must be non-empty (compaction happened).
  // L0 may have at most 1 SST remaining (the post-compaction flush).
  ASSERT_LT(eng->level_sst_ids[0].size(), 2u)
      << "Expected at most 1 SST remaining in L0";
  ASSERT_GT(eng->level_sst_ids[1].size(), 0u)
      << "Expected L1 to have SSTs after compaction";

  // tranc_id just below V1 → no version visible for mvcc_key.
  EXPECT_FALSE(eng->get("mvcc_key", V1 - 1).has_value())
      << "tranc_id just below V1 should see no version of mvcc_key";

  // tranc_id=V1 → version_1.
  {
    auto res = eng->get("mvcc_key", V1);
    ASSERT_TRUE(res.has_value()) << "tranc_id=V1 should find mvcc_key";
    EXPECT_EQ(res->first, "version_1")
        << "tranc_id=V1 should return version_1, got: " << res->first;
  }

  // tranc_id=V2 → version_2 (latest visible at id≤V2).
  {
    auto res = eng->get("mvcc_key", V2);
    ASSERT_TRUE(res.has_value()) << "tranc_id=V2 should find mvcc_key";
    EXPECT_EQ(res->first, "version_2")
        << "tranc_id=V2 should return version_2, got: " << res->first;
  }

  // tranc_id=V3 → version_3.
  {
    auto res = eng->get("mvcc_key", V3);
    ASSERT_TRUE(res.has_value()) << "tranc_id=V3 should find mvcc_key";
    EXPECT_EQ(res->first, "version_3")
        << "tranc_id=V3 should return version_3, got: " << res->first;
  }

  // Large tranc_id → version_3 (the latest).
  {
    auto res = eng->get("mvcc_key", V3 + 10000);
    ASSERT_TRUE(res.has_value()) << "large tranc_id should find mvcc_key";
    EXPECT_EQ(res->first, "version_3")
        << "large tranc_id should return version_3, got: " << res->first;
  }
}

// ──────────────────────────────────────────────────────────────────────────────
// Test: versions survive a second compaction (L1→L2).
// Uses same setup but writes enough data to push L1 past lsm_sst_level_ratio.
// ──────────────────────────────────────────────────────────────────────────────
TEST_F(CompactTest, MultiVersionSurvivedAfterL1Compact) {
  auto &cfg = const_cast<TomlConfig &>(TomlConfig::getInstance());
  cfg.modify_lsm_tol_mem_size_limit(1);
  cfg.modify_lsm_block_size(64);

  auto [eng, mgr] = make_engine();

  const uint64_t V1 = 10000, V2 = 20000;

  // Write two versions of mvcc_key2.
  eng->put("mvcc_key2", "v1", V1);
  write_filler_keys(*eng, *mgr, 1, 100);

  eng->put("mvcc_key2", "v2", V2);
  write_filler_keys(*eng, *mgr, 1, 101);

  // Trigger multiple L0→L1 compactions by writing enough filler.
  // Each batch of (ratio + 1) flushes causes one L0→L1 compaction;
  // repeating it (ratio + 1) times fills L1 and triggers L1→L2.
  int ratio = TomlConfig::getInstance().getLsmSstLevelRatio();
  for (int round = 0; round < ratio + 1; ++round) {
    write_filler_keys(*eng, *mgr, ratio + 1, 200 + round * (ratio + 1));
  }

  while (eng->memtable.get_total_size() > 0) {
    eng->flush();
  }

  // After all compactions there must be data in at least L1 (or L2).
  bool has_deep_level = eng->level_sst_ids[1].size() > 0 ||
                        eng->level_sst_ids[2].size() > 0;
  ASSERT_TRUE(has_deep_level) << "Expected SSTs in L1 or L2 after compaction";

  // tranc_id just below V1 → no version visible.
  EXPECT_FALSE(eng->get("mvcc_key2", V1 - 1).has_value())
      << "tranc_id just below V1 should see no version of mvcc_key2";

  // Version V1 must still be readable.
  {
    auto res = eng->get("mvcc_key2", V1);
    ASSERT_TRUE(res.has_value()) << "tranc_id=V1 should find mvcc_key2";
    EXPECT_EQ(res->first, "v1")
        << "tranc_id=V1 should return v1, got: " << res->first;
  }

  // Version V2 must still be readable.
  {
    auto res = eng->get("mvcc_key2", V2);
    ASSERT_TRUE(res.has_value()) << "tranc_id=V2 should find mvcc_key2";
    EXPECT_EQ(res->first, "v2")
        << "tranc_id=V2 should return v2, got: " << res->first;
  }
}

// ──────────────────────────────────────────────────────────────────────────────
// Test: tombstone survives compaction – a deleted key must not be visible after
// flushing enough data to trigger L0→L1 compaction.
// ──────────────────────────────────────────────────────────────────────────────
TEST_F(CompactTest, TombstoneSurvivedAfterL0Compact) {
  auto &cfg = const_cast<TomlConfig &>(TomlConfig::getInstance());
  cfg.modify_lsm_tol_mem_size_limit(98304);
  cfg.modify_lsm_per_mem_size_limit(4096);
  cfg.modify_lsm_block_size(1024);

  const int N = 30001;
  // Pseudo-shuffle matching random_change_vector from test_lsm.cpp
  std::vector<int> idx1, idx2;
  for (int i = 0; i <= N; ++i) {
    if (i <= N / 2)
      idx1.push_back(i);
    else
      idx2.push_back(i);
  }
  // Apply same shuffle as test_lsm.cpp random_change_vector
  {
    std::vector<int> pri{3, 5, 7, 11, 13};
    int pri_pos = 0;
    int swap_cnt = std::min((int)idx1.size(), 50000);
    for (int i = 0; i < swap_cnt; i++) {
      int x1 = ((i * pri[pri_pos] + i * i + 19) % (idx1.size()));
      int x2 = ((i * pri[(pri_pos + 1) % 5] + i * 3 + 37) % (idx1.size()));
      std::swap(idx1[x1], idx1[x2]);
      pri_pos = (pri_pos + 1) % 5;
    }
  }

  {
    LSM lsm(test_dir);
    for (int i : idx1) {
      lsm.put("key" + std::to_string(i), "value" + std::to_string(i));
    }
    for (int i : idx2) {
      lsm.put("key" + std::to_string(i), "value" + std::to_string(i));
    }
    // Shuffle idx2 the same way before deleting
    {
      std::vector<int> pri{3, 5, 7, 11, 13};
      int pri_pos = 0;
      int swap_cnt = std::min((int)idx2.size(), 50000);
      for (int i = 0; i < swap_cnt; i++) {
        int x1 = ((i * pri[pri_pos] + i * i + 19) % (idx2.size()));
        int x2 = ((i * pri[(pri_pos + 1) % 5] + i * 3 + 37) % (idx2.size()));
        std::swap(idx2[x1], idx2[x2]);
        pri_pos = (pri_pos + 1) % 5;
      }
    }
    for (int i : idx2) {
      lsm.remove("key" + std::to_string(i));
    }
  }

  LSM lsm(test_dir);
  int fail_count = 0;
  for (int i = 0; i <= N; ++i) {
    std::string key = "key" + std::to_string(i);
    if (i <= N / 2) {
      EXPECT_TRUE(lsm.get(key).has_value())
          << "key " << key << " should exist but was not found";
    } else {
      if (lsm.get(key).has_value()) {
        if (fail_count < 5) {
          std::cout << "FAIL: deleted key " << key
                    << " returns value: " << lsm.get(key).value_or("(none)")
                    << "\n";
        }
        fail_count++;
        EXPECT_FALSE(lsm.get(key).has_value())
            << "key " << key << " was deleted but still visible";
      }
    }
  }
  if (fail_count > 0) {
    std::cout << "Total failures: " << fail_count << "\n";
  }
}

// Replicates BigPersistence2 logic with a smaller dataset to debug tombstone
// survival with default config.
TEST_F(CompactTest, TombstoneDefaultConfig) {
  // Reset config to defaults
  auto &cfg = const_cast<TomlConfig &>(TomlConfig::getInstance());
  cfg.modify_lsm_tol_mem_size_limit(67108864);  // 64MB default
  cfg.modify_lsm_per_mem_size_limit(4194304);   // 4MB default
  cfg.modify_lsm_block_size(32768);             // 32KB default

  const int num = 1000000;
  std::vector<int> idx1, idx2;
  for (int i = 0; i <= num; ++i) {
    if (i <= num / 2) idx1.push_back(i);
    else idx2.push_back(i);
  }

  // Shuffle idx1 (exact copy of random_change_vector from test_lsm.cpp)
  {
    std::vector<int> pri{3, 5, 7, 11, 13};
    int pri_pos = 0;
    int swap_cnt = std::min((int)idx1.size(), 50000);
    for (int i = 0; i < swap_cnt; i++) {
      int x1 = ((i * pri[pri_pos] + i * i + 19) % (idx1.size()));
      int x2 = ((i * i * pri[(pri_pos + 1) % 5] * pri[(pri_pos + 1) % 5] + i * i +
                 31) % (idx1.size()));
      std::swap(idx1[x1], idx1[x2]);
      // NOTE: pri_pos is NOT incremented (matches test_lsm.cpp random_change_vector)
    }
  }

  {
    LSM lsm(test_dir);
    for (int i : idx1)
      lsm.put("key" + std::to_string(i), "value" + std::to_string(i));
    for (int i : idx2)
      lsm.put("key" + std::to_string(i), "value" + std::to_string(i));
    // Shuffle idx2 then delete (exact copy of random_change_vector)
    {
      std::vector<int> pri{3, 5, 7, 11, 13};
      int pri_pos = 0;
      int swap_cnt = std::min((int)idx2.size(), 50000);
      for (int i = 0; i < swap_cnt; i++) {
        int x1 = ((i * pri[pri_pos] + i * i + 19) % (idx2.size()));
        int x2 = ((i * i * pri[(pri_pos + 1) % 5] * pri[(pri_pos + 1) % 5] + i * i +
                   31) % (idx2.size()));
        std::swap(idx2[x1], idx2[x2]);
        // NOTE: pri_pos is NOT incremented (matches test_lsm.cpp)
      }
    }
    for (int i : idx2)
      lsm.remove("key" + std::to_string(i));
  }

  // Reload and verify
  {
    LSM lsm(test_dir);
    int fail_count = 0;
    for (int i = 0; i <= num; ++i) {
      std::string key = "key" + std::to_string(i);
      if (i > num / 2) {
        if (lsm.get(key).has_value()) {
          if (fail_count < 5)
            std::cout << "FAIL: deleted key " << key
                      << " = " << lsm.get(key).value_or("?") << "\n";
          fail_count++;
        }
      }
    }
    if (fail_count > 0) std::cout << "Total failures: " << fail_count << "\n";
    EXPECT_EQ(fail_count, 0) << "Some deleted keys are still visible";
  }
}

namespace {
// 保留输入的版本和删除标记，单独验证 TwoMergeIterator 的归并行为。
auto merge_input(std::vector<SearchItem> items) {
  return std::make_shared<HeapIterator>(std::move(items), 0, false, true);
}
} // namespace

TEST(TwoMergeTest, PriorityVisibilityAndRepeatedKeys) {
  auto a = merge_input({{"a", "new", 0, 0, 5}, {"a", "old", 0, 0, 2},
                        {"c", "", 0, 0, 4}, {"e", "E", 0, 0, 1}});
  auto b = merge_input({{"a", "shadowed", 0, 0, 3}, {"a", "older", 0, 0, 1},
                        {"b", "future", 0, 0, 9}, {"b", "B", 0, 0, 2},
                        {"c", "deleted", 0, 0, 1}, {"d", "D", 0, 0, 3}});
  TwoMergeIterator it(a, b, 5);
  const std::vector<BaseIterator::value_type> expected{
      {"a", "new"}, {"b", "B"}, {"c", ""}, {"d", "D"}, {"e", "E"}};
  for (const auto &kv : expected) {
    ASSERT_TRUE(it.is_valid());
    EXPECT_EQ(*it, kv);
    EXPECT_EQ(it->second, kv.second);
    EXPECT_EQ(it.operator->(), it.operator->());
    ++it;
  }
  EXPECT_TRUE(it.is_end());
}

TEST(TwoMergeTest, PositionsAndEmptyInputs) {
  auto make_iter = [] {
    return TwoMergeIterator(merge_input({{"a", "A", 0, 0, 1}}),
                            merge_input({{"b", "B", 0, 0, 2}}), 0);
  };
  auto left = make_iter();
  auto right = make_iter();
  EXPECT_EQ(left, right);
  ++left;
  EXPECT_NE(left, right);
  ++right;
  EXPECT_EQ(left, right);
  ++left;
  TwoMergeIterator end;
  EXPECT_EQ(left, end);
  EXPECT_THROW(*end, std::runtime_error);
  EXPECT_THROW(end.operator->(), std::runtime_error);
  ++end;
  EXPECT_FALSE(end.is_valid());
  TwoMergeIterator one(nullptr, merge_input({{"x", "X", 0, 0, 1}}), 0);
  EXPECT_EQ(one->first, "x");
  ++one;
  EXPECT_EQ(one, end);
  TwoMergeIterator hidden(merge_input({{"z", "Z", 0, 0, 9}}), nullptr, 3);
  EXPECT_EQ(hidden, end);
}

TEST_F(CompactTest, TwoMergeAllVersionsAcrossSsts) {
  SSTBuilder first(64, false), second(64, false);
  first.add("a", "A4", 4);
  first.add("a", "A2", 2);
  second.add("c", "C", 1);
  std::vector<std::shared_ptr<SST>> files{
      first.build(1, test_dir + "/first", nullptr),
      second.build(2, test_dir + "/second", nullptr)};
  auto a = merge_input({{"a", "future", 0, 0, 9}, {"a", "", 0, 0, 5},
                        {"a", "A3", 0, 0, 3}, {"b", "B", 0, 0, 6}});
  auto b = std::make_shared<ConcactIterator>(files, 0, true);
  TwoMergeIterator it(a, b, 6, true);
  for (auto id : {5, 4, 3, 2, 6, 1}) {
    ASSERT_TRUE(it.is_valid());
    EXPECT_EQ(it.get_tranc_id(), id);
    EXPECT_EQ(it->first, id == 1 ? "c" : id == 6 ? "b" : "a");
    if (id == 5) {
      EXPECT_TRUE(it->second.empty());
    }
    ++it;
  }
  EXPECT_TRUE(it.is_end());
}

TEST_F(CompactTest, LevelIteratorEmptyAndDeleted) {
  auto eng = std::make_shared<LSMEngine>(test_dir);
  EXPECT_EQ(eng->begin(0), eng->end());
  eng->put("a", "old", 1);
  eng->flush();
  eng->remove("a", 2);
  auto it = eng->begin(0);
  EXPECT_EQ(it, eng->end());
  EXPECT_THROW(*it, std::runtime_error);
  EXPECT_THROW(it.operator->(), std::runtime_error);
}

TEST_F(CompactTest, LevelIteratorMergeAndSnapshot) {
  auto eng = std::make_shared<LSMEngine>(test_dir);
  const auto ratio = TomlConfig::getInstance().getLsmSstLevelRatio();
  for (size_t i = 0; i < ratio; ++i) {
    eng->put("a", "old", 1 + i);
    eng->put("d", "disk", 1 + i);
    eng->flush();
  }
  eng->remove("a", ratio + 1);
  eng->put("b", "old", ratio + 1);
  eng->put("c", "old", ratio + 1);
  eng->flush();
  ASSERT_TRUE(eng->level_sst_ids.contains(1));
  eng->put("b", "new", ratio + 2);
  eng->flush();
  eng->remove("c", ratio + 3);
  eng->put("e", "mem", ratio + 3);

  using Rows = std::vector<BaseIterator::value_type>;
  auto scan = [&](uint64_t snapshot) {
    Rows rows;
    for (auto it = eng->begin(snapshot); it != eng->end(); ++it) {
      EXPECT_EQ(it->first, (*it).first);
      rows.push_back(*it);
    }
    return rows;
  };
  EXPECT_EQ(scan(0), (Rows{{"b", "new"}, {"d", "disk"}, {"e", "mem"}}));
  EXPECT_EQ(scan(ratio + 1),
            (Rows{{"b", "old"}, {"c", "old"}, {"d", "disk"}}));
  EXPECT_EQ(scan(ratio), (Rows{{"a", "old"}, {"d", "disk"}}));
}

TEST_F(CompactTest, PredicateEqualVersionPriority) {
  auto eng = std::make_shared<LSMEngine>(test_dir);
  auto all = [](const std::string &) { return 0; };
  eng->put("k", "old", 0);
  eng->flush();
  eng->put("k", "new", 0);
  eng->flush();
  auto disk = eng->lsm_iters_monotony_predicate(0, all);
  ASSERT_TRUE(disk);
  EXPECT_EQ(disk->first->second, "new");
  ++disk->first;
  EXPECT_EQ(disk->first, disk->second);
  eng->remove("k", 0);
  EXPECT_FALSE(eng->lsm_iters_monotony_predicate(0, all));
}

TEST_F(CompactTest, PredicateSnapshotAndTombstones) {
  auto eng = std::make_shared<LSMEngine>(test_dir);
  auto range = [](const std::string &key) {
    return key < "b" ? 1 : key >= "g" ? -1 : 0;
  };
  EXPECT_FALSE(eng->lsm_iters_monotony_predicate(0, range));
  for (const auto *key : {"a", "b", "c", "d", "e", "f", "g"}) {
    eng->put(key, "old", 10);
  }
  eng->flush();
  eng->remove("b", 20);
  eng->put("c", "disk", 30);
  eng->put("e", "disk", 25);
  eng->flush();
  eng->put("c", "late-write", 15);
  eng->remove("d", 22);
  eng->put("e", "mem", 35);
  eng->remove("e", 40);
  eng->remove("f", 45);

  using Rows = std::vector<BaseIterator::value_type>;
  auto scan = [&](uint64_t snapshot) {
    Rows rows;
    auto result = eng->lsm_iters_monotony_predicate(snapshot, range);
    if (result) {
      const BaseIterator &end = result->second;
      for (auto &it = result->first; it != end; ++it) {
        rows.push_back(*it);
      }
    }
    return rows;
  };
  EXPECT_FALSE(eng->lsm_iters_monotony_predicate(9, range));
  EXPECT_EQ(scan(15), (Rows{{"b", "old"}, {"c", "late-write"}, {"d", "old"},
                            {"e", "old"}, {"f", "old"}}));
  EXPECT_EQ(scan(30), (Rows{{"c", "disk"}, {"e", "disk"}, {"f", "old"}}));
  EXPECT_EQ(scan(35), (Rows{{"c", "disk"}, {"e", "mem"}, {"f", "old"}}));
  EXPECT_EQ(scan(0), (Rows{{"c", "disk"}}));
  eng->remove("c", 50);
  EXPECT_FALSE(eng->lsm_iters_monotony_predicate(0, range));
  eng->flush();
  EXPECT_FALSE(eng->lsm_iters_monotony_predicate(0, range));
  EXPECT_EQ(scan(35), (Rows{{"c", "disk"}, {"e", "mem"}, {"f", "old"}}));
}

int main(int argc, char **argv) {
  testing::InitGoogleTest(&argc, argv);
  init_spdlog_file();
  return RUN_ALL_TESTS();
}
