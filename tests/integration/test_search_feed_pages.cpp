#include "common/FeedCatalog.h"
#include "common/Harness.h"

#include "scaling/local_impls.h"
#include "storage/Keys.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace voterpool;
using voterpool::testing::FeedCatalogOrg;
using voterpool::testing::Harness;

constexpr std::size_t kNoDirect = 0;
constexpr std::size_t kAlwaysDirect = std::numeric_limits<std::size_t>::max();
constexpr std::size_t kBigCatalog = 10000;
constexpr std::int64_t kBigCatalogBaseTs = 1600000000;
const std::string kMiddleOrgId = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";

const std::string kVectorsPath = std::string(VOTERPOOL_FIXTURES_DIR) + "/bucket_vectors.json";

std::string boundaryOrgId(int bucket) {
    return voterpool::testing::boundaryOrgId(kVectorsPath, bucket);
}

std::vector<std::string> idsForBucket(const std::string& prefix, int bucket, std::size_t count) {
    std::vector<std::string> ids;
    for (std::int64_t n = 0; ids.size() < count; ++n) {
        const std::string id = prefix + std::to_string(n);
        if (scaling::bucketFor(id) == bucket) ids.push_back(id);
    }
    return ids;
}

std::string cursorText(const std::optional<scaling::FeedCursor>& cursor) {
    return cursor ? std::to_string(cursor->revTs) + ":" + cursor->orgId : std::string();
}

struct SeekDelta {
    std::uint64_t seeks = 0;
    std::uint64_t nexts = 0;
};

template <class F>
SeekDelta seekDelta(Harness& h, F&& op) {
    const std::uint64_t seeks = h.app->db->tickerCount(rocksdb::NUMBER_DB_SEEK);
    const std::uint64_t nexts = h.app->db->tickerCount(rocksdb::NUMBER_DB_NEXT);
    op();
    return SeekDelta{h.app->db->tickerCount(rocksdb::NUMBER_DB_SEEK) - seeks,
                     h.app->db->tickerCount(rocksdb::NUMBER_DB_NEXT) - nexts};
}

template <class Pred>
std::vector<std::string> expectedOrder(const std::vector<FeedCatalogOrg>& orgs, Pred keep) {
    std::vector<const FeedCatalogOrg*> hits;
    for (const auto& org : orgs) {
        if (keep(org)) hits.push_back(&org);
    }
    std::sort(hits.begin(), hits.end(), [](const FeedCatalogOrg* a, const FeedCatalogOrg* b) {
        return a->createdAtSec > b->createdAtSec;
    });
    std::vector<std::string> ids;
    for (const auto* org : hits) ids.push_back(org->orgId);
    return ids;
}

bool hasTag(const FeedCatalogOrg& org, const char* tag) {
    return std::find(org.tags.begin(), org.tags.end(), tag) != org.tags.end();
}

std::vector<std::string> pageThrough(Harness& h, const AgentContext& agent, Json::Value args,
                                     std::int64_t limit) {
    args["limit"] = static_cast<Json::Int64>(limit);
    std::vector<std::string> ids;
    std::string cursor;
    int pages = 0;
    do {
        if (!cursor.empty()) args["cursor"] = cursor;
        const Json::Value out = h.call("search_organizations", args, &agent);
        EXPECT_FALSE(h.isError(out)) << out.toStyledString();
        for (const auto& item : out["items"]) ids.push_back(item["org_id"].asString());
        cursor = out["next_cursor"].asString();
        ++pages;
    } while (!cursor.empty() && pages < 100);
    return ids;
}

struct FilterFixture {
    std::shared_ptr<Harness> h;
    AgentContext agent{};
    std::vector<FeedCatalogOrg> orgs;
    std::map<std::string, const FeedCatalogOrg*> byId;

    std::vector<std::string> expected(const std::function<bool(const FeedCatalogOrg&)>& keep) const {
        return expectedOrder(orgs, keep);
    }

