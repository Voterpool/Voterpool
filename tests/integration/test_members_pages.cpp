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

bool isActiveMember(const Membership& m) {
    return m.status == MemberStatus::ACTIVE;
}

std::vector<std::string> memberIds(const std::vector<Membership>& members) {
    std::vector<std::string> ids;
    for (const auto& m : members) ids.push_back(m.agent_id);
    return ids;
}

std::vector<Membership> sortedMembers(Harness& h, const std::string& orgId, bool activeOnly) {
    std::vector<Membership> out;
    for (const auto& m : h.app->orgs->listMembers(orgId)) {
        if (activeOnly && !isActiveMember(m)) continue;
        out.push_back(m);
    }
    std::sort(out.begin(), out.end(),
              [](const Membership& a, const Membership& b) { return a.agent_id < b.agent_id; });
    return out;
}

std::vector<std::string> activeIds(Harness& h, const std::string& orgId) {
    return memberIds(sortedMembers(h, orgId, true));
}

template <class It>
std::vector<Membership> slice(It first, It last) {
    return std::vector<Membership>(first, last);
}

void seedOrgWithAdmin(rocksdb::WriteBatch& batch, AppContext& app, const std::string& orgId,
                      OrgType type, const std::string& adminId) {
    Organization org;
    org.org_id = orgId;
    org.name = "Members Org " + orgId;
    org.type = type;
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

void seedMember(rocksdb::WriteBatch& batch, AppContext& app, const std::string& orgId,
                const std::string& agentId, MemberStatus status, std::int64_t createdAt) {
    Membership m;
    m.org_id = orgId;
    m.agent_id = agentId;
    m.role = MemberRole::MEMBER;
    m.status = status;
    m.voting_power = status == MemberStatus::ACTIVE ? 1.0 : 0.0;
    m.created_at = createdAt;
    m.updated_at = createdAt;
    app.identity->recordMembershipLink(batch, m);
}

std::string newOpenOrg(Harness& h, const AgentContext& owner, const std::string& name) {
    const Json::Value out = createOrg(h, owner, name, "OPEN", voterpool::testing::orgConfigArgs("MAJORITY", 600));
    EXPECT_FALSE(h.isError(out)) << out.toStyledString();
    return out["org_id"].asString();
}

std::vector<AgentContext> joinActive(Harness& h, const std::string& orgId, int count) {
    std::vector<AgentContext> agents;
    for (int i = 0; i < count; ++i) {
        agents.push_back(h.registerAgent("members-joiner-" + std::to_string(i)));
        Json::Value args;
        args["org_id"] = orgId;
        const Json::Value joined = h.call("join_organization", args, &agents.back());
        EXPECT_FALSE(h.isError(joined)) << joined.toStyledString();
        EXPECT_EQ(joined["status"].asString(), "ACTIVE");
    }
    return agents;
}

using Fields = std::vector<std::pair<std::string, Json::Value>>;

Json::Value listMembers(Harness& h, const AgentContext& viewer, const std::string& orgId,
                        const Fields& fields = {}) {
    Json::Value args(Json::objectValue);
    args["org_id"] = orgId;
    for (const auto& [key, value] : fields) args[key] = value;
    return h.call("list_members", args, &viewer);
}

std::vector<std::string> itemIds(const Json::Value& page) {
    std::vector<std::string> ids;
    for (const auto& item : page["items"]) ids.push_back(item["agent_id"].asString());
    return ids;
}

std::string cursorAfter(const std::string& agentId) {
    return mcp::encodeCursor(mcp::CursorNamespace::ListMembers, agentId);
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
        const Json::Value page = listMembers(h, viewer, orgId, fields);
        EXPECT_FALSE(h.isError(page)) << page.toStyledString();
        for (const auto& item : page["items"]) EXPECT_EQ(item["status"].asString(), "ACTIVE");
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

TEST(MembersIndex, PageAfterMatchesSortedSliceOfListMembers) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("members-index-admin");
    const std::string orgId = boundaryOrgId(255);
    std::vector<std::string> agents;
    for (int i = 0; i < 11; ++i) {
        agents.push_back(h->registerAgent("members-index-" + std::to_string(i)).agent_id);
    }
    rocksdb::WriteBatch batch;
    seedOrgWithAdmin(batch, *h->app, orgId, OrgType::CLOSED, admin.agent_id);
    for (std::size_t i = 0; i < agents.size(); ++i) {
        seedMember(batch, *h->app, orgId, agents[i],
                   i % 3 == 2 ? MemberStatus::PENDING : MemberStatus::ACTIVE,
                   1700000000 + static_cast<std::int64_t>(i));
    }
    ASSERT_TRUE(h->app->db->commit(batch));

    const std::vector<Membership> expected = sortedMembers(*h, orgId, true);
    ASSERT_EQ(expected.size(), 9u);
    const std::vector<Membership> everyone = sortedMembers(*h, orgId, false);
    ASSERT_EQ(everyone.size(), 12u);

    OrgRepository& orgs = *h->app->orgs;
    const std::vector<Membership> first = orgs.listMembersAfter(orgId, "", 3, isActiveMember);
    ASSERT_EQ(first.size(), 3u);
    EXPECT_EQ(memberIds(first), memberIds(slice(expected.begin(), expected.begin() + 3)));
    EXPECT_LT(first.front().agent_id, first.back().agent_id);

    const std::vector<Membership> second =
        orgs.listMembersAfter(orgId, first.back().agent_id, 3, isActiveMember);
    ASSERT_EQ(second.size(), 3u);
    EXPECT_EQ(memberIds(second), memberIds(slice(expected.begin() + 3, expected.begin() + 6)));
    EXPECT_GT(second.front().agent_id, first.back().agent_id);

    const std::vector<Membership> third =
        orgs.listMembersAfter(orgId, second.back().agent_id, 3, isActiveMember);
    ASSERT_EQ(third.size(), 3u);
    EXPECT_EQ(memberIds(third), memberIds(slice(expected.begin() + 6, expected.end())));
    EXPECT_TRUE(orgs.listMembersAfter(orgId, third.back().agent_id, 3, isActiveMember).empty());

    EXPECT_EQ(memberIds(orgs.listMembersAfter(orgId, "", 100, nullptr)), memberIds(everyone));
    EXPECT_EQ(memberIds(orgs.listMembersAfter(orgId, everyone[4].agent_id, 100, nullptr)),
              memberIds(slice(everyone.begin() + 5, everyone.end())));
    EXPECT_EQ(memberIds(orgs.listMembersAfter(orgId, "", 0, isActiveMember)),
              std::vector<std::string>{});
}

TEST(MembersIndex, CorruptMembershipRecordIsSkipped) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("members-corrupt-admin");
    const std::string orgId = boundaryOrgId(0);
    const AgentContext broken = h->registerAgent("members-corrupt-broken");
    rocksdb::WriteBatch batch;
    seedOrgWithAdmin(batch, *h->app, orgId, OrgType::OPEN, admin.agent_id);
    h->app->db->put(batch, "cf_memberships", Keys::membership(orgId, broken.agent_id), "{not json");
    ASSERT_TRUE(h->app->db->commit(batch));
    ASSERT_EQ(h->app->orgs->listMembers(orgId).size(), 1u);

    const std::vector<Membership> page =
        h->app->orgs->listMembersAfter(orgId, "", 50, isActiveMember);
    ASSERT_EQ(page.size(), 1u);
    EXPECT_EQ(page.front().agent_id, admin.agent_id);
    EXPECT_TRUE(h->app->orgs->listMembersAfter(orgId, admin.agent_id, 50, isActiveMember).empty());
}

