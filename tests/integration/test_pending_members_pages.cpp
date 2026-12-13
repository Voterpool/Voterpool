#include "common/FeedCatalog.h"
#include "common/Harness.h"

#include "core/CryptoUtil.h"
#include "mcp/tools/Pagination.h"
#include "mcp/tools/ToolRegistry.h"
#include "storage/Keys.h"
#include "tests/common/Scenario.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <json/json.h>
#include <rocksdb/write_batch.h>

namespace {

using namespace voterpool;
using voterpool::testing::Harness;

const std::string kVectorsPath = std::string(VOTERPOOL_FIXTURES_DIR) + "/bucket_vectors.json";

std::string boundaryOrgId(int bucket) {
    return voterpool::testing::boundaryOrgId(kVectorsPath, bucket);
}

std::vector<std::string> keysUnder(AppContext& app, const std::string& cf, const std::string& prefix) {
    std::vector<std::string> out;
    auto it = app.db->newIterator(cf);
    for (it->Seek(prefix); it->Valid(); it->Next()) {
        const std::string key = it->key().ToString();
        if (key.rfind(prefix, 0) != 0) break;
        out.push_back(key);
    }
    return out;
}

std::string newClosedOrg(Harness& h, const AgentContext& owner, const std::string& name) {
    const Json::Value out = createOrg(h, owner, name, "CLOSED", voterpool::testing::orgConfigArgs("MAJORITY", 600));
    EXPECT_FALSE(h.isError(out)) << out.toStyledString();
    return out["org_id"].asString();
}

Json::Value join(Harness& h, const AgentContext& agent, const std::string& orgId) {
    Json::Value args;
    args["org_id"] = orgId;
    return h.call("join_organization", args, &agent);
}

void seedClosedOrgWithAdmin(rocksdb::WriteBatch& batch, AppContext& app, const std::string& orgId,
                            const std::string& adminId) {
    Organization org;
    org.org_id = orgId;
    org.name = "Seeded Closed Org " + orgId;
    org.type = OrgType::CLOSED;
    org.status = OrgStatus::ACTIVE;
    org.created_at = 1700000000;
    org.updated_at = org.created_at;
    org.config.consensus_model = ConsensusModel::MAJORITY;
    org.config.voting_duration_sec = 600;
    org.config.power_distribution = PowerDistribution::EQUAL;
    org.total_voting_power = 1.0;
    Membership m;
    m.org_id = orgId;
    m.agent_id = adminId;
    m.role = MemberRole::ADMIN;
    m.status = MemberStatus::ACTIVE;
    m.voting_power = 1.0;
    m.created_at = org.created_at;
    m.updated_at = org.created_at;
    app.orgs->put(batch, org);
    app.identity->recordMembershipLink(batch, m);
}

struct SeededRequest {
    std::string agentId;
    std::int64_t requestedAt = 0;
};

std::vector<SeededRequest> joinRequests(Harness& h, const std::string& orgId, int count,
                                        const std::function<std::int64_t(int)>& stepSeconds) {
    std::vector<SeededRequest> out;
    for (int i = 0; i < count; ++i) {
        const AgentContext agent = h.registerAgent("pending-candidate-" + std::to_string(i));
        const std::int64_t at = h.clock.nowSec();
        const Json::Value joined = join(h, agent, orgId);
        EXPECT_FALSE(h.isError(joined)) << joined.toStyledString();
        out.push_back(SeededRequest{agent.agent_id, at});
        h.clock.advanceSeconds(stepSeconds(i));
    }
    return out;
}

std::vector<SeededRequest> expectedOrder(std::vector<SeededRequest> requests) {
    std::stable_sort(requests.begin(), requests.end(), [](const SeededRequest& a, const SeededRequest& b) {
        if (a.requestedAt != b.requestedAt) return a.requestedAt < b.requestedAt;
        return a.agentId < b.agentId;
    });
    return requests;
}

std::vector<std::string> seededIds(const std::vector<SeededRequest>& v) {
    std::vector<std::string> ids;
    for (const auto& s : v) ids.push_back(s.agentId);
    return ids;
}

std::vector<std::string> itemIds(const Json::Value& page) {
    std::vector<std::string> ids;
    for (const auto& item : page["items"]) ids.push_back(item["agent_id"].asString());
    return ids;
}

std::string cursorAfter(const SeededRequest& s) {
    return mcp::encodeCursor(mcp::CursorNamespace::ListPendingMembers,
                             Keys::padTs(s.requestedAt) + ":" + s.agentId);
}

using Fields = std::vector<std::pair<std::string, Json::Value>>;

Json::Value listPending(Harness& h, const AgentContext& viewer, const std::string& orgId,
                        const Fields& fields = {}) {
    Json::Value args(Json::objectValue);
    args["org_id"] = orgId;
    for (const auto& [key, value] : fields) args[key] = value;
    return h.call("list_pending_members", args, &viewer);
}

std::vector<std::string> pageThrough(Harness& h, const AgentContext& viewer, const std::string& orgId,
                                     std::int64_t limit, int* pagesOut = nullptr) {
    std::vector<std::string> ids;
    std::string cursor;
    int pages = 0;
    do {
        Fields fields;
        fields.emplace_back("limit", Json::Value(static_cast<Json::Int64>(limit)));
        fields.emplace_back("cursor", Json::Value(cursor));
        const Json::Value page = listPending(h, viewer, orgId, fields);
        EXPECT_FALSE(h.isError(page)) << page.toStyledString();
        const std::vector<std::string> pageIds = itemIds(page);
        ids.insert(ids.end(), pageIds.begin(), pageIds.end());
        const std::string next = page["next_cursor"].asString();
        EXPECT_EQ(next.empty(), static_cast<std::int64_t>(pageIds.size()) < limit) << pages;
        cursor = next;
        ++pages;
    } while (!cursor.empty() && pages < 200);
    if (pagesOut) *pagesOut = pages;
    return ids;
}

std::string approveMemberProposal(Harness& h, const AgentContext& author, const std::string& orgId,
                                  const std::string& targetId) {
    Json::Value args;
    args["org_id"] = orgId;
    args["title"] = "Approve " + targetId;
    Json::Value action;
    action["kind"] = "APPROVE_MEMBER";
    action["payload"]["target_agent_id"] = targetId;
    args["action"] = action;
    const Json::Value out = h.call("create_proposal", args, &author);
    EXPECT_FALSE(h.isError(out)) << out.toStyledString();
    return out["proposal_id"].asString();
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

}  // namespace

TEST(PendingIndex, JoinWritesSingleKeyWithMembershipTime) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-index-admin");
    const AgentContext candidate = h->registerAgent("pending-index-candidate");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Index Org");