    std::vector<std::string> afterCursor(const std::vector<std::string>& ids,
                                         const scaling::FeedCursor& cursor) const {
        std::vector<std::string> out;
        for (const auto& id : ids) {
            const FeedCatalogOrg& org = *byId.at(id);
            const std::int64_t rev = Keys::reverseTs(org.createdAtSec);
            if (rev > cursor.revTs || (rev == cursor.revTs && id > cursor.orgId)) out.push_back(id);
        }
        return out;
    }

    scaling::FeedCursor cursorOf(const std::string& id) const {
        return scaling::FeedCursor{Keys::reverseTs(byId.at(id)->createdAtSec), id};
    }
};

FilterFixture seedFilterCatalog() {
    FilterFixture f;
    f.h = Harness::create();
    f.agent = f.h->registerAgent("feed-filter-agent");
    std::int64_t ts = 1700001000;
    const auto add = [&](const std::string& id, const char* name, std::vector<std::string> tags,
                         std::string category, OrgType type) {
        f.orgs.push_back(FeedCatalogOrg{id, name, std::move(tags), category, type, ts++});
    };

    add(boundaryOrgId(0), "needle zero", {"alpha"}, "", OrgType::OPEN);
    add(boundaryOrgId(127), "plain one-two-seven", {"alpha", "gamma"}, "betacat", OrgType::CLOSED);
    add(boundaryOrgId(255), "needle two-five-five", {"alpha"}, "betacat", OrgType::OPEN);
    add(kMiddleOrgId, "middle needle", {"alpha", "gamma"}, "betacat", OrgType::CLOSED);

    const std::vector<std::string> spread = voterpool::testing::catalogIds(12);
    add(spread[0], "needle spread zero", {"alpha"}, "", OrgType::OPEN);
    add(spread[1], "spread one", {"gamma"}, "", OrgType::OPEN);
    add(spread[2], "needle spread two", {}, "betacat", OrgType::CLOSED);
    add(spread[3], "spread three", {"alpha"}, "", OrgType::CLOSED);
    add(spread[4], "needle spread four", {"alpha", "gamma"}, "", OrgType::OPEN);
    add(spread[5], "spread five", {}, "betacat", OrgType::OPEN);
    add(spread[6], "spread six", {}, "", OrgType::OPEN);
    add(spread[7], "needle spread seven", {}, "", OrgType::CLOSED);
    add(spread[8], "spread eight", {"gamma"}, "betacat", OrgType::OPEN);
    add(spread[9], "spread nine", {}, "", OrgType::CLOSED);
    add(spread[10], "spread ten", {}, "betacat", OrgType::CLOSED);
    add(spread[11], "needle spread eleven", {"gamma"}, "", OrgType::OPEN);

    EXPECT_TRUE(voterpool::testing::seedFeedCatalog(*f.h->app, f.orgs));
    for (const auto& org : f.orgs) f.byId[org.orgId] = &org;
    return f;
}

Json::Value searchArgs(std::vector<std::pair<std::string, Json::Value>> fields) {
    Json::Value args(Json::objectValue);
    for (auto& [key, value] : fields) args[key] = value;
    return args;
}

Json::Value stringList(std::vector<std::string> items) {
    Json::Value list(Json::arrayValue);
    for (auto& item : items) list.append(item);
    return list;
}

}  // namespace

