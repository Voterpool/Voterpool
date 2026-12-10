#include "common/Harness.h"

#include "scaling/BucketResolver.h"
#include "storage/BucketMerge.h"
#include "storage/Codec.h"
#include "storage/Keys.h"

#include <gtest/gtest.h>
#include <json/json.h>
#include <rocksdb/write_batch.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace voterpool;
using voterpool::testing::Harness;

constexpr int kBoundaryBuckets[] = {0, 127, 255};
constexpr std::int64_t kBaseTs = 1700001000;
const std::string kMiddleOrgId = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";

std::string boundaryOrgId(int bucket) {
    std::ifstream in(std::string(VOTERPOOL_FIXTURES_DIR) + "/bucket_vectors.json");
    Json::Value root;
    Json::CharReaderBuilder rb;
    std::string errs;
    EXPECT_TRUE(Json::parseFromStream(rb, in, &root, &errs)) << errs;
    for (const auto& v : root["vectors"]) {
        if (v["bucket"].asInt() == bucket && v.isMember("boundary") && v["boundary"].asBool()) {
            return v["org_id"].asString();
        }
    }
    ADD_FAILURE() << "no boundary vector for bucket " << bucket;
    return {};
}

struct FeedOrg {
    std::string orgId;
    int bucket = 0;
    std::int64_t createdAt = 0;
};

std::string feedTail(const FeedOrg& org) {
    return Keys::padTs(Keys::reverseTs(org.createdAt)) + ":" + org.orgId;
}

struct FeedFixture {
    std::shared_ptr<Harness> h;
    std::vector<FeedOrg> orgs;
    std::int64_t nextTs = kBaseTs;

    static FeedFixture seed() {
        FeedFixture f;
        f.h = Harness::create();
        for (int bucket : kBoundaryBuckets) f.addOrg(boundaryOrgId(bucket));
        f.addOrg(kMiddleOrgId);
        return f;
    }

    void addOrg(const std::string& orgId) {
        Organization org;
        org.org_id = orgId;
        org.name = "merge org " + orgId;
        org.created_at = nextTs;
        org.updated_at = nextTs;
        rocksdb::WriteBatch batch;
        h->app->db->put(batch, "cf_organizations", Keys::org(orgId), Codec::serializeOrg(org));
        h->app->db->put(batch, "cf_indexes", Keys::orgFeed("ACTIVE", nextTs, orgId), "");
        EXPECT_TRUE(h->app->db->commit(batch));
        orgs.push_back(FeedOrg{orgId, scaling::bucketFor(orgId), nextTs});
        ++nextTs;
    }

    void addFeedEntries(const std::vector<std::string>& orgIds) {
        rocksdb::WriteBatch batch;
        std::size_t batched = 0;
        for (const auto& orgId : orgIds) {
            h->app->db->put(batch, "cf_indexes", Keys::orgFeed("ACTIVE", nextTs, orgId), "");
            orgs.push_back(FeedOrg{orgId, scaling::bucketFor(orgId), nextTs});
            ++nextTs;
            if (++batched == 1000) {
                ASSERT_TRUE(h->app->db->commit(batch));
                batch.Clear();
                batched = 0;
            }
        }
        ASSERT_TRUE(h->app->db->commit(batch));
    }

    std::vector<std::string> sortedExpected() const {
        std::vector<std::string> out;
        for (const auto& org : orgs) out.push_back(feedTail(org));
        std::sort(out.begin(), out.end());
        return out;
    }
};

std::vector<BucketMergeScan::Range> feedRanges() {
    std::vector<BucketMergeScan::Range> out;
    for (int b = 0; b < scaling::kBucketCount; ++b) {
        const std::string prefix = Keys::orgFeedActivePrefixIn(b);
        out.push_back({prefix, prefixEnd(prefix)});
    }
    return out;
}

struct Page {
    std::vector<std::string> tails;
    std::vector<std::string> keys;
    std::uint64_t seeks = 0;
    std::uint64_t nexts = 0;
};

Page takePage(Harness& h, const std::vector<BucketMergeScan::Range>& ranges,
              const std::string& cursorTail, std::size_t limit) {
    const std::uint64_t seekBefore = h.app->db->tickerCount(rocksdb::NUMBER_DB_SEEK);
    const std::uint64_t nextBefore = h.app->db->tickerCount(rocksdb::NUMBER_DB_NEXT);
    Page page;
    {
        BucketMergeScan scan(*h.app->db, "cf_indexes", ranges, cursorTail);
        BucketMergeScan::Entry entry;
        while (page.tails.size() < limit && scan.next(entry)) {
            page.tails.push_back(entry.tail);
            page.keys.push_back(entry.key);
        }
    }
    page.seeks = h.app->db->tickerCount(rocksdb::NUMBER_DB_SEEK) - seekBefore;
    page.nexts = h.app->db->tickerCount(rocksdb::NUMBER_DB_NEXT) - nextBefore;
    return page;
}

std::vector<std::string> catalogIds(std::size_t total) {
    std::set<std::string> unique;
    std::vector<std::string> ids;
    const auto tryAdd = [&](const std::int64_t n, const int wantedBucket) {
        const std::string id = "feed-" + std::to_string(n);
        if (scaling::bucketFor(id) != wantedBucket) return;
        if (unique.insert(id).second) ids.push_back(id);
    };
    for (int bucket = 0; bucket < scaling::kBucketCount; ++bucket) {
        for (std::int64_t n = 0;; ++n) {
            const std::size_t before = ids.size();
            tryAdd(n, bucket);
            if (ids.size() != before) break;
        }
    }
    for (std::int64_t n = 0; ids.size() < total; ++n) tryAdd(n, scaling::bucketFor("feed-" + std::to_string(n)));
    return ids;
}

}  // namespace