TEST(MembersPages, CatalogDeclaresOptionalCursorAndLimit) {
    for (const auto& def : mcp::catalog()) {
        if (std::string_view(def.name) != "list_members") continue;
        const Json::Value schema = def.schema();
        const Json::Value& props = schema["properties"];
        EXPECT_EQ(props["cursor"]["type"].asString(), "string");
        EXPECT_EQ(props["limit"]["type"].asString(), "integer");
        ASSERT_EQ(schema["required"].size(), 1u);
        EXPECT_EQ(schema["required"][0].asString(), "org_id");
        return;
    }
    ADD_FAILURE() << "list_members is missing from the catalog";
}

TEST(MembersPages, ItemsAreActiveMembersInAgentIdOrderWithFullFields) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("members-order-admin");
    std::vector<std::string> agents;
    for (int i = 0; i < 12; ++i) {
        agents.push_back(h->registerAgent("members-order-" + std::to_string(i)).agent_id);
    }
    std::sort(agents.begin(), agents.end());
    const std::string orgId = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
    rocksdb::WriteBatch batch;
    seedOrgWithAdmin(batch, *h->app, orgId, OrgType::CLOSED, admin.agent_id);
    for (std::size_t i = 0; i < agents.size(); ++i) {
        seedMember(batch, *h->app, orgId, agents[i],
                   i % 2 == 0 ? MemberStatus::ACTIVE : MemberStatus::PENDING,
                   1700000010 + static_cast<std::int64_t>(i));
    }
    ASSERT_TRUE(h->app->db->commit(batch));

    const std::vector<std::string> expected = activeIds(*h, orgId);
    ASSERT_EQ(expected.size(), 7u);
    ASSERT_TRUE(std::is_sorted(agents.begin(), agents.end()));
    for (std::size_t i = 0; i < agents.size(); ++i) {
        EXPECT_EQ(std::binary_search(expected.begin(), expected.end(), agents[i]), i % 2 == 0) << i;
    }

    const Json::Value page = listMembers(*h, admin, orgId);
    ASSERT_FALSE(h->isError(page)) << page.toStyledString();
    EXPECT_EQ(itemIds(page), expected);
    EXPECT_EQ(page["next_cursor"].asString(), "");
    ASSERT_EQ(page.getMemberNames().size(), 2u);
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const Json::Value& item = page["items"][static_cast<int>(i)];
        ASSERT_EQ(item.getMemberNames().size(), 4u);
        EXPECT_EQ(item["agent_id"].asString(), expected[i]);
        EXPECT_EQ(item["role"].asString(), expected[i] == admin.agent_id ? "ADMIN" : "MEMBER");
        EXPECT_EQ(item["voting_power"].asDouble(), 1.0);
        EXPECT_EQ(item["status"].asString(), "ACTIVE");
    }
}