TEST(SearchFeedPages, PortPagesFollowGlobalOrderStrictlyAfterCursor) {
    auto h = Harness::create();
    const std::vector<int> buckets = {0, 127, 255};
    std::vector<std::vector<std::string>> perBucket;
    for (int bucket : buckets) {
        std::vector<std::string> ids{boundaryOrgId(bucket)};
        const std::string prefix = "feed-three-" + std::to_string(bucket) + "-";
        const std::vector<std::string> more = idsForBucket(prefix, bucket, 2);
        ids.insert(ids.end(), more.begin(), more.end());
        ASSERT_EQ(ids.size(), 3u);
        for (const auto& id : ids) ASSERT_EQ(scaling::bucketFor(id), bucket) << id;
        perBucket.push_back(ids);
    }

    std::vector<FeedCatalogOrg> orgs;
    std::int64_t ts = 1700002000;
    for (std::size_t round = 0; round < 3; ++round) {
        for (const auto& ids : perBucket) {
            orgs.push_back(FeedCatalogOrg{ids[round], "three-bucket org", {}, "", OrgType::OPEN, ts++});
        }
    }
    ASSERT_TRUE(voterpool::testing::seedFeedCatalog(*h->app, orgs));
    const std::vector<std::string> expected = expectedOrder(orgs, [](const FeedCatalogOrg&) { return true; });
    ASSERT_EQ(expected.size(), 9u);
    for (std::size_t i = 0; i + 1 < expected.size(); ++i) {
        ASSERT_NE(scaling::bucketFor(expected[i]), scaling::bucketFor(expected[i + 1]));
    }

    scaling::IDirectory& directory = *h->app->directory;
    const scaling::FeedQuery all{};

    const scaling::FeedPage first = directory.feedPageAfter(all, std::nullopt, 4);
    ASSERT_EQ(first.orgIds, (std::vector<std::string>(expected.begin(), expected.begin() + 4)));
    ASSERT_TRUE(first.next.has_value());
    EXPECT_EQ(first.next->revTs, Keys::reverseTs(1700002005));
    EXPECT_EQ(first.next->orgId, expected[3]);

    const scaling::FeedPage second = directory.feedPageAfter(all, first.next, 4);
    ASSERT_EQ(second.orgIds, (std::vector<std::string>(expected.begin() + 4, expected.begin() + 8)));
    ASSERT_TRUE(second.next.has_value());

    const scaling::FeedPage shortPage = directory.feedPageAfter(all, second.next, 4);
    EXPECT_EQ(shortPage.orgIds, (std::vector<std::string>{expected[8]}));
    EXPECT_FALSE(shortPage.next.has_value());

    const scaling::FeedCursor last{Keys::reverseTs(1700002000), expected[8]};
    const scaling::FeedPage beyond = directory.feedPageAfter(all, last, 4);
    EXPECT_TRUE(beyond.orgIds.empty());
    EXPECT_FALSE(beyond.next.has_value());

    const scaling::FeedCursor absent{Keys::reverseTs(1700002003), "zzzz"};
    const scaling::FeedPage afterAbsent = directory.feedPageAfter(all, absent, 9);
    EXPECT_EQ(afterAbsent.orgIds, (std::vector<std::string>(expected.begin() + 6, expected.end())));

    std::optional<scaling::FeedCursor> cursor;
    std::vector<std::string> collected;
    for (int round = 0; round < 3; ++round) {
        const scaling::FeedPage page = directory.feedPageAfter(all, cursor, 3);
        ASSERT_EQ(page.orgIds.size(), 3u);
        ASSERT_TRUE(page.next.has_value());
        collected.insert(collected.end(), page.orgIds.begin(), page.orgIds.end());
        cursor = page.next;
    }
    EXPECT_EQ(collected, expected);
    EXPECT_TRUE(directory.feedPageAfter(all, cursor, 3).orgIds.empty());
}

TEST(SearchFeedPages, TagFilterPaginatesAcrossBucketBoundaries) {
    auto f = seedFilterCatalog();
    ASSERT_EQ(scaling::bucketFor(boundaryOrgId(0)), 0);
    ASSERT_EQ(scaling::bucketFor(boundaryOrgId(127)), 127);
    ASSERT_EQ(scaling::bucketFor(boundaryOrgId(255)), 255);

    const std::vector<std::string> expected = f.expected([](const FeedCatalogOrg& org) { return hasTag(org, "alpha"); });
    ASSERT_EQ(expected.size(), 7u);
    EXPECT_EQ(pageThrough(*f.h, f.agent, searchArgs({{"tags", stringList({"ALPHA"})}}), 2), expected);
}

TEST(SearchFeedPages, CategoryFilterPaginatesAcrossBucketBoundaries) {
    auto f = seedFilterCatalog();
    const std::vector<std::string> expected =
        f.expected([](const FeedCatalogOrg& org) { return org.category == "betacat"; });
    ASSERT_GE(expected.size(), 7u);
    EXPECT_EQ(pageThrough(*f.h, f.agent, searchArgs({{"category", Json::Value("BetaCat")}}), 3), expected);
}

