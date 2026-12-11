#include "storage/BucketMerge.h"
#include "storage/RocksDBWrapper.h"

#include "tests/common/Harness.h"

#include <gtest/gtest.h>
#include <rocksdb/write_batch.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

using namespace voterpool;

namespace {

const std::vector<std::string> kBucketPrefixes = {"b000:x:", "b127:x:", "b255:x:"};

const std::vector<std::pair<std::string, std::string>> kBucketEntries = {
    {"b000:x:", "05:a"}, {"b000:x:", "09:c"}, {"b000:x:", "01:z"},
    {"b127:x:", "03:b"}, {"b127:x:", "07:d"}, {"b127:x:", "05:b"},
    {"b255:x:", "02:e"}, {"b255:x:", "09:a"}, {"b255:x:", "08:f"},
};

const std::vector<std::string> kBucketOrder = {"01:z", "02:e", "03:b", "05:a", "05:b",
                                               "07:d", "08:f", "09:a", "09:c"};

class MergeScanTest : public ::testing::Test {
protected:
    void SetUp() override {
        cfg_.path = voterpool::testing::tempDbDir();
        db_ = std::make_unique<RocksDBWrapper>(cfg_);
        ASSERT_TRUE(db_->open());
    }

    void TearDown() override {
        db_->close();
        std::error_code ec;
        std::filesystem::remove_all(cfg_.path, ec);
    }

    void put(const std::string& key, const std::string& value = "") {
        rocksdb::WriteBatch batch;
        db_->put(batch, "cf_indexes", key, value);
        ASSERT_TRUE(db_->commit(batch));
    }

    void seedBucketEntries() {
        for (const auto& [prefix, tail] : kBucketEntries) put(prefix + tail, "v:" + tail);
    }

    static std::vector<BucketMergeScan::Range> ranges(const std::vector<std::string>& prefixes) {
        std::vector<BucketMergeScan::Range> out;
        for (const auto& prefix : prefixes) out.push_back({prefix});
        return out;
    }

    static std::vector<std::string> allBucketPrefixes() {
        std::vector<std::string> out;
        for (int b = 0; b < 256; ++b) out.push_back("b" + std::to_string(1000 + b).substr(1) + ":x:");
        return out;
    }

    std::vector<std::string> drain(const std::vector<BucketMergeScan::Range>& rs,
                                   const std::string& cursorTail = "") {
        BucketMergeScan scan(*db_, "cf_indexes", rs, cursorTail);
        std::vector<std::string> out;
        BucketMergeScan::Entry entry;
        while (scan.next(entry)) out.push_back(entry.tail);
        return out;
    }

    std::uint64_t seeks() const { return db_->tickerCount(rocksdb::NUMBER_DB_SEEK); }
    std::uint64_t nexts() const { return db_->tickerCount(rocksdb::NUMBER_DB_NEXT); }

    StorageConfig cfg_;
    std::unique_ptr<RocksDBWrapper> db_;
};

}  // namespace

TEST_F(MergeScanTest, ThreeBucketPrefixesMergeInGlobalOrder) {
    seedBucketEntries();

    BucketMergeScan scan(*db_, "cf_indexes", ranges(kBucketPrefixes), "");
    std::vector<std::string> tails;
    std::vector<std::string> keys;
    std::vector<std::string> values;
    BucketMergeScan::Entry entry;
    while (scan.next(entry)) {
        tails.push_back(entry.tail);
        keys.push_back(entry.key);
        values.push_back(entry.value);
        EXPECT_EQ(entry.key, kBucketPrefixes[entry.range] + entry.tail);
    }

    EXPECT_EQ(tails, kBucketOrder);
    std::vector<std::string> expectedKeys;
    std::vector<std::string> expectedValues;
    for (const auto& tail : kBucketOrder) {
        for (const auto& [prefix, item] : kBucketEntries) {
            if (item == tail) expectedKeys.push_back(prefix + item);
        }
        expectedValues.push_back("v:" + tail);
    }
    EXPECT_EQ(keys, expectedKeys);
    EXPECT_EQ(values, expectedValues);
}

TEST_F(MergeScanTest, SubRangesInsideOneBucketMergeInGlobalOrder) {
    put("b117:feed:ACTIVE:003:p3");
    put("b117:feed:ACTIVE:001:p1");
    put("b117:feed:PASSED:002:p2");
    put("b117:feed:PASSED:000:p0");
    put("b117:feed:REJECTED:004:p4");
    put("b117:feed:DISSOLVED:000:stale");

    const auto rs = ranges({"b117:feed:ACTIVE:", "b117:feed:PASSED:", "b117:feed:REJECTED:"});
    BucketMergeScan scan(*db_, "cf_indexes", rs, "");
    std::vector<std::string> tails;
    std::vector<std::size_t> owners;
    BucketMergeScan::Entry entry;
    while (scan.next(entry)) {
        tails.push_back(entry.tail);
        owners.push_back(entry.range);
    }

    EXPECT_EQ(tails, (std::vector<std::string>{"000:p0", "001:p1", "002:p2", "003:p3", "004:p4"}));
    EXPECT_EQ(owners, (std::vector<std::size_t>{1, 0, 1, 0, 2}));
}