TEST(BoundedIterator, StopsAtUpperBoundWithoutManualChecks) {
    auto f = FeedFixture::seed();
    const std::string org127 = Keys::org(boundaryOrgId(127));
    const std::string prefix = scaling::bucketPrefix(127);

    auto bounded = f.h->app->db->newBoundedIterator("cf_organizations", prefixEnd(prefix));
    bounded->iter().Seek(prefix);
    std::vector<std::string> keys;
    for (; bounded->iter().Valid(); bounded->iter().Next()) {
        keys.push_back(bounded->iter().key().ToString());
    }

    ASSERT_EQ(keys.size(), 1u);
    EXPECT_EQ(keys.front(), org127);

    auto beyond = f.h->app->db->newIterator("cf_organizations");
    beyond->Seek(prefixEnd(prefix));
    ASSERT_TRUE(beyond->Valid());
    EXPECT_GT(beyond->key().ToString(), prefixEnd(prefix));
    EXPECT_NE(beyond->key().ToString(), org127);
}

TEST(BoundedIterator, EmptyRangeIsInvalidRightAfterSeek) {
    auto f = FeedFixture::seed();
    const std::string prefix = scaling::bucketPrefix(127);

    auto sameBound = f.h->app->db->newBoundedIterator("cf_organizations", prefix);
    sameBound->iter().Seek(prefix);
    EXPECT_FALSE(sameBound->iter().Valid());

    auto noData = f.h->app->db->newBoundedIterator("cf_organizations", "b200:");
    noData->iter().Seek("b199:");
    EXPECT_FALSE(noData->iter().Valid());

    auto beforeData = f.h->app->db->newBoundedIterator("cf_organizations", "b000:");
    beforeData->iter().SeekToFirst();
    EXPECT_FALSE(beforeData->iter().Valid());
}

TEST(BucketMergeScan, FeedPagesAcrossBoundaryBucketsAreCompleteAndOrdered) {
    auto f = FeedFixture::seed();
    ASSERT_EQ(f.orgs.size(), 4u);
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_EQ(f.orgs[i].bucket, kBoundaryBuckets[i]) << f.orgs[i].orgId;
    }
    for (const int boundary : kBoundaryBuckets) {
        ASSERT_NE(f.orgs[3].bucket, boundary) << kMiddleOrgId << " hits a boundary bucket";
    }

    rocksdb::WriteBatch distractors;
    f.h->app->db->put(distractors, "cf_indexes",
                      Keys::orgFeed("DISSOLVED", f.orgs[0].createdAt, f.orgs[0].orgId), "");
    f.h->app->db->put(distractors, "cf_indexes",
                      scaling::scoped(f.orgs[1].bucket, "agent_orgs:agent:" + f.orgs[1].orgId), "");
    ASSERT_TRUE(f.h->app->db->commit(distractors));

    const auto ranges = feedRanges();
    const std::vector<std::string> expected = f.sortedExpected();

    const Page first = takePage(*f.h, ranges, "", 2);
    ASSERT_EQ(first.tails, (std::vector<std::string>(expected.begin(), expected.begin() + 2)));
    const Page second = takePage(*f.h, ranges, first.tails.back(), 2);
    ASSERT_EQ(second.tails, (std::vector<std::string>(expected.begin() + 2, expected.end())));
    EXPECT_TRUE(takePage(*f.h, ranges, second.tails.back(), 2).tails.empty());

    for (const Page* page : {&first, &second}) {
        for (std::size_t i = 0; i < page->tails.size(); ++i) {
            const std::size_t colon = page->keys[i].find(':');
            const int bucket = std::stoi(page->keys[i].substr(1, colon - 1));
            EXPECT_EQ(page->keys[i], Keys::orgFeedActivePrefixIn(bucket) + page->tails[i]);
        }
    }
}

TEST(BucketMergeScan, DeepPageReadsNoMoreThanFirstPagePlusConstant) {
    auto f = FeedFixture::seed();
    constexpr std::size_t kCatalog = 4096;
    constexpr std::size_t kLimit = 50;
    constexpr std::uint64_t kConstant = static_cast<std::uint64_t>(scaling::kBucketCount);

    f.addFeedEntries(catalogIds(kCatalog));
    ASSERT_EQ(f.orgs.size(), kCatalog + 4);

    std::map<int, std::size_t> perBucket;
    for (const auto& org : f.orgs) ++perBucket[org.bucket];
    ASSERT_EQ(perBucket.size(), static_cast<std::size_t>(scaling::kBucketCount));

    const auto ranges = feedRanges();
    const std::vector<std::string> expected = f.sortedExpected();
    const std::ptrdiff_t deepStart = static_cast<std::ptrdiff_t>(expected.size() - kLimit - 1);

    const Page first = takePage(*f.h, ranges, "", kLimit);
    const Page deep = takePage(*f.h, ranges, expected[static_cast<std::size_t>(deepStart)], kLimit);

    ASSERT_EQ(first.tails, (std::vector<std::string>(expected.begin(), expected.begin() + static_cast<std::ptrdiff_t>(kLimit))));
    ASSERT_EQ(deep.tails, (std::vector<std::string>(expected.begin() + deepStart + 1, expected.end())));

    EXPECT_EQ(first.seeks, kConstant);
    EXPECT_EQ(deep.seeks, kConstant);
    EXPECT_EQ(first.nexts, kLimit);
    EXPECT_EQ(deep.nexts, kLimit + 1);
}