    const std::int64_t now = h->clock.nowSec();
    const Json::Value joined = join(*h, candidate, orgId);
    ASSERT_FALSE(h->isError(joined)) << joined.toStyledString();
    EXPECT_EQ(joined["status"].asString(), "PENDING");

    EXPECT_EQ(keysUnder(*h->app, "cf_indexes", Keys::pendingPrefix(orgId)),
              std::vector<std::string>{Keys::pending(orgId, now, candidate.agent_id)});
    EXPECT_EQ(h->app->db->get("cf_indexes", Keys::pending(orgId, now, candidate.agent_id)).value_or("x"), "");
    EXPECT_TRUE(h->app->indexes->hasPending(orgId, now, candidate.agent_id));
    EXPECT_EQ(h->app->orgs->getMembership(orgId, candidate.agent_id)->created_at, now);
}

TEST(PendingIndex, JoinWritesKeyUnderOwnerBucket) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-index-bucket-admin");
    const AgentContext candidate = h->registerAgent("pending-index-bucket-candidate");
    for (const int bucket : {0, 255}) {
        const std::string orgId = boundaryOrgId(bucket);
        ASSERT_EQ(scaling::bucketFor(orgId), bucket);
        rocksdb::WriteBatch batch;
        seedClosedOrgWithAdmin(batch, *h->app, orgId, admin.agent_id);
        ASSERT_TRUE(h->app->db->commit(batch));

        const std::int64_t now = h->clock.nowSec();
        ASSERT_FALSE(h->isError(join(*h, candidate, orgId))) << bucket;
        const std::string prefix = Keys::pendingPrefix(orgId);
        ASSERT_EQ(prefix.rfind(scaling::bucketPrefix(bucket), 0), 0u);
        EXPECT_EQ(keysUnder(*h->app, "cf_indexes", prefix),
                  std::vector<std::string>{Keys::pending(orgId, now, candidate.agent_id)})
            << bucket;
        EXPECT_EQ(h->app->db->get("cf_indexes", Keys::pending(orgId, now, candidate.agent_id)).value_or("missing"), "")
            << bucket;
    }
}