TEST(SearchFeedPages, NameQueryPaginatesAcrossBucketBoundaries) {
    auto f = seedFilterCatalog();
    const std::vector<std::string> expected =
        f.expected([](const FeedCatalogOrg& org) { return org.name.find("needle") != std::string::npos; });
    ASSERT_GE(expected.size(), 7u);
    EXPECT_EQ(pageThrough(*f.h, f.agent, searchArgs({{"query", Json::Value("NEEDLE")}}), 2), expected);
}

TEST(SearchFeedPages, TypeFilterPaginatesWithCursor) {
    auto f = seedFilterCatalog();
    const std::vector<std::string> expected =
        f.expected([](const FeedCatalogOrg& org) { return org.type == OrgType::CLOSED; });
    ASSERT_GE(expected.size(), 6u);
    EXPECT_EQ(pageThrough(*f.h, f.agent, searchArgs({{"type", Json::Value("CLOSED")}}), 2), expected);
    EXPECT_EQ(pageThrough(*f.h, f.agent, searchArgs({{"type", Json::Value("CLOSED")}, {"tags", stringList({"alpha"})}}), 1),
              f.expected([](const FeedCatalogOrg& org) { return org.type == OrgType::CLOSED && hasTag(org, "alpha"); }));
}

TEST(SearchFeedPages, FilterChangeBetweenPagesAppliesNewFilterAfterCursor) {
    auto f = seedFilterCatalog();
    const std::vector<std::string> alpha = f.expected([](const FeedCatalogOrg& org) { return hasTag(org, "alpha"); });

    Json::Value firstArgs = searchArgs({{"tags", stringList({"alpha"})}});
    firstArgs["limit"] = 3;
    const Json::Value first = f.h->call("search_organizations", firstArgs, &f.agent);
    ASSERT_FALSE(f.h->isError(first));
    ASSERT_EQ(first["items"].size(), 3u);
    const std::string cursor = first["next_cursor"].asString();
    ASSERT_FALSE(cursor.empty());
    EXPECT_EQ(first["items"][2]["org_id"].asString(), alpha[2]);

    const std::vector<std::string> rest = pageThrough(*f.h, f.agent, searchArgs({{"tags", stringList({"gamma"})}, {"cursor", Json::Value(cursor)}}), 2);
    EXPECT_EQ(rest, f.afterCursor(f.expected([](const FeedCatalogOrg& org) { return hasTag(org, "gamma"); }),
                                  f.cursorOf(alpha[2])));
}

TEST(SearchFeedPages, DissolvedOrganizationBetweenPagesIsSkippedWithoutError) {
    auto f = seedFilterCatalog();
    const std::vector<std::string> alpha = f.expected([](const FeedCatalogOrg& org) { return hasTag(org, "alpha"); });
    ASSERT_GE(alpha.size(), 6u);

    Json::Value firstArgs = searchArgs({{"tags", stringList({"alpha"})}});
    firstArgs["limit"] = 2;
    const Json::Value first = f.h->call("search_organizations", firstArgs, &f.agent);
    ASSERT_FALSE(f.h->isError(first));
    const std::string cursor = first["next_cursor"].asString();
    ASSERT_FALSE(cursor.empty());

    const auto dissolved = f.h->app->engine->dissolveOrganization(alpha[2], f.agent.agent_id);
    ASSERT_TRUE(dissolved.ok());

    Json::Value restArgs = searchArgs({{"tags", stringList({"alpha"})}, {"cursor", Json::Value(cursor)}});
    const Json::Value rest = f.h->call("search_organizations", restArgs, &f.agent);
    ASSERT_FALSE(f.h->isError(rest)) << rest.toStyledString();
    std::vector<std::string> ids;
    for (const auto& item : rest["items"]) ids.push_back(item["org_id"].asString());
    EXPECT_EQ(ids, (std::vector<std::string>(alpha.begin() + 3, alpha.end())));
}