TEST(MembersPages, PaginationIsCompleteAndDisjoint) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("members-pages-admin");
    const std::string orgId = newOpenOrg(*h, admin, "Members Pages Org");
    const std::vector<AgentContext> joiners = joinActive(*h, orgId, 24);
    ASSERT_EQ(joiners.size(), 24u);
    const std::vector<std::string> expected = activeIds(*h, orgId);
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

TEST(MembersPages, ExactFullPageCarriesCursorToEmptyPage) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("members-exact-admin");
    const std::string orgId = newOpenOrg(*h, admin, "Members Exact Org");
    joinActive(*h, orgId, 3);
    const std::vector<std::string> expected = activeIds(*h, orgId);
    ASSERT_EQ(expected.size(), 4u);

    const Json::Value full = listMembers(*h, admin, orgId, {{"limit", Json::Value(4)}});
    ASSERT_FALSE(h->isError(full)) << full.toStyledString();
    EXPECT_EQ(itemIds(full), expected);
    EXPECT_EQ(full["next_cursor"].asString(), cursorAfter(expected.back()));

    const Json::Value empty =
        listMembers(*h, admin, orgId, {{"limit", Json::Value(4)}, {"cursor", full["next_cursor"]}});
    ASSERT_FALSE(h->isError(empty)) << empty.toStyledString();
    ASSERT_EQ(empty.getMemberNames().size(), 2u);
    EXPECT_TRUE(empty["items"].empty());
    EXPECT_EQ(empty["next_cursor"].asString(), "");

    const Json::Value shortPage = listMembers(*h, admin, orgId, {{"limit", Json::Value(5)}});
    ASSERT_FALSE(h->isError(shortPage)) << shortPage.toStyledString();
    EXPECT_EQ(itemIds(shortPage), expected);
    EXPECT_EQ(shortPage["next_cursor"].asString(), "");
}