TEST_F(MergeScanTest, CursorResumeIsStrictlyAfterCursor) {
    seedBucketEntries();
    const auto rs = ranges(kBucketPrefixes);

    for (std::size_t i = 0; i < kBucketOrder.size(); ++i) {
        const std::vector<std::string> expected(kBucketOrder.begin() + static_cast<std::ptrdiff_t>(i) + 1,
                                                kBucketOrder.end());
        EXPECT_EQ(drain(rs, kBucketOrder[i]), expected) << "cursor " << kBucketOrder[i];
    }
    const std::vector<std::string> afterAbsent(kBucketOrder.begin() + 3, kBucketOrder.end());
    EXPECT_EQ(drain(rs, "04:absent"), afterAbsent);
}

TEST_F(MergeScanTest, EmptyRangesAreSkipped) {
    seedBucketEntries();
    EXPECT_EQ(drain(ranges({"b001:x:", "b127:x:", "b200:x:"})),
              (std::vector<std::string>{"03:b", "05:b", "07:d"}));
    EXPECT_TRUE(drain(ranges({"b001:x:", "b200:x:"})).empty());
    EXPECT_TRUE(drain(ranges({})).empty());
}

TEST_F(MergeScanTest, TickerCountsIteratorOpsOnceIteratorIsDestroyed) {
    for (int i = 1; i <= 5; ++i) put("b000:x:" + std::to_string(i));

    const std::uint64_t seekBefore = seeks();
    const std::uint64_t nextBefore = nexts();
    {
        auto it = db_->newIterator("cf_indexes");
        it->Seek("b000:x:");
        ASSERT_TRUE(it->Valid());
        for (int i = 0; i < 3; ++i) it->Next();
        ASSERT_TRUE(it->Valid());
        EXPECT_EQ(it->key().ToString(), "b000:x:4");
    }

    EXPECT_EQ(seeks() - seekBefore, 1u);
    EXPECT_EQ(nexts() - nextBefore, 3u);
}

TEST_F(MergeScanTest, TickerCountsMergeAsOneSeekPerRangePlusConsumedEntries) {
    seedBucketEntries();
    const auto rs = ranges(kBucketPrefixes);

    const std::uint64_t seekBefore = seeks();
    const std::uint64_t nextBefore = nexts();
    std::size_t consumed = 0;
    {
        BucketMergeScan scan(*db_, "cf_indexes", rs, "03:b");
        BucketMergeScan::Entry entry;
        while (scan.next(entry)) ++consumed;
    }

    EXPECT_EQ(consumed, 6u);
    EXPECT_EQ(seeks() - seekBefore, rs.size());
    EXPECT_EQ(nexts() - nextBefore, consumed + 1);
}

TEST_F(MergeScanTest, SparseRangesSeekOnlyWhenThePreviousLandingIsBehind) {
    seedBucketEntries();
    const auto rs = ranges(allBucketPrefixes());

    std::uint64_t seekBefore = seeks();
    EXPECT_EQ(drain(rs), kBucketOrder);
    EXPECT_EQ(seeks() - seekBefore, 3u);

    seekBefore = seeks();
    EXPECT_EQ(drain(rs, "05:b"), (std::vector<std::string>{"07:d", "08:f", "09:a", "09:c"}));
    EXPECT_EQ(seeks() - seekBefore, 5u);
}

TEST_F(MergeScanTest, LandingBeyondTheLastRangeEndsTheScanAfterOneSeek) {
    put("b000:x:01:a");
    put("zzz:foreign");
    const auto rs = ranges(allBucketPrefixes());

    std::uint64_t seekBefore = seeks();
    EXPECT_EQ(drain(rs), (std::vector<std::string>{"01:a"}));
    EXPECT_EQ(seeks() - seekBefore, 2u);

    seekBefore = seeks();
    EXPECT_TRUE(drain(rs, "01:a").empty());
    EXPECT_EQ(seeks() - seekBefore, 1u);
}

TEST_F(MergeScanTest, ForeignKeysInsideTheRangeSpanAreNeverEmitted) {
    put("b000:x:01:a");
    put("b050:other:key");
    put("b127:x:02:b");
    put("b127:y:key");
    put("b255:x:03:c");

    EXPECT_EQ(drain(ranges(allBucketPrefixes())),
              (std::vector<std::string>{"01:a", "02:b", "03:c"}));
    EXPECT_EQ(drain(ranges(allBucketPrefixes()), "01:a"),
              (std::vector<std::string>{"02:b", "03:c"}));
    EXPECT_EQ(drain(ranges(allBucketPrefixes()), "02:b"), (std::vector<std::string>{"03:c"}));
}

TEST_F(MergeScanTest, UnsortedRangesMergeInPrefixOrderAndReportCallerIndex) {
    seedBucketEntries();
    const auto rs = ranges({"b255:x:", "b000:x:", "b127:x:"});

    BucketMergeScan scan(*db_, "cf_indexes", rs, "");
    std::vector<std::string> tails;
    std::vector<std::size_t> owners;
    BucketMergeScan::Entry entry;
    while (scan.next(entry)) {
        tails.push_back(entry.tail);
        owners.push_back(entry.range);
    }

    EXPECT_EQ(tails, kBucketOrder);
    EXPECT_EQ(owners, (std::vector<std::size_t>{1, 0, 2, 1, 2, 2, 0, 0, 1}));
}

TEST_F(MergeScanTest, CursorEqualToTheLastStoredKeyLeavesNothing) {
    put("b000:x:01:a");

    EXPECT_TRUE(drain(ranges({"b000:x:"}), "01:a").empty());
    EXPECT_TRUE(drain(ranges(allBucketPrefixes()), "01:a").empty());
    EXPECT_EQ(drain(ranges({"b000:x:"}), "00:zz"), (std::vector<std::string>{"01:a"}));
}
