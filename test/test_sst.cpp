#include "config/config.h"
#include "consts.h"
#include "logger/logger.h"
#include "sst/concact_iterator.h"
#include "sst/sst.h"
#include "sst/sst_iterator.h"
#include <filesystem>
#include <gtest/gtest.h>

using namespace ::tiny_lsm;

class SSTTest : public ::testing::Test {
protected:
  void SetUp() override {
    // 创建测试目录
    if (!std::filesystem::exists("test_data")) {
      std::filesystem::create_directory("test_data");
    }
  }

  void TearDown() override {
    // 清理测试文件
    std::filesystem::remove_all("test_data");
  }

  // 辅助函数：创建一个包含有序数据的SST
  std::shared_ptr<SST> create_test_sst(size_t block_size, size_t num_entries) {
    SSTBuilder builder(block_size, true);

    for (size_t i = 0; i < num_entries; i++) {
      std::string key = "key" + std::to_string(i);
      std::string value = "value" + std::to_string(i);
      builder.add(key, value, 0);
    }

    auto block_cache = std::make_shared<BlockCache>(
        TomlConfig::getInstance().getLsmBlockCacheCapacity(),
        TomlConfig::getInstance().getLsmBlockCacheK());

    return builder.build(1, "test_data/test.sst", block_cache);
  }
};

// 测试基本的写入和读取
TEST_F(SSTTest, BasicWriteAndRead) {
  SSTBuilder builder(1024, true); // 1KB block size
  auto block_cache = std::make_shared<BlockCache>(
      TomlConfig::getInstance().getLsmBlockCacheCapacity(),
      TomlConfig::getInstance().getLsmBlockCacheK());

  // 添加一些数据
  builder.add("key1", "value1", 0);
  builder.add("key2", "value2", 0);
  builder.add("key3", "value3", 0);

  // 构建SST
  auto sst = builder.build(1, "test_data/basic.sst", block_cache);

  // 验证基本属性
  EXPECT_EQ(sst->get_first_key(), "key1");
  EXPECT_EQ(sst->get_last_key(), "key3");
  EXPECT_EQ(sst->get_sst_id(), 1);
  EXPECT_GT(sst->sst_size(), 0);

  // 读取并验证数据
  auto block = sst->read_block(0);
  EXPECT_TRUE(block != nullptr);
  auto value = block->get_value_binary("key2", 0);
  EXPECT_TRUE(value.has_value());
  EXPECT_EQ(*value, "value2");
}

TEST_F(SSTTest, ReadBlockReusesDecodedBlock) {
  auto cache = std::make_shared<BlockCache>(2, 8);
  SSTBuilder builder(1024, true);
  builder.add("k", "v", 1);
  auto sst = builder.build(7, "test_data/cached.sst", cache);
  EXPECT_FALSE(sst->read_block(-1));
  EXPECT_FALSE(sst->read_block(1));
  auto first = sst->read_block(0);
  ASSERT_TRUE(first);
  EXPECT_EQ(sst->read_block(0), first);
  EXPECT_DOUBLE_EQ(cache->hit_rate(), 0.5);
}

// 测试block分裂
TEST_F(SSTTest, BlockSplitting) {
  // 使用小的block size强制分裂
  SSTBuilder builder(64, true); // 很小的block size
  auto block_cache = std::make_shared<BlockCache>(
      TomlConfig::getInstance().getLsmBlockCacheCapacity(),
      TomlConfig::getInstance().getLsmBlockCacheK());

  // 添加足够多的数据以触发分裂
  for (int i = 0; i < 10; i++) {
    std::string key = "key" + std::to_string(i);
    std::string value = std::string(20, 'v') + std::to_string(i); // 较大的value
    builder.add(key, value, 0);
  }

  auto sst = builder.build(1, "test_data/split.sst", block_cache);

  // 验证有多个block
  EXPECT_GT(sst->num_blocks(), 1);

  // 验证每个block都可以正确读取
  for (size_t i = 0; i < sst->num_blocks(); i++) {
    auto block = sst->read_block(i);
    EXPECT_TRUE(block != nullptr);
  }
}

// 测试key查找
TEST_F(SSTTest, KeySearch) {
  auto sst = create_test_sst(256, 100); // 创建包含100个entry的SST

  // 测试find_block_idx
  int64_t idx = sst->find_block_idx("key50");
  auto block = sst->read_block(idx);
  auto value = block->get_value_binary("key50", 0);
  EXPECT_TRUE(value.has_value());
  EXPECT_EQ(*value, "value50");

  // 测试边界情况
  EXPECT_EQ(sst->find_block_idx("key999"), -1);
}

// 测试元数据
TEST_F(SSTTest, Metadata) {
  auto sst = create_test_sst(512, 10);

  // 验证block数量
  EXPECT_GT(sst->num_blocks(), 0);

  // 验证首尾key
  EXPECT_EQ(sst->get_first_key(), "key0");
  EXPECT_EQ(sst->get_last_key(), "key9");
}