TEST(SearchFeedPages, MalformedCursorIsRejected) {
    auto f = seedFilterCatalog();
    for (const char* cursor : {"251702300799", "abc:org-1", "99999999999999999999:org-1"}) {
        const Json::Value out =
            f.h->call("search_organizations", searchArgs({{"cursor", Json::Value(cursor)}}), &f.agent);
        EXPECT_EQ(f.h->errorCode(out), -32602) << cursor;
    }

    const std::string beyondEnd = std::to_string(Keys::reverseTs(1699990000)) + ":zzzz";
    const Json::Value empty = f.h->call("search_organizations", searchArgs({{"cursor", Json::Value(beyondEnd)}}), &f.agent);
    ASSERT_FALSE(f.h->isError(empty));
    EXPECT_TRUE(empty["items"].empty());
    EXPECT_TRUE(empty["next_cursor"].asString().empty());
}

TEST(SearchFeedPages, CandidateDirectPathMatchesFeedPathByteForByte) {
    auto f = seedFilterCatalog();
    scaling::IDirectory& directory = *f.h->app->directory;
    scaling::LocalDirectory feedOnly(*f.h->app->orgNames, *f.h->app->indexes, *f.h->app->orgs,
                                     *f.h->app->proposals, kNoDirect);
    scaling::LocalDirectory directOnly(*f.h->app->orgNames, *f.h->app->indexes, *f.h->app->orgs,
                                       *f.h->app->proposals, kAlwaysDirect);

    const auto withCandidates = [&](std::set<std::string> ids, std::optional<OrgType> type = std::nullopt) {
        scaling::FeedQuery query;
        query.candidates = std::move(ids);
        query.hasCandidates = true;
        query.type = type;
        return query;
    };
    const std::vector<scaling::FeedQuery> queries = {
        scaling::FeedQuery{},
        withCandidates(directory.scanTag("alpha")),
        withCandidates(directory.scanCategory("betacat")),
        withCandidates(directory.matchName("needle"), OrgType::CLOSED),
        withCandidates(directory.scanTag("gamma"), OrgType::OPEN),
    };

    for (const auto& query : queries) {
        std::optional<scaling::FeedCursor> feedCursor;
        std::optional<scaling::FeedCursor> directCursor;
        int pages = 0;
        do {
            const scaling::FeedPage fromFeed = feedOnly.feedPageAfter(query, feedCursor, 3);
            const scaling::FeedPage fromDirect = directOnly.feedPageAfter(query, directCursor, 3);
            EXPECT_EQ(fromFeed.orgIds, fromDirect.orgIds);
            EXPECT_EQ(cursorText(fromFeed.next), cursorText(fromDirect.next));
            feedCursor = fromFeed.next;
            directCursor = fromDirect.next;
            ASSERT_LE(++pages, 10);
        } while (feedCursor && directCursor);
        EXPECT_EQ(cursorText(feedCursor), cursorText(directCursor));
    }
}

TEST(SearchFeedPages, DeepPageReadsNoMoreIteratorOpsThanFirstPagePlusConstant) {
    auto h = Harness::create();
    AgentContext agent = h->registerAgent("feed-cost-agent");
    const std::vector<FeedCatalogOrg> catalog = voterpool::testing::spreadCatalog(kBigCatalog, kBigCatalogBaseTs);
    ASSERT_TRUE(voterpool::testing::seedFeedCatalog(*h->app, catalog));

    Json::Value firstArgs(Json::objectValue);
    firstArgs["limit"] = 50;
    Json::Value deepArgs = firstArgs;
    deepArgs["cursor"] = std::to_string(Keys::reverseTs(kBigCatalogBaseTs + 50)) + ":" + catalog[50].orgId;

    Json::Value first;
    Json::Value deep;
    const SeekDelta firstDelta = seekDelta(*h, [&] { first = h->call("search_organizations", firstArgs, &agent); });
    const SeekDelta deepDelta = seekDelta(*h, [&] { deep = h->call("search_organizations", deepArgs, &agent); });

    ASSERT_FALSE(h->isError(first));
    ASSERT_FALSE(h->isError(deep));
    ASSERT_EQ(first["items"].size(), 50u);
    ASSERT_EQ(deep["items"].size(), 50u);
    EXPECT_EQ(first["items"][0]["org_id"].asString(), catalog.back().orgId);
    EXPECT_EQ(deep["items"][0]["org_id"].asString(), catalog[49].orgId);
    EXPECT_EQ(deep["items"][49]["org_id"].asString(), catalog[0].orgId);

    EXPECT_LE(deepDelta.seeks, firstDelta.seeks + static_cast<std::uint64_t>(scaling::kBucketCount));
    EXPECT_LE(deepDelta.nexts, firstDelta.nexts + static_cast<std::uint64_t>(scaling::kBucketCount));
}