TEST(PendingIndex, ApproveMemberRemovesKeyAndActivatesMembership) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-approve-admin");
    const AgentContext candidate = h->registerAgent("pending-approve-candidate");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Approve Org");
    const std::int64_t requestedAt = h->clock.nowSec();
    ASSERT_FALSE(h->isError(join(*h, candidate, orgId)));
    ASSERT_EQ(keysUnder(*h->app, "cf_indexes", Keys::pendingPrefix(orgId)).size(), 1u);

    const std::string pid = approveMemberProposal(*h, admin, orgId, candidate.agent_id);
    h->clock.advanceSeconds(3);
    vote(*h, admin, pid, "YES");
    ASSERT_EQ(h->app->proposals->get(orgId, pid)->status, ProposalStatus::PASSED);

    EXPECT_TRUE(keysUnder(*h->app, "cf_indexes", Keys::pendingPrefix(orgId)).empty());
    EXPECT_FALSE(h->app->indexes->hasPending(orgId, requestedAt, candidate.agent_id));
    const auto membership = h->app->orgs->getMembership(orgId, candidate.agent_id);
    ASSERT_TRUE(membership.has_value());
    EXPECT_EQ(membership->status, MemberStatus::ACTIVE);
    EXPECT_EQ(membership->created_at, requestedAt);
    EXPECT_GT(membership->updated_at, requestedAt);
}

TEST(PendingMembersPages, CatalogDeclaresOptionalCursorAndLimit) {
    for (const auto& def : mcp::catalog()) {
        if (std::string_view(def.name) != "list_pending_members") continue;
        const Json::Value schema = def.schema();
        const Json::Value& props = schema["properties"];
        EXPECT_EQ(props["cursor"]["type"].asString(), "string");
        EXPECT_EQ(props["limit"]["type"].asString(), "integer");
        ASSERT_EQ(schema["required"].size(), 1u);
        EXPECT_EQ(schema["required"][0].asString(), "org_id");
        return;
    }
    ADD_FAILURE() << "list_pending_members is missing from the catalog";
}

TEST(PendingMembersPages, ItemsGoOldestFirstWithAgentTiebreak) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-pages-admin");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Pages Org");
    const std::vector<SeededRequest> requests =
        joinRequests(*h, orgId, 12, [](int i) { return i % 4 == 0 ? 0 : 3; });
    const std::vector<SeededRequest> expected = expectedOrder(requests);
    ASSERT_EQ(expected.size(), 12u);
    ASSERT_EQ(expected[0].requestedAt, expected[1].requestedAt);
    EXPECT_LT(expected[0].agentId, expected[1].agentId);
    EXPECT_GT(expected[2].requestedAt, expected[1].requestedAt);
    EXPECT_GT(expected[4].requestedAt, expected[2].requestedAt);

    const Json::Value page = listPending(*h, admin, orgId);
    ASSERT_FALSE(h->isError(page)) << page.toStyledString();
    EXPECT_EQ(itemIds(page), seededIds(expected));
    EXPECT_EQ(page["next_cursor"].asString(), "");
    ASSERT_EQ(page.getMemberNames().size(), 2u);
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const Json::Value& item = page["items"][static_cast<int>(i)];
        ASSERT_EQ(item.getMemberNames().size(), 2u);
        EXPECT_EQ(item["agent_id"].asString(), expected[i].agentId);
        EXPECT_EQ(item["requested_at"].asInt64(), expected[i].requestedAt);
    }
}

