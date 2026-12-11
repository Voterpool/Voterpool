#include "common/FeedCatalog.h"
#include "common/Harness.h"

#include "mcp/tools/Pagination.h"
#include "mcp/tools/ToolRegistry.h"
#include "storage/Keys.h"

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

constexpr std::size_t kManyLinks = 1000;
constexpr std::size_t kDeepAfter = 949;
const std::string kMiddleOrgId = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
const std::string kVectorsPath = std::string(VOTERPOOL_FIXTURES_DIR) + "/bucket_vectors.json";

std::string boundaryOrgId(int bucket) {
    return voterpool::testing::boundaryOrgId(kVectorsPath, bucket);
}

struct LinkedOrg {
    std::string orgId;
    std::string name;
    MemberStatus status = MemberStatus::ACTIVE;
    MemberRole role = MemberRole::MEMBER;
    double votingPower = 1.0;
};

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

bool seedLinks(AppContext& app, const std::string& agentId, const std::vector<LinkedOrg>& orgs) {
    rocksdb::WriteBatch batch;
    std::size_t batched = 0;
    for (const auto& entry : orgs) {
        Organization org;
        org.org_id = entry.orgId;
        org.name = entry.name;
        app.orgs->put(batch, org);

        Membership m;
        m.org_id = entry.orgId;
        m.agent_id = agentId;
        m.role = entry.role;
        m.status = entry.status;
        m.voting_power = entry.votingPower;
        app.identity->recordMembershipLink(batch, m);

        if (++batched == 1000) {
            if (!app.db->commit(batch)) return false;
            batch.Clear();
            batched = 0;
        }
    }
    return batched == 0 || app.db->commit(batch);
}