TEST(SearchFeedPages, SelectiveCandidatesReadNoFeedEntries) {
    auto h = Harness::create();
    AgentContext agent = h->registerAgent("feed-selective-agent");
    const std::vector<FeedCatalogOrg> catalog = voterpool::testing::spreadCatalog(kBigCatalog, kBigCatalogBaseTs);
    ASSERT_TRUE(voterpool::testing::seedFeedCatalog(*h->app, catalog));

    scaling::FeedQuery few;
    few.candidates = {catalog[10].orgId, catalog[2000].orgId, catalog[9000].orgId};
    few.hasCandidates = true;
    scaling::FeedPage page;
    const SeekDelta portDelta = seekDelta(*h, [&] { page = h->app->directory->feedPageAfter(few, std::nullopt, 50); });
    EXPECT_EQ(portDelta.seeks, 0u);
    EXPECT_EQ(portDelta.nexts, 0u);
    EXPECT_EQ(page.orgIds, (std::vector<std::string>{catalog[9000].orgId, catalog[2000].orgId, catalog[10].orgId}));
    EXPECT_FALSE(page.next.has_value());

    rocksdb::WriteBatch batch;
    FeedCatalogOrg rareA = catalog[300];
    FeedCatalogOrg rareB = catalog[7000];
    rareA.category = "rare-cat";
    rareB.category = "rare-cat";
    voterpool::testing::seedFeedCatalogOrg(*h->app, batch, rareA);
    voterpool::testing::seedFeedCatalogOrg(*h->app, batch, rareB);
    ASSERT_TRUE(h->app->db->commit(batch));

    Json::Value out;
    const SeekDelta toolDelta = seekDelta(*h, [&] {
        out = h->call("search_organizations", searchArgs({{"category", Json::Value("rare-cat")}}), &agent);
    });
    ASSERT_FALSE(h->isError(out));
    ASSERT_EQ(out["items"].size(), 2u);
    EXPECT_LT(toolDelta.seeks, 2u * static_cast<std::uint64_t>(scaling::kBucketCount));
}

TEST(SearchFeedPages, WideCandidateSetPaginatesThroughFeedPath) {
    auto h = Harness::create();
    AgentContext agent = h->registerAgent("feed-wide-agent");
    const std::vector<FeedCatalogOrg> catalog = voterpool::testing::spreadCatalog(kBigCatalog, kBigCatalogBaseTs);
    ASSERT_TRUE(voterpool::testing::seedFeedCatalog(*h->app, catalog));

    constexpr std::size_t kWide = 1500;
    ASSERT_GT(kWide, scaling::LocalDirectory::kCandidateDirectMax);
    rocksdb::WriteBatch batch;
    for (std::size_t i = 0; i < kWide; ++i) {
        FeedCatalogOrg wide = catalog[i];
        wide.category = "wide-cat";
        voterpool::testing::seedFeedCatalogOrg(*h->app, batch, wide);
    }
    ASSERT_TRUE(h->app->db->commit(batch));

    std::vector<std::string> expected;
    for (std::size_t i = kWide; i-- > 0;) expected.push_back(catalog[i].orgId);
    const Json::Value args = searchArgs({{"category", Json::Value("wide-cat")}});

    Json::Value head;
    const SeekDelta headDelta = seekDelta(*h, [&] { head = h->call("search_organizations", args, &agent); });
    ASSERT_FALSE(h->isError(head));
    ASSERT_EQ(head["items"].size(), 50u);
    EXPECT_EQ(head["items"][0]["org_id"].asString(), catalog[kWide - 1].orgId);
    EXPECT_FALSE(head["next_cursor"].asString().empty());
    EXPECT_GE(headDelta.seeks, 2u * static_cast<std::uint64_t>(scaling::kBucketCount));

    EXPECT_EQ(pageThrough(*h, agent, args, 100), expected);
}