TEST(PendingMembersPages, PaginationIsCompleteAndDisjoint) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-pages-disjoint-admin");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Disjoint Org");
    const std::vector<SeededRequest> requests =
        joinRequests(*h, orgId, 25, [](int i) { return i % 4 == 0 ? 0 : 3; });
    const std::vector<std::string> expected = seededIds(expectedOrder(requests));
    ASSERT_EQ(expected.size(), 25u);
    for (const std::int64_t limit : {1, 3, 7, 100}) {
        int pages = 0;
        const std::vector<std::string> ids = pageThrough(*h, admin, orgId, limit, &pages);
        EXPECT_EQ(ids, expected) << limit;
        EXPECT_EQ(std::set<std::string>(ids.begin(), ids.end()).size(), ids.size()) << limit;
        const int total = static_cast<int>(expected.size());
        const int pageSize = static_cast<int>(limit);
        const int expectedPages =
            total % pageSize == 0 ? total / pageSize + 1 : (total + pageSize) / pageSize;
        EXPECT_EQ(pages, expectedPages) << limit;
    }
}

TEST(PendingMembersPages, ExactFullPageCarriesCursorToEmptyPage) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-pages-exact-admin");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Exact Org");
    const std::vector<SeededRequest> expected =
        expectedOrder(joinRequests(*h, orgId, 4, [](int) { return 6; }));
    ASSERT_EQ(expected.size(), 4u);

    const Json::Value full = listPending(*h, admin, orgId, {{"limit", Json::Value(4)}});
    ASSERT_FALSE(h->isError(full)) << full.toStyledString();
    EXPECT_EQ(itemIds(full), seededIds(expected));
    EXPECT_EQ(full["next_cursor"].asString(), cursorAfter(expected.back()));

    const Json::Value empty =
        listPending(*h, admin, orgId, {{"limit", Json::Value(4)}, {"cursor", full["next_cursor"]}});
    ASSERT_FALSE(h->isError(empty)) << empty.toStyledString();
    EXPECT_TRUE(empty["items"].empty());
    EXPECT_EQ(empty["next_cursor"].asString(), "");

    const Json::Value shortPage = listPending(*h, admin, orgId, {{"limit", Json::Value(5)}});
    ASSERT_FALSE(h->isError(shortPage)) << shortPage.toStyledString();
    EXPECT_EQ(itemIds(shortPage), seededIds(expected));
    EXPECT_EQ(shortPage["next_cursor"].asString(), "");
}

TEST(PendingMembersPages, SameSecondRequestsKeepDeterministicOrderAcrossPages) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-pages-same-second-admin");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Same Second Org");
    const std::vector<SeededRequest> requests = joinRequests(*h, orgId, 7, [](int) { return 0; });
    const std::vector<SeededRequest> expected = expectedOrder(requests);
    ASSERT_EQ(expected.size(), 7u);
    for (const auto& s : expected) EXPECT_EQ(s.requestedAt, expected.front().requestedAt);
    const std::vector<std::string> expectedIds = seededIds(expected);
    EXPECT_TRUE(std::is_sorted(expectedIds.begin(), expectedIds.end()));

    for (const std::int64_t limit : {1, 2, 3}) {
        EXPECT_EQ(pageThrough(*h, admin, orgId, limit), seededIds(expected)) << limit;
    }
    EXPECT_EQ(listPending(*h, admin, orgId, {{"limit", Json::Value(1)}})["next_cursor"].asString(),
              cursorAfter(expected[0]));
}