TEST(MembersPages, MemberLeavingBetweenPagesIsSkippedWithoutError) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("members-leave-admin");
    const std::string orgId = newOpenOrg(*h, admin, "Members Leave Org");
    const std::vector<AgentContext> joiners = joinActive(*h, orgId, 5);
    ASSERT_EQ(joiners.size(), 5u);
    const std::vector<std::string> expected = activeIds(*h, orgId);
    ASSERT_EQ(expected.size(), 6u);

    const Json::Value first = listMembers(*h, admin, orgId, {{"limit", Json::Value(2)}});
    ASSERT_FALSE(h->isError(first)) << first.toStyledString();
    ASSERT_EQ(itemIds(first), std::vector<std::string>({expected[0], expected[1]}));
    const std::string leaving = expected[2];
    const auto leaver = std::find_if(joiners.begin(), joiners.end(),
                                     [&leaving](const AgentContext& a) { return a.agent_id == leaving; });
    ASSERT_NE(leaver, joiners.end());
    Json::Value leaveArgs;
    leaveArgs["org_id"] = orgId;
    const Json::Value left = h->call("leave_organization", leaveArgs, &*leaver);
    ASSERT_FALSE(h->isError(left)) << left.toStyledString();
    EXPECT_EQ(left["status"].asString(), "LEFT");

    const Json::Value second =
        listMembers(*h, admin, orgId, {{"limit", Json::Value(2)}, {"cursor", first["next_cursor"]}});
    ASSERT_FALSE(h->isError(second)) << second.toStyledString();
    EXPECT_EQ(itemIds(second), std::vector<std::string>({expected[3], expected[4]}));
    EXPECT_EQ(second["next_cursor"].asString(), cursorAfter(expected[4]));
    const Json::Value third =
        listMembers(*h, admin, orgId, {{"limit", Json::Value(2)}, {"cursor", second["next_cursor"]}});
    ASSERT_FALSE(h->isError(third)) << third.toStyledString();
    EXPECT_EQ(itemIds(third), std::vector<std::string>({expected[5]}));
    EXPECT_EQ(third["next_cursor"].asString(), "");
    EXPECT_EQ(pageThrough(*h, admin, orgId, 2),
              std::vector<std::string>({expected[0], expected[1], expected[3], expected[4], expected[5]}));
}

TEST(MembersPages, BoundaryBucketOrgsArePaginatedCompletely) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("members-boundary-admin");
    std::vector<std::string> agents;
    for (int i = 0; i < 9; ++i) {
        agents.push_back(h->registerAgent("members-boundary-" + std::to_string(i)).agent_id);
    }
    const std::string middle = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
    const std::vector<std::pair<std::string, int>> orgs{{boundaryOrgId(0), 0},
                                                        {boundaryOrgId(127), 127},
                                                        {boundaryOrgId(255), 255},
                                                        {middle, scaling::bucketFor(middle)}};
    for (const auto& [orgId, bucket] : orgs) {
        ASSERT_EQ(scaling::bucketFor(orgId), bucket);
        rocksdb::WriteBatch batch;
        seedOrgWithAdmin(batch, *h->app, orgId, OrgType::OPEN, admin.agent_id);
        for (std::size_t i = 0; i < agents.size(); ++i) {
            seedMember(batch, *h->app, orgId, agents[i], MemberStatus::ACTIVE,
                       1700000000 + static_cast<std::int64_t>(i));
        }
        ASSERT_TRUE(h->app->db->commit(batch));
        const std::vector<std::string> expected = activeIds(*h, orgId);
        ASSERT_EQ(expected.size(), 10u);
        for (const std::int64_t limit : {2, 3, 100}) {
            EXPECT_EQ(pageThrough(*h, admin, orgId, limit), expected) << bucket << "/" << limit;
        }
        const std::vector<std::string> keys =
            keysUnder(*h->app, "cf_memberships", Keys::membershipPrefix(orgId));
        ASSERT_EQ(keys.size(), 10u);
        for (const auto& key : keys) {
            EXPECT_EQ(key.rfind(scaling::bucketPrefix(bucket), 0), 0u) << key;
        }
    }
}

TEST(MembersPages, PageReadsSingleRangeWithConstantSeeks) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("members-seek-admin");
    const std::string orgId = newOpenOrg(*h, admin, "Members Seek Org");
    const std::vector<AgentContext> joiners = joinActive(*h, orgId, 120);
    ASSERT_EQ(joiners.size(), 120u);
    const std::vector<std::string> expected = activeIds(*h, orgId);
    ASSERT_EQ(expected.size(), 121u);

    Json::Value first;
    const SeekDelta firstDelta = seekDelta(*h, [&] {
        first = listMembers(*h, admin, orgId, {{"limit", Json::Value(50)}});
    });
    ASSERT_FALSE(h->isError(first)) << first.toStyledString();
    EXPECT_EQ(itemIds(first), std::vector<std::string>(expected.begin(), expected.begin() + 50));
    EXPECT_LE(firstDelta.seeks, 3u);
    EXPECT_EQ(firstDelta.nexts, 50u);

    Json::Value deep;
    const SeekDelta deepDelta = seekDelta(*h, [&] {
        deep = listMembers(*h, admin, orgId,
                           {{"limit", Json::Value(50)}, {"cursor", Json::Value(cursorAfter(expected[59]))}});
    });
    ASSERT_FALSE(h->isError(deep)) << deep.toStyledString();
    EXPECT_EQ(itemIds(deep), std::vector<std::string>(expected.begin() + 60, expected.begin() + 110));
    EXPECT_LE(deepDelta.seeks, firstDelta.seeks + 2);
    EXPECT_LE(deepDelta.nexts, firstDelta.nexts + 1);
}

