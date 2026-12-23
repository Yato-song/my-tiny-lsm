#include "block/block.h"
#include "block/block_cache.h"
#include "logger/logger.h"
#include <gtest/gtest.h>
#include <memory>
#include <vector>

using namespace ::tiny_lsm;

class BlockCacheTest : public ::testing::Test {
protected:
  void SetUp() override {
    // 初始化缓存池，容量为3，K值为2
    cache = std::make_unique<BlockCache>(3, 2);
  }

  std::unique_ptr<BlockCache> cache;
};

TEST_F(BlockCacheTest, PutAndGet) {
  auto block1 = std::make_shared<Block>();
  auto block2 = std::make_shared<Block>();
  auto block3 = std::make_shared<Block>();

  cache->put(1, 1, block1);
  cache->put(1, 2, block2);
  cache->put(1, 3, block3);

  EXPECT_EQ(cache->get(1, 1), block1);
  EXPECT_EQ(cache->get(1, 2), block2);
  EXPECT_EQ(cache->get(1, 3), block3);
}

TEST_F(BlockCacheTest, CacheEviction1) {
  auto block1 = std::make_shared<Block>();
  auto block2 = std::make_shared<Block>();
  auto block3 = std::make_shared<Block>();
  auto block4 = std::make_shared<Block>();

  cache->put(1, 1, block1);
  cache->put(1, 2, block2);
  cache->put(1, 3, block3);

  // 访问 block1 和 block2
  cache->get(1, 1);
  cache->get(1, 2);

  // 插入 block4，应该驱逐 block3
  cache->put(1, 4, block4);

  EXPECT_EQ(cache->get(1, 1), block1);
  EXPECT_EQ(cache->get(1, 2), block2);
  EXPECT_EQ(cache->get(1, 3), nullptr); // block3 被驱逐
  EXPECT_EQ(cache->get(1, 4), block4);
}

TEST_F(BlockCacheTest, CacheEviction2) {
  auto block1 = std::make_shared<Block>();
  auto block2 = std::make_shared<Block>();
  auto block3 = std::make_shared<Block>();
  auto block4 = std::make_shared<Block>();

  cache->put(1, 1, block1);
  cache->put(1, 2, block2);
  cache->put(1, 3, block3);

  // 全部进入 MFU 后，最早访问的 block1 应被淘汰。
  cache->get(1, 1);
  cache->get(1, 2);
  cache->get(1, 3);
  cache->put(1, 4, block4);

  EXPECT_EQ(cache->get(1, 1), nullptr); // block1 被驱逐
  EXPECT_EQ(cache->get(1, 2), block2);
  EXPECT_EQ(cache->get(1, 3), block3);
  EXPECT_EQ(cache->get(1, 4), block4);
}

TEST_F(BlockCacheTest, HitRate) {
  auto block1 = std::make_shared<Block>();
  auto block2 = std::make_shared<Block>();

  cache->put(1, 1, block1);
  cache->put(1, 2, block2);

  // 访问 block1 和 block2
  cache->get(1, 1);
  cache->get(1, 2);

  // 访问不存在的 block3
  cache->get(1, 3);

  EXPECT_EQ(cache->hit_rate(), 2.0 / 3.0);
}

TEST(BlockCacheArc, GhostFeedbackChangesVictim) {
  // 两次 B1 回填让 MRU 目标从 0 增至 2，随后分别测试全新请求和 B2 回填。
  for (bool reload_frequent : {false, true}) {
    BlockCache cache(3, 8);
    auto put = [&](int id) { cache.put(1, id, std::make_shared<Block>()); };
    put(1);
    put(2);
    put(3);
    ASSERT_TRUE(cache.get(1, 1));
    ASSERT_TRUE(cache.get(1, 2));
    put(4); // B1 = [3]
    EXPECT_FALSE(cache.get(1, 3));
    EXPECT_DOUBLE_EQ(cache.hit_rate(), 2.0 / 3.0);
    put(3); // 目标 1，MRU 大小等于目标时淘汰 4
    EXPECT_FALSE(cache.get(1, 4));
    put(4); // 目标 2，MFU 淘汰 1
    put(5); // MRU = [5]，MFU = [4,3]，B2 = [2,1]
    if (reload_frequent) {
      put(1); // 命中 B2，目标降至 1，淘汰 5
      EXPECT_FALSE(cache.get(1, 5));
      EXPECT_TRUE(cache.get(1, 3));
      EXPECT_TRUE(cache.get(1, 1));
    } else {
      put(6); // 目标仍为 2，保留 5，淘汰 3
      EXPECT_TRUE(cache.get(1, 5));
      EXPECT_FALSE(cache.get(1, 3));
    }
  }
}

TEST(BlockCacheArc, ScanAndGhostLifetime) {
  BlockCache cache(2, 0);
  auto hot = std::make_shared<Block>();
  cache.put(1, 0, hot);
  ASSERT_EQ(cache.get(1, 0), hot);
  auto cold = std::make_shared<Block>();
  std::weak_ptr<Block> weak = cold;
  cache.put(2, 0, cold);
  cold.reset();
  for (int id = 3; id < 1000; ++id) {
    cache.put(id, 0, std::make_shared<Block>());
  }
  EXPECT_TRUE(weak.expired());
  EXPECT_EQ(cache.get(1, 0), hot);
  EXPECT_FALSE(cache.get(2, 0));
}

TEST(BlockCacheArc, DisabledAndSingleSlot) {
  BlockCache disabled(0, 1);
  auto block = std::make_shared<Block>();
  disabled.put(1, 0, block);
  EXPECT_FALSE(disabled.get(1, 0));
  EXPECT_EQ(disabled.hit_rate(), 0.0);

  BlockCache cache(1, 1);
  cache.put(1, 0, block);
  auto replacement = std::make_shared<Block>();
  cache.put(1, 0, replacement);
  EXPECT_EQ(cache.get(1, 0), replacement);
  cache.put(2, 0, block);
  EXPECT_FALSE(cache.get(1, 0));
  cache.put(1, 0, replacement);
  EXPECT_FALSE(cache.get(2, 0));
  EXPECT_EQ(cache.get(1, 0), replacement);
}

int main(int argc, char **argv) {
  ::testing::InitGoogleTest(&argc, argv);
  init_spdlog_file();
  return RUN_ALL_TESTS();
}
