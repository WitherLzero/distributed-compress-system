// 票 02 CP1：ServerListCache 单测。
// 契约：全量替换（旧列表整体丢弃）、空缓存 Pick 返 false 不崩溃、随机选点等概率不偏向。
#include <gtest/gtest.h>

#include <array>
#include <string>

#include "compress/server_list_cache.h"

using compress::ServerEndpoint;
using compress::ServerListCache;

namespace {
ServerEndpoint Ep(const std::string& id) { return {id, "127.0.0.1", 8000}; }
}  // namespace

TEST(ServerListCacheTest, EmptyCachePickReturnsFalse) {
  ServerListCache cache;
  ServerEndpoint out;
  EXPECT_FALSE(cache.Pick(&out));
  EXPECT_EQ(cache.Size(), 0u);
}

TEST(ServerListCacheTest, PickRejectsNullptr) {
  ServerListCache cache;
  cache.Replace({Ep("s1")});
  EXPECT_FALSE(cache.Pick(nullptr));
}

TEST(ServerListCacheTest, ReplaceThenPickReturnsMember) {
  ServerListCache cache;
  cache.Replace({Ep("s1"), Ep("s2"), Ep("s3")});
  ASSERT_EQ(cache.Size(), 3u);
  ServerEndpoint out;
  ASSERT_TRUE(cache.Pick(&out));
  EXPECT_TRUE(out.server_id == "s1" || out.server_id == "s2" || out.server_id == "s3");
  EXPECT_EQ(out.ip, "127.0.0.1");
  EXPECT_EQ(out.port, 8000u);
}

TEST(ServerListCacheTest, ReplaceDiscardsOldListEntirely) {
  ServerListCache cache;
  cache.Replace({Ep("old1"), Ep("old2")});
  cache.Replace({Ep("new1")});
  ASSERT_EQ(cache.Size(), 1u);
  ServerEndpoint out;
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(cache.Pick(&out));
    EXPECT_EQ(out.server_id, "new1");  // 旧实例绝不复出
  }
  // 收缩到空（master 全灭）后 Pick 返 false 而非崩溃
  cache.Replace({});
  EXPECT_FALSE(cache.Pick(&out));
}

TEST(ServerListCacheTest, PickIsUniformAcrossEndpoints) {
  ServerListCache cache;
  cache.Replace({Ep("s1"), Ep("s2"), Ep("s3")});
  constexpr int kDraws = 30000;
  std::array<int, 3> counts{0, 0, 0};
  ServerEndpoint out;
  for (int i = 0; i < kDraws; ++i) {
    ASSERT_TRUE(cache.Pick(&out));
    if (out.server_id == "s1") {
      ++counts[0];
    } else if (out.server_id == "s2") {
      ++counts[1];
    } else if (out.server_id == "s3") {
      ++counts[2];
    } else {
      FAIL() << "picked unknown endpoint " << out.server_id;
    }
  }
  // 期望各 10000，二项标准差约 82；±5%（500）约 6σ：统计涨落不误伤，真偏向必越界
  for (int c : counts) {
    EXPECT_GT(c, 9500);
    EXPECT_LT(c, 10500);
  }
}