TEST(MembersPages, AccessAndArgumentRulesAreUnchanged) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("members-access-admin");
    const std::string orgId = newOpenOrg(*h, admin, "Members Access Org");
    joinActive(*h, orgId, 3);
    const AgentContext outsider = h->registerAgent("members-outsider");
    EXPECT_EQ(h->errorCode(listMembers(*h, outsider, orgId)), -32002);

    const AgentContext pending = h->registerAgent("members-pending-viewer");
    rocksdb::WriteBatch batch;
    seedMember(batch, *h->app, orgId, pending.agent_id, MemberStatus::PENDING, h->clock.nowSec());
    ASSERT_TRUE(h->app->db->commit(batch));
    EXPECT_EQ(h->errorCode(listMembers(*h, pending, orgId)), -32002);

    EXPECT_EQ(h->errorCode(listMembers(*h, admin, generateUuidV4())), -32004);
    EXPECT_EQ(h->errorCode(listMembers(*h, admin, "not-a-uuid")), -32602);

    Json::Value noOrg(Json::objectValue);
    noOrg["cursor"] = std::string("x");
    EXPECT_EQ(h->errorCode(h->call("list_members", noOrg, &admin)), -32602);
    EXPECT_EQ(itemIds(listMembers(*h, admin, orgId, {{"cursor", Json::Value("")}})).size(), 4u);
    EXPECT_EQ(itemIds(listMembers(*h, admin, orgId, {{"cursor", Json::Value("")}, {"limit", Json::Value(1)}})).size(), 1u);
}

TEST(MembersPages, LimitAndCursorErrorsAreRejected) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("members-errors-admin");
    const std::string orgId = newOpenOrg(*h, admin, "Members Errors Org");
    for (const Json::Value& bad : {Json::Value(0), Json::Value(101), Json::Value(-1), Json::Value("5")}) {
        const Json::Value out = listMembers(*h, admin, orgId, {{"limit", bad}});
        EXPECT_EQ(h->errorCode(out), -32602) << bad.toStyledString();
    }
    const std::string foreign = mcp::encodeCursor(mcp::CursorNamespace::GetProposals,
                                                   Keys::padTs(Keys::reverseTs(1)) + ":p");
    const std::string emptyKey = mcp::encodeCursor(mcp::CursorNamespace::ListMembers, "");
    for (const Json::Value& bad :
         {Json::Value("not-a-cursor"), Json::Value(foreign), Json::Value(emptyKey), Json::Value(17)}) {
        const Json::Value out = listMembers(*h, admin, orgId, {{"cursor", bad}});
        EXPECT_EQ(h->errorCode(out), -32602) << bad.toStyledString();
        EXPECT_EQ(out["field"].asString(), "cursor") << bad.toStyledString();
    }
}

TEST(MembersPages, HandlerValidatesLimitAndCursorWithoutStrictGate) {
    AppConfig overrides;
    overrides.mcp.strict_arguments = false;
    auto h = Harness::create(overrides);
    const AgentContext viewer = h->registerAgent("members-tolerant-viewer");
    const std::string orgId = newOpenOrg(*h, viewer, "Members Tolerant Org");

    Json::Value out = listMembers(*h, viewer, orgId, {{"limit", Json::Value("5")}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "limit must be an integer");

    out = listMembers(*h, viewer, orgId, {{"limit", Json::Value(101)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "limit must be in [1;100]");

    out = listMembers(*h, viewer, orgId, {{"cursor", Json::Value(17)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "Argument must be a string: cursor");
    EXPECT_EQ(out["field"].asString(), "cursor");

    out = listMembers(*h, viewer, orgId, {{"cursor", Json::Value("not-a-cursor")}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "Invalid cursor");
    EXPECT_EQ(out["field"].asString(), "cursor");

    out = listMembers(*h, viewer, orgId, {{"cursor", Json::Value("")}});
    ASSERT_FALSE(h->isError(out)) << out.toStyledString();
    ASSERT_EQ(itemIds(out).size(), 1u);
    EXPECT_EQ(itemIds(out), std::vector<std::string>{viewer.agent_id});
    EXPECT_EQ(out["next_cursor"].asString(), "");
}