TEST(PendingMembersPages, BoundaryBucketOrgsArePaginatedCompletely) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-pages-boundary-admin");
    const std::string middle = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
    const std::vector<std::pair<std::string, int>> orgs{{boundaryOrgId(0), 0},
                                                        {boundaryOrgId(127), 127},
                                                        {boundaryOrgId(255), 255},
                                                        {middle, scaling::bucketFor(middle)}};
    for (const auto& [orgId, bucket] : orgs) {
        ASSERT_EQ(scaling::bucketFor(orgId), bucket);
        rocksdb::WriteBatch batch;
        seedClosedOrgWithAdmin(batch, *h->app, orgId, admin.agent_id);
        ASSERT_TRUE(h->app->db->commit(batch));
        const std::vector<SeededRequest> requests =
            joinRequests(*h, orgId, 9, [bucket](int i) { return i % 2 == 0 ? 0 : 5 + bucket; });
        const std::vector<std::string> expected = seededIds(expectedOrder(requests));
        ASSERT_EQ(expected.size(), 9u);
        for (const std::int64_t limit : {2, 3, 100}) {
            EXPECT_EQ(pageThrough(*h, admin, orgId, limit), expected) << bucket << "/" << limit;
        }
        ASSERT_EQ(keysUnder(*h->app, "cf_indexes", Keys::pendingPrefix(orgId)).size(), 9u);
        for (const auto& key : keysUnder(*h->app, "cf_indexes", Keys::pendingPrefix(orgId))) {
            EXPECT_EQ(key.rfind(scaling::bucketPrefix(bucket), 0), 0u) << key;
        }
    }
}

TEST(PendingMembersPages, StaleEntriesAreSkipped) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-pages-stale-admin");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Stale Org");
    const std::vector<SeededRequest> requests =
        joinRequests(*h, orgId, 4, [](int) { return 3; });
    const std::vector<std::string> expected = seededIds(expectedOrder(requests));
    ASSERT_EQ(expected.size(), 4u);
    const std::int64_t at = h->clock.nowSec();

    const AgentContext legacyShape = h->registerAgent("pending-stale-legacy-shape");
    const AgentContext alreadyActive = h->registerAgent("pending-stale-active");
    const AgentContext withoutMembership = h->registerAgent("pending-stale-no-membership");
    Membership legacy;
    legacy.org_id = orgId;
    legacy.agent_id = legacyShape.agent_id;
    legacy.status = MemberStatus::PENDING;
    legacy.created_at = at;
    legacy.updated_at = at;
    Membership active;
    active.org_id = orgId;
    active.agent_id = alreadyActive.agent_id;
    active.status = MemberStatus::ACTIVE;
    active.created_at = at;
    active.updated_at = at;
    rocksdb::WriteBatch batch;
    h->app->orgs->putMembership(batch, legacy);
    h->app->db->put(batch, "cf_indexes",
                    scaling::scoped(scaling::bucketFor(orgId), "pending:" + orgId + ":" + legacyShape.agent_id), "");
    h->app->orgs->putMembership(batch, active);
    h->app->indexes->addPending(batch, orgId, at, alreadyActive.agent_id);
    h->app->indexes->addPending(batch, orgId, at, withoutMembership.agent_id);
    h->app->db->put(batch, "cf_indexes", scaling::scoped(scaling::bucketFor(orgId),
                                                         "pending:" + orgId + ":xxxxxxxxxxxxxxxxxxx:stale"), "");
    ASSERT_TRUE(h->app->db->commit(batch));
    ASSERT_EQ(keysUnder(*h->app, "cf_indexes", Keys::pendingPrefix(orgId)).size(), 8u);

    for (const std::int64_t limit : {1, 2, 100}) {
        EXPECT_EQ(pageThrough(*h, admin, orgId, limit), expected) << limit;
    }
    EXPECT_EQ(h->app->indexes->listPending(orgId).size(), 6u);
}

