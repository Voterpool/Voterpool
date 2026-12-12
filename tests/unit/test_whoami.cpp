// whoami: самодиагностика идентичности и мульти-бакетная консистентность;
// register_agent: предупреждение о второй личности под живым токеном.
// (change improve-agent-onboarding-contracts, tasks 3.1-3.2)
#include "common/FeedCatalog.h"
#include "mcp/tools/Pagination.h"
#include "mcp/tools/ToolHelpers.h"
#include "scaling/BucketResolver.h"
#include "storage/Keys.h"
#include "tests/common/Harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <fstream>
#include <json/json.h>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace voterpool;
using namespace voterpool::testing;

#ifdef VOTERPOOL_FIXTURES_DIR
#define FIXTURES_DIR VOTERPOOL_FIXTURES_DIR
#else
#define FIXTURES_DIR "../fixtures"
#endif

namespace {
std::vector<std::pair<std::string, int>> loadBoundaryVectors() {
    std::ifstream in(std::string(FIXTURES_DIR) + "/bucket_vectors.json");
    Json::Value root;
    Json::CharReaderBuilder rb;
    std::string errs;
    Json::parseFromStream(rb, in, &root, &errs);
    std::vector<std::pair<std::string, int>> out;
    for (const auto& v : root["vectors"]) {
        if (v["boundary"].asBool()) out.emplace_back(v["org_id"].asString(), v["bucket"].asInt());
    }
    return out;
}

Organization seededOrg(const std::string& id, const std::string& name) {
    Organization org;
    org.org_id = id;
    org.name = name;
    org.type = OrgType::OPEN;
    org.status = OrgStatus::ACTIVE;
    org.created_at = org.updated_at = 1700000000;
    org.config.consensus_model = ConsensusModel::MAJORITY;
    org.config.voting_duration_sec = 600;
    org.config.power_distribution = PowerDistribution::EQUAL;
    org.total_voting_power = 1.0;
    return org;
}

struct SeededMembership {
    std::string orgId;
    MemberStatus status;
};

void seedMembership(const std::shared_ptr<Harness>& h, const std::string& agentId,
                    const std::string& orgId, MemberStatus status) {
    Organization org = seededOrg(orgId, "Org " + orgId);
    rocksdb::WriteBatch batch;
    h->app->db->put(batch, "cf_organizations", Keys::org(orgId), Codec::serializeOrg(org));
    ASSERT_TRUE(h->app->db->commit(batch));

    Membership m;
    m.org_id = orgId;
    m.agent_id = agentId;
    m.role = MemberRole::MEMBER;
    m.status = status;
    m.voting_power = 1.0;
    m.created_at = m.updated_at = 1700000000;
    rocksdb::WriteBatch mb;
    h->app->identity->recordMembershipLink(mb, m);
    ASSERT_TRUE(h->app->db->commit(mb));
}

std::vector<SeededMembership> seedMixedMemberships(const std::shared_ptr<Harness>& h,
                                                   const std::string& agentId) {
    std::vector<SeededMembership> seeded;
    const std::string vectors = std::string(FIXTURES_DIR) + "/bucket_vectors.json";
    for (const int bucket : {0, 127, 255}) {
        const std::string orgId = voterpool::testing::boundaryOrgId(vectors, bucket);
        EXPECT_FALSE(orgId.empty()) << "no boundary vector for bucket " << bucket;
        if (orgId.empty()) continue;
        seedMembership(h, agentId, orgId, MemberStatus::ACTIVE);
        seeded.push_back(SeededMembership{orgId, MemberStatus::ACTIVE});
    }
    const std::vector<std::string> spread = voterpool::testing::catalogIds(4);
    for (std::size_t i = 0; i < spread.size(); ++i) {
        const MemberStatus status = i % 2 == 0 ? MemberStatus::ACTIVE : MemberStatus::PENDING;
        seedMembership(h, agentId, spread[i], status);
        seeded.push_back(SeededMembership{spread[i], status});
    }
    return seeded;
}

std::vector<std::string> sortedIds(const std::vector<SeededMembership>& seeded, MemberStatus status) {
    std::vector<std::string> ids;
    for (const auto& entry : seeded) {
        if (entry.status == status) ids.push_back(entry.orgId);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

Json::Value whoami(Harness& h, const AgentContext& a,
                   std::vector<std::pair<std::string, Json::Value>> fields = {}) {
    Json::Value args(Json::objectValue);
    for (auto& [key, value] : fields) args[key] = value;
    return h.call("whoami", args, &a);
}

std::vector<std::string> itemOrgIds(const Json::Value& envelope) {
    std::vector<std::string> ids;
    for (const auto& item : envelope["items"]) ids.push_back(item["org_id"].asString());
    return ids;
}

std::vector<std::string> stringIds(const Json::Value& envelope) {
    std::vector<std::string> ids;
    for (const auto& item : envelope["items"]) ids.push_back(item.asString());
    return ids;
}

std::vector<std::string> slice(const std::vector<std::string>& v, std::size_t from, std::size_t to) {
    return std::vector<std::string>(v.begin() + static_cast<std::ptrdiff_t>(from),
                                    v.begin() + static_cast<std::ptrdiff_t>(to));
}
}  // namespace

TEST(Whoami, FreshAgentHasEmptyMembershipsAndPending) {
    auto h = Harness::create();
    AgentContext a = h->registerAgent("whoami-fresh");
    Json::Value out = h->call("whoami", Json::Value(Json::objectValue), &a);
    ASSERT_FALSE(h->isError(out)) << out["message"].asString();
    EXPECT_EQ(out["agent_id"].asString(), a.agent_id);
    EXPECT_TRUE(out["name"].isString());
    EXPECT_TRUE(out["memberships"]["items"].isArray());
    EXPECT_EQ(out["memberships"]["items"].size(), 0u);
    EXPECT_EQ(out["memberships"]["next_cursor"].asString(), "");
    EXPECT_TRUE(out["pending"]["items"].isArray());
    EXPECT_EQ(out["pending"]["items"].size(), 0u);
    EXPECT_EQ(out["pending"]["next_cursor"].asString(), "");
}

TEST(Whoami, ListsActiveMembershipWithOrgName) {
    auto h = Harness::create();
    AgentContext a = h->registerAgent("whoami-member");
    Json::Value orgArgs;
    orgArgs["name"] = "Who Am I Org";
    orgArgs["type"] = "OPEN";
    Json::Value cfg;
    cfg["consensus_model"] = "MAJORITY";
    cfg["voting_duration_sec"] = 600;
    orgArgs["config"] = cfg;
    Json::Value orgOut = h->call("create_organization", orgArgs, &a);
    ASSERT_FALSE(h->isError(orgOut));

    Json::Value out = h->call("whoami", Json::Value(Json::objectValue), &a);
    ASSERT_FALSE(h->isError(out));
    ASSERT_EQ(out["memberships"]["items"].size(), 1u);
    const Json::Value& item = out["memberships"]["items"][0];
    EXPECT_EQ(item["org_id"].asString(), orgOut["org_id"].asString());
    EXPECT_EQ(item["name"].asString(), "Who Am I Org");
    EXPECT_EQ(item["role"].asString(), "ADMIN");
    EXPECT_NEAR(item["voting_power"].asDouble(), 1.0, 1e-9);
    EXPECT_EQ(out["memberships"]["next_cursor"].asString(), "");
    EXPECT_EQ(out["pending"]["items"].size(), 0u);
    EXPECT_EQ(out["pending"]["next_cursor"].asString(), "");
}

// Решающая проверка мульти-бакетности: связи в КРАЙНИХ бакетах (0 и 255)
// плюс середняк — все обязаны появиться в ответе.
TEST(Whoami, MultiBucketMembershipConsistency) {
    auto h = Harness::create();
    AgentContext a = h->registerAgent("whoami-multibucket");

    const auto vectors = loadBoundaryVectors();
    ASSERT_GE(vectors.size(), 2u);

    // Две граничные организации (бакеты из фикстуры — крайние 0/255 при
    // порядке обхода) + одна обычная со случайным бакетом.
    std::vector<std::string> seededIds;
    int used = 0;
    std::set<int> seenBuckets;
    for (const auto& [id, bucket] : vectors) {
        if (!seenBuckets.insert(bucket).second || seededIds.size() >= 2) continue;
        if (used == 0 && bucket != 0 && bucket != 255) continue;  // берём именно крайние
        Organization org = seededOrg(id, "Bucket Org " + std::to_string(seededIds.size()));
        rocksdb::WriteBatch batch;
        h->app->db->put(batch, "cf_organizations", Keys::org(id), Codec::serializeOrg(org));
        h->app->indexes->addFeedActive(batch, org);
        ASSERT_TRUE(h->app->db->commit(batch));
        h->app->directory->indexOrg(id, Keys::nameLower(org.name));

        Membership m;
        m.org_id = id;
        m.agent_id = a.agent_id;
        m.role = MemberRole::MEMBER;
        m.status = MemberStatus::ACTIVE;
        m.voting_power = 1.0;
        m.created_at = m.updated_at = 1700000000;
        rocksdb::WriteBatch mb;
        h->app->identity->recordMembershipLink(mb, m);
        ASSERT_TRUE(h->app->db->commit(mb));
        seededIds.push_back(id);
        ++used;
    }
    ASSERT_EQ(seededIds.size(), 2u);
    EXPECT_NE(scaling::bucketFor(seededIds[0]), scaling::bucketFor(seededIds[1]));

    Json::Value out = h->call("whoami", Json::Value(Json::objectValue), &a);
    ASSERT_FALSE(h->isError(out));
    ASSERT_EQ(out["memberships"]["items"].size(), 2u);
    // Детерминированный порядок: org_id asc.
    EXPECT_LT(out["memberships"]["items"][0]["org_id"].asString(),
              out["memberships"]["items"][1]["org_id"].asString());
    std::set<std::string> got;
    for (const auto& item : out["memberships"]["items"]) got.insert(item["org_id"].asString());
    for (const auto& id : seededIds) EXPECT_TRUE(got.count(id)) << id << " lost in bucket scan";
}

TEST(Whoami, MembershipsPagesAdvanceIndependentlyOfPending) {
    auto h = Harness::create();
    AgentContext a = h->registerAgent("whoami-memberships-pager");
    const std::vector<SeededMembership> seeded = seedMixedMemberships(h, a.agent_id);
    const std::vector<std::string> expectedActive = sortedIds(seeded, MemberStatus::ACTIVE);
    const std::vector<std::string> expectedPending = sortedIds(seeded, MemberStatus::PENDING);
    ASSERT_EQ(expectedActive.size(), 5u);
    ASSERT_EQ(expectedPending.size(), 2u);

    const Json::Value first = whoami(*h, a, {{"memberships_limit", Json::Value(2)}});
    ASSERT_FALSE(h->isError(first)) << first.toStyledString();
    EXPECT_EQ(itemOrgIds(first["memberships"]), slice(expectedActive, 0, 2));
    EXPECT_EQ(first["memberships"]["next_cursor"].asString(),
              mcp::encodeCursor(mcp::CursorNamespace::WhoamiMemberships, expectedActive[1]));
    EXPECT_EQ(stringIds(first["pending"]), expectedPending);
    EXPECT_EQ(first["pending"]["next_cursor"].asString(), "");

    const Json::Value second =
        whoami(*h, a, {{"memberships_limit", Json::Value(2)},
                       {"memberships_cursor", first["memberships"]["next_cursor"]}});
    ASSERT_FALSE(h->isError(second)) << second.toStyledString();
    EXPECT_EQ(itemOrgIds(second["memberships"]), slice(expectedActive, 2, 4));
    EXPECT_FALSE(second["memberships"]["next_cursor"].asString().empty());
    EXPECT_EQ(stringIds(second["pending"]), expectedPending);
    EXPECT_EQ(second["pending"]["next_cursor"].asString(), "");

    const Json::Value third =
        whoami(*h, a, {{"memberships_limit", Json::Value(2)},
                       {"memberships_cursor", second["memberships"]["next_cursor"]}});
    ASSERT_FALSE(h->isError(third)) << third.toStyledString();
    EXPECT_EQ(itemOrgIds(third["memberships"]), slice(expectedActive, 4, 5));
    EXPECT_EQ(third["memberships"]["next_cursor"].asString(), "");
    EXPECT_EQ(stringIds(third["pending"]), expectedPending);

    std::set<std::string> seen;
    for (const Json::Value* page : {&first, &second, &third}) {
        for (const auto& id : itemOrgIds((*page)["memberships"])) {
            EXPECT_TRUE(seen.insert(id).second) << "duplicate across pages: " << id;
        }
    }
    EXPECT_EQ(seen.size(), expectedActive.size());
}

TEST(Whoami, PendingPagesAdvanceIndependentlyOfMemberships) {
    auto h = Harness::create();
    AgentContext a = h->registerAgent("whoami-pending-pager");
    const std::vector<SeededMembership> seeded = seedMixedMemberships(h, a.agent_id);
    const std::vector<std::string> expectedActive = sortedIds(seeded, MemberStatus::ACTIVE);
    const std::vector<std::string> expectedPending = sortedIds(seeded, MemberStatus::PENDING);
    ASSERT_EQ(expectedActive.size(), 5u);
    ASSERT_EQ(expectedPending.size(), 2u);

    const Json::Value first = whoami(*h, a, {{"pending_limit", Json::Value(1)}});
    ASSERT_FALSE(h->isError(first)) << first.toStyledString();
    EXPECT_EQ(stringIds(first["pending"]), slice(expectedPending, 0, 1));
    EXPECT_EQ(first["pending"]["next_cursor"].asString(),
              mcp::encodeCursor(mcp::CursorNamespace::WhoamiPending, expectedPending[0]));
    EXPECT_EQ(itemOrgIds(first["memberships"]), expectedActive);
    EXPECT_EQ(first["memberships"]["next_cursor"].asString(), "");

    const Json::Value second = whoami(*h, a, {{"pending_limit", Json::Value(1)},
                                               {"pending_cursor", first["pending"]["next_cursor"]}});
    ASSERT_FALSE(h->isError(second)) << second.toStyledString();
    EXPECT_EQ(stringIds(second["pending"]), slice(expectedPending, 1, 2));
    EXPECT_EQ(second["pending"]["next_cursor"].asString(),
              mcp::encodeCursor(mcp::CursorNamespace::WhoamiPending, expectedPending[1]));
    EXPECT_EQ(itemOrgIds(second["memberships"]), expectedActive);

    const Json::Value beyond = whoami(
        *h, a, {{"pending_limit", Json::Value(1)},
                {"pending_cursor", second["pending"]["next_cursor"]}});
    ASSERT_FALSE(h->isError(beyond)) << beyond.toStyledString();
    EXPECT_TRUE(stringIds(beyond["pending"]).empty());
    EXPECT_EQ(beyond["pending"]["next_cursor"].asString(), "");
    EXPECT_EQ(itemOrgIds(beyond["memberships"]), expectedActive);
}

TEST(Whoami, RejectsMalformedAndForeignCursors) {
    auto h = Harness::create();
    AgentContext a = h->registerAgent("whoami-cursor-errors");
    const std::string membershipsCursor =
        mcp::encodeCursor(mcp::CursorNamespace::WhoamiMemberships, "org");
    const std::string pendingCursor = mcp::encodeCursor(mcp::CursorNamespace::WhoamiPending, "org");

    Json::Value out = whoami(*h, a, {{"memberships_cursor", Json::Value("not-a-cursor")}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["field"].asString(), "memberships_cursor");

    out = whoami(*h, a, {{"pending_cursor", Json::Value("not-a-cursor")}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["field"].asString(), "pending_cursor");

    out = whoami(*h, a, {{"pending_cursor", Json::Value(membershipsCursor)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["field"].asString(), "pending_cursor");

    out = whoami(*h, a, {{"memberships_cursor", Json::Value(pendingCursor)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["field"].asString(), "memberships_cursor");

    const std::string foreign =
        mcp::encodeCursor(mcp::CursorNamespace::GetAgentOrganizations, "org");
    out = whoami(*h, a, {{"memberships_cursor", Json::Value(foreign)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["field"].asString(), "memberships_cursor");

    out = whoami(*h, a, {{"pending_cursor", Json::Value(17)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["field"].asString(), "pending_cursor");
}

TEST(Whoami, RejectsLimitsOutsideRange) {
    auto h = Harness::create();
    AgentContext a = h->registerAgent("whoami-limit-errors");
    for (const char* field : {"memberships_limit", "pending_limit"}) {
        for (const Json::Value& bad : {Json::Value(0), Json::Value(101), Json::Value("5")}) {
            Json::Value out = whoami(*h, a, {{field, bad}});
            EXPECT_EQ(h->errorCode(out), -32602) << field << " " << bad.toStyledString();
        }
    }
    for (const Json::Value& good : {Json::Value(1), Json::Value(100)}) {
        Json::Value out = whoami(*h, a, {{"memberships_limit", good}, {"pending_limit", good}});
        ASSERT_FALSE(h->isError(out)) << out.toStyledString();
    }
}

TEST(RegisterAgentWarning, AnonymousCallHasNoWarning) {
    auto h = Harness::create();
    Json::Value args;
    args["name"] = "fresh identity";
    Json::Value out = h->call("register_agent", args, nullptr);
    ASSERT_FALSE(h->isError(out));
    EXPECT_FALSE(out.isMember("identity_warning"));
}

TEST(RegisterAgentWarning, AuthenticatedCallerGetsIdentityWarning) {
    auto h = Harness::create();
    AgentContext existing = h->registerAgent("already-here");
    Json::Value args;
    args["name"] = "second identity";
    Json::Value out = h->call("register_agent", args, &existing);
    ASSERT_FALSE(h->isError(out));
    ASSERT_TRUE(out.isMember("identity_warning"));
    EXPECT_EQ(out["identity_warning"]["current_agent_id"].asString(), existing.agent_id);
}