std::vector<std::string> sortedIds(const std::vector<LinkedOrg>& orgs, MemberStatus status) {
    std::vector<std::string> ids;
    for (const auto& org : orgs) {
        if (org.status == status) ids.push_back(org.orgId);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

std::vector<std::string> allSortedIds(const std::vector<LinkedOrg>& orgs) {
    std::vector<std::string> ids;
    for (const auto& org : orgs) ids.push_back(org.orgId);
    std::sort(ids.begin(), ids.end());
    return ids;
}

std::vector<std::string> slice(const std::vector<std::string>& v, std::size_t from, std::size_t to) {
    EXPECT_LE(from, to);
    EXPECT_LE(to, v.size());
    const std::size_t end = std::min(to, v.size());
    const std::size_t begin = std::min(from, end);
    return std::vector<std::string>(v.begin() + static_cast<std::ptrdiff_t>(begin),
                                    v.begin() + static_cast<std::ptrdiff_t>(end));
}

std::vector<std::string> membershipOrgIds(const std::vector<Membership>& items) {
    std::vector<std::string> ids;
    for (const auto& m : items) ids.push_back(m.org_id);
    return ids;
}

std::vector<std::string> pageOrgIds(const scaling::MembershipPage& page) {
    return membershipOrgIds(page.items);
}

scaling::MembershipPage portPage(Harness& h, const std::string& agentId, const std::string& after,
                                 std::int64_t limit, scaling::MembershipStatusFilter filter) {
    return h.app->identity->orgsOfAgentPageAfter(agentId, after, limit, filter);
}

std::vector<Membership> portPageThrough(Harness& h, const std::string& agentId, std::int64_t limit,
                                        scaling::MembershipStatusFilter filter, int* pagesOut = nullptr) {
    std::vector<Membership> items;
    std::string after;
    int pages = 0;
    do {
        const scaling::MembershipPage page = portPage(h, agentId, after, limit, filter);
        items.insert(items.end(), page.items.begin(), page.items.end());
        after = page.nextOrgId;
        ++pages;
    } while (!after.empty() && pages < 100);
    if (pagesOut) *pagesOut = pages;
    return items;
}

Json::Value getAgent(Harness& h, const AgentContext& viewer, const std::string& agentId,
                     std::vector<std::pair<std::string, Json::Value>> fields = {}) {
    Json::Value args(Json::objectValue);
    args["agent_id"] = agentId;
    for (auto& [key, value] : fields) args[key] = value;
    return h.call("get_agent", args, &viewer);
}

std::vector<std::string> itemOrgIds(const Json::Value& organizations) {
    std::vector<std::string> ids;
    for (const auto& item : organizations["items"]) ids.push_back(item["org_id"].asString());
    return ids;
}

std::vector<std::string> toolPageThrough(Harness& h, const AgentContext& viewer,
                                         const std::string& agentId, std::int64_t limit) {
    std::vector<std::string> ids;
    std::string cursor;
    int pages = 0;
    do {
        const Json::Value out =
            getAgent(h, viewer, agentId,
                     {{"limit", static_cast<Json::Int64>(limit)}, {"cursor", Json::Value(cursor)}});
        EXPECT_FALSE(h.isError(out)) << out.toStyledString();
        for (const auto& id : itemOrgIds(out["organizations"])) ids.push_back(id);
        cursor = out["organizations"]["next_cursor"].asString();
        ++pages;
    } while (!cursor.empty() && pages < 100);
    return ids;
}

struct AgentFixture {
    std::shared_ptr<Harness> h;
    AgentContext viewer{};
    std::string agentId;
    std::string agentName;
    std::vector<LinkedOrg> orgs;

    const LinkedOrg& linked(const std::string& orgId) const {
        for (const auto& org : orgs) {
            if (org.orgId == orgId) return org;
        }
        ADD_FAILURE() << "unknown linked org " << orgId;
        static const LinkedOrg none;
        return none;
    }
};

AgentFixture seedAgent(const std::vector<LinkedOrg>& orgs) {
    AgentFixture f;
    f.h = Harness::create();
    f.viewer = f.h->registerAgent("agent-orgs-viewer");
    const AgentContext member = f.h->registerAgent("agent-orgs-member");
    f.agentId = member.agent_id;
    f.agentName = "agent-orgs-member";
    f.orgs = orgs;
    EXPECT_TRUE(seedLinks(*f.h->app, f.agentId, f.orgs));
    return f;
}

std::vector<LinkedOrg> mixedLinks() {
    std::vector<LinkedOrg> orgs;
    const auto add = [&](const std::string& orgId, MemberStatus status, MemberRole role, double power) {
        orgs.push_back(LinkedOrg{orgId, "linked org " + std::to_string(orgs.size()), status, role, power});
    };
    add(boundaryOrgId(0), MemberStatus::ACTIVE, MemberRole::ADMIN, 100.0);
    add(boundaryOrgId(127), MemberStatus::PENDING, MemberRole::MEMBER, 1.0);
    add(boundaryOrgId(255), MemberStatus::ACTIVE, MemberRole::MEMBER, 3.5);
    add(kMiddleOrgId, MemberStatus::PENDING, MemberRole::MEMBER, 1.0);
    const std::vector<std::string> spread = voterpool::testing::catalogIds(12);
    for (std::size_t i = 0; i < spread.size(); ++i) {
        const MemberStatus status = i % 3 == 0 ? MemberStatus::PENDING : MemberStatus::ACTIVE;
        const MemberRole role =
            status == MemberStatus::ACTIVE && i % 4 == 0 ? MemberRole::ADMIN : MemberRole::MEMBER;
        add(spread[i], status, role, 1.0 + static_cast<double>(i));
    }
    return orgs;
}

}  // namespace

TEST(AgentOrgsPages, CatalogDeclaresOptionalCursorAndLimit) {
    for (const auto& def : mcp::catalog()) {
        if (std::string_view(def.name) != "get_agent") continue;
        const Json::Value schema = def.schema();
        const Json::Value& props = schema["properties"];
        EXPECT_EQ(props["cursor"]["type"].asString(), "string");
        EXPECT_EQ(props["limit"]["type"].asString(), "integer");
        ASSERT_EQ(schema["required"].size(), 1u);
        EXPECT_EQ(schema["required"][0].asString(), "agent_id");
        return;
    }
    ADD_FAILURE() << "get_agent is missing from the catalog";
}

TEST(AgentOrgsPages, PortPagesFollowOrgIdOrderStrictlyAfterCursor) {
    const AgentFixture f = seedAgent(mixedLinks());
    ASSERT_EQ(scaling::bucketFor(boundaryOrgId(0)), 0);
    ASSERT_EQ(scaling::bucketFor(boundaryOrgId(127)), 127);
    ASSERT_EQ(scaling::bucketFor(boundaryOrgId(255)), 255);
    const std::vector<std::string> expected = allSortedIds(f.orgs);
    ASSERT_EQ(expected.size(), 16u);

    const scaling::MembershipPage first =
        portPage(*f.h, f.agentId, "", 4, scaling::MembershipStatusFilter::Any);
    EXPECT_EQ(pageOrgIds(first), slice(expected, 0, 4));
    EXPECT_EQ(first.nextOrgId, expected[3]);

    const scaling::MembershipPage second =
        portPage(*f.h, f.agentId, first.nextOrgId, 4, scaling::MembershipStatusFilter::Any);
    EXPECT_EQ(pageOrgIds(second), slice(expected, 4, 8));
    EXPECT_EQ(second.nextOrgId, expected[7]);

    const scaling::MembershipPage shortPage =
        portPage(*f.h, f.agentId, second.nextOrgId, 9, scaling::MembershipStatusFilter::Any);
    EXPECT_EQ(pageOrgIds(shortPage), slice(expected, 8, 16));
    EXPECT_TRUE(shortPage.nextOrgId.empty());

    const scaling::MembershipPage exact =
        portPage(*f.h, f.agentId, "", 16, scaling::MembershipStatusFilter::Any);
    EXPECT_EQ(pageOrgIds(exact), expected);
    EXPECT_EQ(exact.nextOrgId, expected.back());

    const scaling::MembershipPage beyond =
        portPage(*f.h, f.agentId, expected.back(), 4, scaling::MembershipStatusFilter::Any);
    EXPECT_TRUE(beyond.items.empty());
    EXPECT_TRUE(beyond.nextOrgId.empty());

    ASSERT_LE("0000", expected.front());
    const scaling::MembershipPage fromAbsent =
        portPage(*f.h, f.agentId, "0000", 4, scaling::MembershipStatusFilter::Any);
    EXPECT_EQ(pageOrgIds(fromAbsent), slice(expected, 0, 4));
}

TEST(AgentOrgsPages, PortFiltersByMembershipStatusAcrossPages) {
    const AgentFixture f = seedAgent(mixedLinks());
    const std::vector<std::string> active = sortedIds(f.orgs, MemberStatus::ACTIVE);
    const std::vector<std::string> pending = sortedIds(f.orgs, MemberStatus::PENDING);
    ASSERT_EQ(active.size(), 10u);
    ASSERT_EQ(pending.size(), 6u);

    int pages = 0;
    EXPECT_EQ(
        membershipOrgIds(portPageThrough(*f.h, f.agentId, 3, scaling::MembershipStatusFilter::ActiveOnly, &pages)),
        active);
    EXPECT_EQ(pages, 4);

    EXPECT_EQ(membershipOrgIds(portPageThrough(*f.h, f.agentId, 4, scaling::MembershipStatusFilter::PendingOnly)),
              pending);
    EXPECT_EQ(pageOrgIds(portPage(*f.h, f.agentId, "", 10, scaling::MembershipStatusFilter::PendingOnly)),
              pending);

    const scaling::MembershipPage lastActive = portPage(
        *f.h, f.agentId, active[active.size() - 2], 10, scaling::MembershipStatusFilter::ActiveOnly);
    EXPECT_EQ(pageOrgIds(lastActive), std::vector<std::string>{active.back()});
    EXPECT_TRUE(lastActive.nextOrgId.empty());
    EXPECT_TRUE(
        portPage(*f.h, f.agentId, active.back(), 10, scaling::MembershipStatusFilter::ActiveOnly).items.empty());
    EXPECT_TRUE(portPage(*f.h, "agent-without-links", "", 10, scaling::MembershipStatusFilter::Any).items.empty());
}

TEST(AgentOrgsPages, PagedTraversalMatchesFullList) {
    const AgentFixture f = seedAgent(mixedLinks());
    const std::vector<Membership> full = f.h->app->identity->listOrgsOfAgent(f.agentId);
    ASSERT_EQ(full.size(), 16u);
    for (std::size_t i = 0; i + 1 < full.size(); ++i) EXPECT_LT(full[i].org_id, full[i + 1].org_id);

    const std::vector<Membership> paged =
        portPageThrough(*f.h, f.agentId, 5, scaling::MembershipStatusFilter::Any);
    ASSERT_EQ(paged.size(), full.size());
    for (std::size_t i = 0; i < full.size(); ++i) {
        EXPECT_EQ(paged[i].org_id, full[i].org_id);
        EXPECT_EQ(paged[i].status, full[i].status);
        EXPECT_EQ(paged[i].role, full[i].role);
        EXPECT_DOUBLE_EQ(paged[i].voting_power, full[i].voting_power);
    }
}

TEST(AgentOrgsPages, ToolPaginatesAcrossBucketBoundaries) {
    const AgentFixture f = seedAgent(mixedLinks());
    const std::vector<std::string> expected = allSortedIds(f.orgs);

    EXPECT_EQ(toolPageThrough(*f.h, f.viewer, f.agentId, 2), expected);
    EXPECT_EQ(toolPageThrough(*f.h, f.viewer, f.agentId, 100), expected);

    const Json::Value first = getAgent(*f.h, f.viewer, f.agentId, {{"limit", Json::Value(3)}});
    ASSERT_FALSE(f.h->isError(first)) << first.toStyledString();
    EXPECT_EQ(first["agent_id"].asString(), f.agentId);
    EXPECT_EQ(first["name"].asString(), f.agentName);
    EXPECT_TRUE(first["created_at"].isIntegral());
    ASSERT_EQ(first["organizations"].getMemberNames().size(), 2u);
    EXPECT_EQ(itemOrgIds(first["organizations"]), slice(expected, 0, 3));
    EXPECT_EQ(first["organizations"]["next_cursor"].asString(),
              mcp::encodeCursor(mcp::CursorNamespace::GetAgentOrganizations, expected[2]));

    const Json::Value second =
        getAgent(*f.h, f.viewer, f.agentId,
                 {{"limit", Json::Value(3)}, {"cursor", first["organizations"]["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(second)) << second.toStyledString();
    EXPECT_EQ(itemOrgIds(second["organizations"]), slice(expected, 3, 6));

    const Json::Value last = getAgent(*f.h, f.viewer, f.agentId, {{"limit", Json::Value(100)}});
    ASSERT_FALSE(f.h->isError(last)) << last.toStyledString();
    EXPECT_EQ(itemOrgIds(last["organizations"]), expected);
    EXPECT_EQ(last["organizations"]["next_cursor"].asString(), "");
}

TEST(AgentOrgsPages, ToolRendersActiveAndPendingMemberships) {
    const AgentFixture f = seedAgent(mixedLinks());
    const Json::Value out = getAgent(*f.h, f.viewer, f.agentId);
    ASSERT_FALSE(f.h->isError(out)) << out.toStyledString();
    const Json::Value& items = out["organizations"]["items"];
    ASSERT_EQ(items.size(), 16u);

    int activeSeen = 0;
    int pendingSeen = 0;
    std::vector<std::string> ids;
    for (const auto& item : items) {
        const std::string orgId = item["org_id"].asString();
        ids.push_back(orgId);
        const LinkedOrg& org = f.linked(orgId);
        EXPECT_EQ(item["name"].asString(), org.name);
        EXPECT_EQ(item["role"].asString(), std::string(toString(org.role)));
        EXPECT_EQ(item["status"].asString(), std::string(toString(org.status)));
        EXPECT_DOUBLE_EQ(item["voting_power"].asDouble(), org.votingPower);
        if (org.status == MemberStatus::ACTIVE) {
            ++activeSeen;
        } else {
            ++pendingSeen;
        }
    }
    EXPECT_EQ(activeSeen, 10);
    EXPECT_EQ(pendingSeen, 6);
    EXPECT_EQ(ids, allSortedIds(f.orgs));
    EXPECT_EQ(out["organizations"]["next_cursor"].asString(), "");
}

TEST(AgentOrgsPages, AgentWithoutMembershipsHasEmptyPage) {
    auto h = Harness::create();
    const AgentContext lonely = h->registerAgent("agent-orgs-lonely");
    const Json::Value out = getAgent(*h, lonely, lonely.agent_id);
    ASSERT_FALSE(h->isError(out)) << out.toStyledString();
    EXPECT_EQ(out["agent_id"].asString(), lonely.agent_id);
    ASSERT_TRUE(out["organizations"]["items"].isArray());
    EXPECT_TRUE(out["organizations"]["items"].empty());
    EXPECT_EQ(out["organizations"]["next_cursor"].asString(), "");
}

TEST(AgentOrgsPages, ExactlyFullPageCarriesCursorToEmptyPage) {
    const std::vector<std::string> ids = voterpool::testing::catalogIds(3);
    std::vector<LinkedOrg> orgs;
    for (const auto& id : ids) orgs.push_back(LinkedOrg{id, "exact org " + id});
    const AgentFixture f = seedAgent(orgs);

    const Json::Value full = getAgent(*f.h, f.viewer, f.agentId, {{"limit", Json::Value(3)}});
    ASSERT_FALSE(f.h->isError(full)) << full.toStyledString();
    EXPECT_EQ(itemOrgIds(full["organizations"]), allSortedIds(orgs));
    const std::string cursor = full["organizations"]["next_cursor"].asString();
    ASSERT_FALSE(cursor.empty());

    const Json::Value empty =
        getAgent(*f.h, f.viewer, f.agentId, {{"limit", Json::Value(3)}, {"cursor", Json::Value(cursor)}});
    ASSERT_FALSE(f.h->isError(empty)) << empty.toStyledString();
    EXPECT_TRUE(empty["organizations"]["items"].empty());
    EXPECT_EQ(empty["organizations"]["next_cursor"].asString(), "");

    const Json::Value again =
        getAgent(*f.h, f.viewer, f.agentId,
                 {{"limit", Json::Value(3)}, {"cursor", empty["organizations"]["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(again)) << again.toStyledString();
    EXPECT_EQ(itemOrgIds(again["organizations"]), allSortedIds(orgs));
}

TEST(AgentOrgsPages, LinkWithoutMembershipBetweenPagesIsSkipped) {
    const AgentFixture f = seedAgent(mixedLinks());
    const std::vector<std::string> expected = allSortedIds(f.orgs);
    std::vector<std::string> remaining = expected;
    remaining.erase(remaining.begin() + 3);

    const Json::Value first = getAgent(*f.h, f.viewer, f.agentId, {{"limit", Json::Value(3)}});
    ASSERT_FALSE(f.h->isError(first)) << first.toStyledString();
    const std::string cursor = first["organizations"]["next_cursor"].asString();
    ASSERT_FALSE(cursor.empty());

    rocksdb::WriteBatch batch;
    f.h->app->db->remove(batch, "cf_memberships", Keys::membership(expected[3], f.agentId));
    ASSERT_TRUE(f.h->app->db->commit(batch));
    EXPECT_TRUE(
        f.h->app->db->get("cf_agent_orgs", Keys::agentOrgs(f.agentId, expected[3])).has_value());

    const Json::Value second =
        getAgent(*f.h, f.viewer, f.agentId, {{"limit", Json::Value(3)}, {"cursor", Json::Value(cursor)}});
    ASSERT_FALSE(f.h->isError(second)) << second.toStyledString();
    EXPECT_EQ(itemOrgIds(second["organizations"]), slice(expected, 4, 7));
    EXPECT_FALSE(second["organizations"]["next_cursor"].asString().empty());

    EXPECT_EQ(toolPageThrough(*f.h, f.viewer, f.agentId, 2), remaining);
    std::vector<std::string> full;
    for (const auto& m : f.h->app->identity->listOrgsOfAgent(f.agentId)) full.push_back(m.org_id);
    EXPECT_EQ(full, remaining);
}

TEST(AgentOrgsPages, LimitAndCursorErrorsAreRejected) {
    const AgentFixture f = seedAgent(mixedLinks());
    const std::vector<std::string> expected = allSortedIds(f.orgs);
    for (const Json::Value& bad : {Json::Value(0), Json::Value(101), Json::Value(-1), Json::Value("5")}) {
        const Json::Value out = getAgent(*f.h, f.viewer, f.agentId, {{"limit", bad}});
        EXPECT_EQ(f.h->errorCode(out), -32602) << bad.toStyledString();
    }

    const std::string foreign =
        mcp::encodeCursor(mcp::CursorNamespace::WhoamiMemberships, expected[0]);
    for (const Json::Value& bad : {Json::Value("not-a-cursor"), Json::Value(foreign), Json::Value(17)}) {
        const Json::Value out = getAgent(*f.h, f.viewer, f.agentId, {{"cursor", bad}});
        EXPECT_EQ(f.h->errorCode(out), -32602) << bad.toStyledString();
        EXPECT_EQ(out["field"].asString(), "cursor");
    }

    const Json::Value missing = getAgent(*f.h, f.viewer, "00000000-0000-4000-8000-000000000000");
    EXPECT_EQ(f.h->errorCode(missing), -32004);

    Json::Value noAgentId(Json::objectValue);
    noAgentId["cursor"] = foreign;
    EXPECT_EQ(f.h->errorCode(f.h->call("get_agent", noAgentId, &f.viewer)), -32602);
}

TEST(AgentOrgsPages, HandlerValidatesLimitAndCursorWithoutStrictGate) {
    AppConfig overrides;
    overrides.mcp.strict_arguments = false;
    auto h = Harness::create(overrides);
    const AgentContext viewer = h->registerAgent("agent-orgs-tolerant-viewer");
    const std::string agentId = h->registerAgent("agent-orgs-tolerant-member").agent_id;

    Json::Value out = getAgent(*h, viewer, agentId, {{"limit", Json::Value("5")}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "limit must be an integer");

    out = getAgent(*h, viewer, agentId, {{"limit", Json::Value(101)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "limit must be in [1;100]");

    out = getAgent(*h, viewer, agentId, {{"cursor", Json::Value(17)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "Argument must be a string: cursor");
    EXPECT_EQ(out["field"].asString(), "cursor");

    out = getAgent(*h, viewer, agentId, {{"cursor", Json::Value("not-a-cursor")}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "Invalid cursor");
    EXPECT_EQ(out["field"].asString(), "cursor");

    out = getAgent(*h, viewer, agentId, {{"cursor", Json::Value("")}});
    ASSERT_FALSE(h->isError(out)) << out.toStyledString();
    EXPECT_TRUE(out["organizations"]["items"].empty());
    EXPECT_EQ(out["organizations"]["next_cursor"].asString(), "");
}

TEST(AgentOrgsPages, DeepPageReadsNoMoreIteratorOpsThanFirstPagePlusConstant) {
    std::vector<LinkedOrg> orgs;
    for (const auto& id : voterpool::testing::catalogIds(kManyLinks)) {
        orgs.push_back(LinkedOrg{id, "cost org " + std::to_string(orgs.size())});
    }
    const AgentFixture f = seedAgent(orgs);
    const std::vector<std::string> expected = allSortedIds(orgs);
    ASSERT_EQ(expected.size(), kManyLinks);
    std::vector<std::size_t> perBucket(static_cast<std::size_t>(scaling::kBucketCount), 0);
    for (const auto& org : orgs) ++perBucket[static_cast<std::size_t>(scaling::bucketFor(org.orgId))];
    for (const auto& count : perBucket) EXPECT_GT(count, 0u);

    scaling::MembershipPage first;
    scaling::MembershipPage deep;
    const SeekDelta firstDelta = seekDelta(*f.h, [&] {
        first = portPage(*f.h, f.agentId, "", 50, scaling::MembershipStatusFilter::Any);
    });
    const SeekDelta deepDelta = seekDelta(*f.h, [&] {
        deep = portPage(*f.h, f.agentId, expected[kDeepAfter], 50, scaling::MembershipStatusFilter::Any);
    });
    EXPECT_EQ(pageOrgIds(first), slice(expected, 0, 50));
    EXPECT_EQ(pageOrgIds(deep), slice(expected, kDeepAfter + 1, kDeepAfter + 51));
    EXPECT_LE(deepDelta.seeks, firstDelta.seeks + static_cast<std::uint64_t>(scaling::kBucketCount));
    EXPECT_LE(deepDelta.nexts, firstDelta.nexts + static_cast<std::uint64_t>(scaling::kBucketCount));

    Json::Value toolFirst;
    Json::Value toolDeep;
    const SeekDelta toolFirstDelta = seekDelta(*f.h, [&] {
        toolFirst = getAgent(*f.h, f.viewer, f.agentId, {{"limit", Json::Value(50)}});
    });
    const Json::Value deepCursor(mcp::encodeCursor(mcp::CursorNamespace::GetAgentOrganizations,
                                                   expected[kDeepAfter]));
    const SeekDelta toolDeepDelta = seekDelta(*f.h, [&] {
        toolDeep = getAgent(*f.h, f.viewer, f.agentId, {{"limit", Json::Value(50)}, {"cursor", deepCursor}});
    });
    ASSERT_FALSE(f.h->isError(toolFirst)) << toolFirst.toStyledString();
    ASSERT_FALSE(f.h->isError(toolDeep)) << toolDeep.toStyledString();
    EXPECT_EQ(itemOrgIds(toolFirst["organizations"]), slice(expected, 0, 50));
    EXPECT_EQ(itemOrgIds(toolDeep["organizations"]), slice(expected, kDeepAfter + 1, kDeepAfter + 51));
    EXPECT_LE(toolDeepDelta.seeks, toolFirstDelta.seeks + static_cast<std::uint64_t>(scaling::kBucketCount));
    EXPECT_LE(toolDeepDelta.nexts, toolFirstDelta.nexts + static_cast<std::uint64_t>(scaling::kBucketCount));
}

TEST(AgentOrgsPages, SparseAgentPageNeedsFewSeeks) {
    const AgentFixture f = seedAgent(mixedLinks());
    std::set<int> occupied;
    for (const auto& org : f.orgs) occupied.insert(scaling::bucketFor(org.orgId));
    ASSERT_GE(occupied.size(), 12u);

    scaling::MembershipPage page;
    const SeekDelta delta = seekDelta(*f.h, [&] {
        page = portPage(*f.h, f.agentId, "", 50, scaling::MembershipStatusFilter::Any);
    });

    EXPECT_EQ(pageOrgIds(page), allSortedIds(f.orgs));
    EXPECT_LE(delta.seeks, occupied.size() + 1u);
    EXPECT_LT(delta.seeks, static_cast<std::uint64_t>(scaling::kBucketCount));
}