TEST(PendingMembersPages, ApprovedCandidateLeavesListOnEveryPage) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-pages-approve-admin");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Approve Pages Org");
    const std::vector<SeededRequest> requests = joinRequests(*h, orgId, 5, [](int) { return 3; });
    const std::vector<SeededRequest> expected = expectedOrder(requests);
    ASSERT_EQ(expected.size(), 5u);

    const Json::Value first = listPending(*h, admin, orgId, {{"limit", Json::Value(2)}});
    ASSERT_FALSE(h->isError(first)) << first.toStyledString();
    EXPECT_EQ(itemIds(first), seededIds(std::vector<SeededRequest>{expected[0], expected[1]}));
    const std::string approved = expected[2].agentId;
    const std::string pid = approveMemberProposal(*h, admin, orgId, approved);
    vote(*h, admin, pid, "YES");
    ASSERT_EQ(h->app->proposals->get(orgId, pid)->status, ProposalStatus::PASSED);
    ASSERT_EQ(h->app->orgs->getMembership(orgId, approved)->status, MemberStatus::ACTIVE);

    const Json::Value second =
        listPending(*h, admin, orgId, {{"limit", Json::Value(2)}, {"cursor", first["next_cursor"]}});
    ASSERT_FALSE(h->isError(second)) << second.toStyledString();
    EXPECT_EQ(itemIds(second), seededIds(std::vector<SeededRequest>{expected[3], expected[4]}));
    EXPECT_EQ(second["next_cursor"].asString(), cursorAfter(expected[4]));
    const Json::Value tail =
        listPending(*h, admin, orgId, {{"limit", Json::Value(2)}, {"cursor", second["next_cursor"]}});
    ASSERT_FALSE(h->isError(tail)) << tail.toStyledString();
    EXPECT_TRUE(tail["items"].empty());
    EXPECT_EQ(tail["next_cursor"].asString(), "");
    EXPECT_EQ(pageThrough(*h, admin, orgId, 2), seededIds(std::vector<SeededRequest>{
                                                    expected[0], expected[1], expected[3], expected[4]}));
    for (const auto& id : pageThrough(*h, admin, orgId, 1)) EXPECT_NE(id, approved);
}

TEST(PendingMembersPages, CursorOnApprovedCandidateResumesAfterItsPosition) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-pages-cursor-approve-admin");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Cursor Approve Org");
    const std::vector<SeededRequest> expected = expectedOrder(joinRequests(*h, orgId, 5, [](int) { return 3; }));
    ASSERT_EQ(expected.size(), 5u);

    const Json::Value first = listPending(*h, admin, orgId, {{"limit", Json::Value(3)}});
    ASSERT_FALSE(h->isError(first)) << first.toStyledString();
    ASSERT_EQ(first["next_cursor"].asString(), cursorAfter(expected[2]));
    const std::string pid = approveMemberProposal(*h, admin, orgId, expected[2].agentId);
    vote(*h, admin, pid, "YES");

    const Json::Value second =
        listPending(*h, admin, orgId, {{"limit", Json::Value(3)}, {"cursor", first["next_cursor"]}});
    ASSERT_FALSE(h->isError(second)) << second.toStyledString();
    EXPECT_EQ(itemIds(second), seededIds(std::vector<SeededRequest>{expected[3], expected[4]}));
}

TEST(PendingMembersPages, PageReadsSingleRangeWithConstantSeeks) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-pages-seek-admin");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Seek Org");
    const std::vector<SeededRequest> expected = expectedOrder(joinRequests(*h, orgId, 120, [](int) { return 1; }));
    ASSERT_EQ(expected.size(), 120u);

    Json::Value first;
    const SeekDelta firstDelta = seekDelta(*h, [&] {
        first = listPending(*h, admin, orgId, {{"limit", Json::Value(50)}});
    });
    ASSERT_FALSE(h->isError(first)) << first.toStyledString();
    EXPECT_EQ(itemIds(first), seededIds(std::vector<SeededRequest>(expected.begin(), expected.begin() + 50)));
    EXPECT_LE(firstDelta.seeks, 3u);
    EXPECT_EQ(firstDelta.nexts, 50u);

    Json::Value deep;
    const SeekDelta deepDelta = seekDelta(*h, [&] {
        deep = listPending(*h, admin, orgId,
                           {{"limit", Json::Value(50)}, {"cursor", Json::Value(cursorAfter(expected[59]))}});
    });
    ASSERT_FALSE(h->isError(deep)) << deep.toStyledString();
    EXPECT_EQ(itemIds(deep), seededIds(std::vector<SeededRequest>(expected.begin() + 60, expected.begin() + 110)));
    EXPECT_LE(deepDelta.seeks, firstDelta.seeks + 2);
    EXPECT_LE(deepDelta.nexts, firstDelta.nexts + 1);
}