// 测试空SST构建
TEST_F(SSTTest, EmptySST) {
  SSTBuilder builder(1024, true);
  auto block_cache = std::make_shared<BlockCache>(
      TomlConfig::getInstance().getLsmBlockCacheCapacity(),
      TomlConfig::getInstance().getLsmBlockCacheK());
  EXPECT_THROW(builder.build(1, "test_data/empty.sst", block_cache),
               std::runtime_error);
}

// 测试SST重新打开
TEST_F(SSTTest, ReopenSST) {
  // 首先创建一个SST
  auto sst = create_test_sst(256, 10);
  auto block_cache = std::make_shared<BlockCache>(
      TomlConfig::getInstance().getLsmBlockCacheCapacity(),
      TomlConfig::getInstance().getLsmBlockCacheK());

  // 重新打开SST
  FileObj file = FileObj::open("test_data/test.sst", false);
  auto reopened_sst = SST::open(1, std::move(file), block_cache);

  // 验证数据一致性
  EXPECT_EQ(sst->get_first_key(), reopened_sst->get_first_key());
  EXPECT_EQ(sst->get_last_key(), reopened_sst->get_last_key());
  EXPECT_EQ(sst->num_blocks(), reopened_sst->num_blocks());
}

// 测试大文件
TEST_F(SSTTest, LargeSST) {
  SSTBuilder builder(4096, true); // 4KB blocks
  auto block_cache = std::make_shared<BlockCache>(
      TomlConfig::getInstance().getLsmBlockCacheCapacity(),
      TomlConfig::getInstance().getLsmBlockCacheK());

  // 添加大量数据
  for (int i = 0; i < 1000; i++) {
    // key格式：key000, key001, ..., key999
    std::string key = "key" + std::string(3 - std::to_string(i).length(), '0') +
                      std::to_string(i);

    // value格式：val000, val001, ..., val999
    std::string value = "val" +
                        std::string(3 - std::to_string(i).length(), '0') +
                        std::to_string(i);

    builder.add(key, value, 0);
  }

  auto sst = builder.build(1, "test_data/large.sst", block_cache);

  // 验证数据完整性
  EXPECT_GT(sst->num_blocks(), 1);
  EXPECT_EQ(sst->get_first_key(), "key000");
  EXPECT_EQ(sst->get_last_key(), "key999");

  // 随机访问一些key
  std::vector<int> test_indices = {0, 100, 500, 999};
  for (int i : test_indices) {
    std::string key = "key" + std::string(3 - std::to_string(i).length(), '0') +
                      std::to_string(i);
    int64_t idx = sst->find_block_idx(key);
    auto block = sst->read_block(idx);
    auto value = block->get_value_binary(key, 0);
    EXPECT_TRUE(value.has_value());

    // 构造期望的value
    std::string expected_value =
        "val" + std::string(3 - std::to_string(i).length(), '0') +
        std::to_string(i);
    EXPECT_EQ(*value, expected_value);
  }
}

TEST_F(SSTTest, PointLookupAndIteration) {
  SSTBuilder builder(256, false);
  builder.add("a", "a5", 5);
  builder.finish_block();
  builder.add("b", "b4", 4);
  builder.add("b", "b2", 2);
  builder.add("d", "d1", 1);
  auto sst = builder.build(1, "test_data/iteration.sst", nullptr);

  // 覆盖范围外、块内缺失和整个 key 不可见三种未命中情况。
  EXPECT_TRUE(sst->get("z", 0) == sst->end());
  EXPECT_TRUE(sst->get("c", 0) == sst->end());
  EXPECT_TRUE(sst->get("a", 3) == sst->end());
  auto it = sst->begin(3);
  ASSERT_TRUE(it == sst->get("b", 3));
  EXPECT_EQ(it->second, "b2");
  ++it;
  EXPECT_EQ(it->first, "d");
  ++it;
  EXPECT_TRUE(it == sst->end());

  // 从首块跨到下一块，分别验证默认遍历和保留所有版本的顺序。
  for (bool keep_all : {false, true}) {
    std::vector<std::string> values;
    for (auto cur = sst->begin(0, keep_all); cur != sst->end(); ++cur) {
      values.push_back(cur->second);
    }
    const std::vector<std::string> expected =
        keep_all ? std::vector<std::string>{"a5", "b4", "b2", "d1"}
                 : std::vector<std::string>{"a5", "b4", "d1"};
    EXPECT_EQ(values, expected);
  }
}