TEST(PendingMembersPages, AccessAndArgumentRulesAreUnchanged) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-pages-access-admin");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Access Org");
    joinRequests(*h, orgId, 4, [](int) { return 3; });
    const AgentContext outsider = h->registerAgent("pending-pages-outsider");
    EXPECT_EQ(h->errorCode(listPending(*h, outsider, orgId)), -32002);
    EXPECT_EQ(h->errorCode(listPending(*h, admin, generateUuidV4())), -32004);

    Json::Value noOrg(Json::objectValue);
    noOrg["cursor"] = std::string("x");
    EXPECT_EQ(h->errorCode(h->call("list_pending_members", noOrg, &admin)), -32602);
    EXPECT_EQ(itemIds(listPending(*h, admin, orgId, {{"cursor", Json::Value("")}})).size(), 4u);
    EXPECT_EQ(itemIds(listPending(*h, admin, orgId, {{"cursor", Json::Value("")}, {"limit", Json::Value(1)}})).size(), 1u);

    const std::string dissolved = newClosedOrg(*h, admin, "Pending Dissolved Org");
    joinRequests(*h, dissolved, 2, [](int) { return 3; });
    Json::Value dissolveArgs;
    dissolveArgs["org_id"] = dissolved;
    ASSERT_FALSE(h->isError(h->call("dissolve_organization", dissolveArgs, &admin)));
    EXPECT_EQ(h->errorCode(listPending(*h, admin, dissolved)), -32004);
}

TEST(PendingMembersPages, LimitAndCursorErrorsAreRejected) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("pending-pages-errors-admin");
    const std::string orgId = newClosedOrg(*h, admin, "Pending Errors Org");
    for (const Json::Value& bad : {Json::Value(0), Json::Value(101), Json::Value(-1), Json::Value("5")}) {
        const Json::Value out = listPending(*h, admin, orgId, {{"limit", bad}});
        EXPECT_EQ(h->errorCode(out), -32602) << bad.toStyledString();
    }
    const std::string foreign = mcp::encodeCursor(mcp::CursorNamespace::GetProposals,
                                                   Keys::padTs(Keys::reverseTs(1)) + ":p");
    const std::string emptyKey = mcp::encodeCursor(mcp::CursorNamespace::ListPendingMembers, "");
    for (const Json::Value& bad :
         {Json::Value("not-a-cursor"), Json::Value(foreign), Json::Value(emptyKey), Json::Value(17)}) {
        const Json::Value out = listPending(*h, admin, orgId, {{"cursor", bad}});
        EXPECT_EQ(h->errorCode(out), -32602) << bad.toStyledString();
        EXPECT_EQ(out["field"].asString(), "cursor") << bad.toStyledString();
    }
}

TEST(PendingMembersPages, HandlerValidatesLimitAndCursorWithoutStrictGate) {
    AppConfig overrides;
    overrides.mcp.strict_arguments = false;
    auto h = Harness::create(overrides);
    const AgentContext viewer = h->registerAgent("pending-pages-tolerant-viewer");
    const std::string orgId = newClosedOrg(*h, viewer, "Pending Tolerant Org");

    Json::Value out = listPending(*h, viewer, orgId, {{"limit", Json::Value("5")}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "limit must be an integer");

    out = listPending(*h, viewer, orgId, {{"limit", Json::Value(101)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "limit must be in [1;100]");

    out = listPending(*h, viewer, orgId, {{"cursor", Json::Value(17)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "Argument must be a string: cursor");
    EXPECT_EQ(out["field"].asString(), "cursor");

    out = listPending(*h, viewer, orgId, {{"cursor", Json::Value("not-a-cursor")}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "Invalid cursor");
    EXPECT_EQ(out["field"].asString(), "cursor");

    out = listPending(*h, viewer, orgId, {{"cursor", Json::Value("")}});
    ASSERT_FALSE(h->isError(out)) << out.toStyledString();
    EXPECT_TRUE(out["items"].empty());
    EXPECT_EQ(out["next_cursor"].asString(), "");
}