TEST_F(SSTTest, PredicateBlockBoundaries) {
  SSTBuilder builder(256, false);
  builder.add("a", "a1", 1);
  builder.add("b", "b2", 2);
  builder.finish_block();
  builder.add("c", "c5", 5);
  builder.finish_block();
  builder.add("d", "d4", 4);
  builder.add("d", "d2", 2);
  builder.add("f", "f1", 1);
  auto sst = builder.build(1, "test_data/boundaries.sst", nullptr);

  // 匹配到块尾时，右端点应跳过不可见的整块和下一个 key 的新版本。
  auto range = sst_iters_monotony_predicate(
      sst, 2, [](const std::string &key) { return key <= "b" ? 0 : -1; });
  ASSERT_TRUE(range.has_value());
  auto [first, limit] = *range;
  ASSERT_TRUE(limit.is_valid());
  EXPECT_EQ(limit.value(), "d2");
  ++first;
  EXPECT_EQ(first.key(), "b");
  ++first;
  EXPECT_TRUE(first == limit);

  auto tail = sst_iters_monotony_predicate(
      sst, 2, [](const std::string &key) { return key < "c" ? 1 : 0; });
  ASSERT_TRUE(tail.has_value());
  EXPECT_EQ(tail->first.value(), "d2");
  EXPECT_TRUE(tail->second == sst->end());

  // c 在当前事务不可见，e 在块内的 key 范围中但实际不存在。
  for (const std::string target : {"c", "e"}) {
    EXPECT_FALSE(sst_iters_monotony_predicate(
        sst, 2, [&](const std::string &key) { return target.compare(key); }));
  }
}

TEST_F(SSTTest, LargeSSTPredicate) {
  SSTBuilder builder(4096, true); // 4KB blocks
  auto block_cache = std::make_shared<BlockCache>(
      TomlConfig::getInstance().getLsmBlockCacheCapacity(),
      TomlConfig::getInstance().getLsmBlockCacheK());

  // 添加大量数据
  for (int i = 0; i < 1000; i++) {
    // key格式：key000, key001, ..., key999
    std::string key = "key" + std::string(3 - std::to_string(i).length(), '0') +
                      std::to_string(i);

    // value格式：val000, val001, ..., val999
    std::string value = "val" +
                        std::string(3 - std::to_string(i).length(), '0') +
                        std::to_string(i);

    builder.add(key, value, 0);
  }

  auto sst = builder.build(1, "test_data/large.sst", block_cache);

  auto result =
      sst_iters_monotony_predicate(sst, 0, [](const std::string &key) {
        if (key < "key300") {
          return 1;
          ;
        }
        if (key > "key500") {
          return -1;
          ;
        }
        return 0;
        // return key >= "key300" && key <= "key500";
      });
  EXPECT_TRUE(result.has_value());
  auto [iter_begin, iter_end] = result.value();
  EXPECT_EQ(iter_begin.key(), "key300");
  for (int i = 0; i < 100; i++) {
    ++iter_begin;
  }
  EXPECT_EQ(iter_begin.key(), "key400");
  EXPECT_EQ(iter_end.key(), "key501");
}

TEST_F(SSTTest, ConcactSkipsInvisibleFiles) {
  std::vector<std::shared_ptr<SST>> files;
  for (const std::string key : {"a", "b", "c", "d", "e", "f"}) {
    SSTBuilder builder(64, false);
    builder.add(key, key + "1", key == "b" || key == "e" ? 2 : 8);
    files.push_back(builder.build(files.size() + 1, "test_data/" + key, nullptr));
  }

  ConcactIterator end({}, 3);
  ConcactIterator hidden(files, 1);
  EXPECT_EQ(hidden, end);
  EXPECT_FALSE(hidden.is_valid());
  ConcactIterator it(files, 3);
  ASSERT_TRUE(it.is_valid());
  EXPECT_EQ(it.key(), "b");
  EXPECT_EQ(it->second, "b1");
  auto copy = it;
  EXPECT_EQ(copy, it);
  ++it;
  ASSERT_TRUE(it.is_valid());
  EXPECT_NE(copy, it);
  EXPECT_EQ(copy.key(), "b");
  EXPECT_EQ((*it).first, "e");
  EXPECT_EQ(it.value(), "e1");
  ++it;
  EXPECT_EQ(it, end);
  EXPECT_TRUE(it.is_end());
  ++it;
  EXPECT_EQ(it, end);
  EXPECT_THROW(*it, std::runtime_error);
}

TEST_F(SSTTest, ConcactPreservesVersionsAndTombstones) {
  SSTBuilder first(32, false), second(32, false);
  first.add("a", "new", 5);
  first.add("a", "old", 2);
  first.add("b", "", 6);
  second.add("c", "last", 7);
  std::vector<std::shared_ptr<SST>> files{
      first.build(10, "test_data/first", nullptr),
      second.build(20, "test_data/second", nullptr)};

  ConcactIterator it(files, 0, true);
  for (auto id : {5, 2, 6, 7}) {
    ASSERT_TRUE(it.is_valid());
    EXPECT_EQ(it.get_tranc_id(), id);
    ++it;
  }
  EXPECT_TRUE(it.is_end());

  ConcactIterator latest(files, 0);
  EXPECT_EQ(latest.value(), "new");
  ++latest;
  EXPECT_EQ(latest.key(), "b");
  EXPECT_TRUE(latest.value().empty());
  ++latest;
  EXPECT_EQ(latest.key(), "c");
  ++latest;
  EXPECT_TRUE(latest.is_end());
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  init_spdlog_file();
  return RUN_ALL_TESTS();
}
