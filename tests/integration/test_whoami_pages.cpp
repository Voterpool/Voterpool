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

struct WhoamiFixture {
    std::shared_ptr<Harness> h;
    AgentContext self{};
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

std::vector<LinkedOrg> mixedLinks() {
    std::vector<LinkedOrg> orgs;
    const auto add = [&](const std::string& orgId, MemberStatus status, MemberRole role, double power) {
        orgs.push_back(LinkedOrg{orgId, "whoami org " + std::to_string(orgs.size()), status, role, power});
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

bool seedLinks(AppContext& app, const std::string& agentId, const std::vector<LinkedOrg>& orgs) {
    rocksdb::WriteBatch batch;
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
    }
    return app.db->commit(batch);
}

WhoamiFixture seedAgent(const std::vector<LinkedOrg>& orgs) {
    WhoamiFixture f;
    f.h = Harness::create();
    f.agentName = "whoami-pages-agent";
    f.self = f.h->registerAgent(f.agentName);
    f.orgs = orgs;
    EXPECT_TRUE(seedLinks(*f.h->app, f.self.agent_id, f.orgs));
    return f;
}

Json::Value whoami(Harness& h, const AgentContext& self,
                   std::vector<std::pair<std::string, Json::Value>> fields = {}) {
    Json::Value args(Json::objectValue);
    for (auto& [key, value] : fields) args[key] = value;
    return h.call("whoami", args, &self);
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

std::vector<std::string> fullIds(AppContext& app, const std::string& agentId, MemberStatus status) {
    std::vector<std::string> ids;
    for (const auto& m : app.identity->listOrgsOfAgent(agentId)) {
        if (m.status == status) ids.push_back(m.org_id);
    }
    return ids;
}

struct Traversal {
    std::vector<std::string> ids;
    int pages = 0;
};

Traversal walkMemberships(Harness& h, const AgentContext& self, std::int64_t limit) {
    Traversal out;
    std::string cursor;
    do {
        const Json::Value page = whoami(h, self, {{"memberships_limit", static_cast<Json::Int64>(limit)},
                                                  {"memberships_cursor", Json::Value(cursor)}});
        EXPECT_FALSE(h.isError(page)) << page.toStyledString();
        for (const auto& id : itemOrgIds(page["memberships"])) out.ids.push_back(id);
        cursor = page["memberships"]["next_cursor"].asString();
        ++out.pages;
    } while (!cursor.empty() && out.pages < 100);
    return out;
}

Traversal walkPending(Harness& h, const AgentContext& self, std::int64_t limit) {
    Traversal out;
    std::string cursor;
    do {
        const Json::Value page = whoami(h, self, {{"pending_limit", static_cast<Json::Int64>(limit)},
                                                  {"pending_cursor", Json::Value(cursor)}});
        EXPECT_FALSE(h.isError(page)) << page.toStyledString();
        for (const auto& id : stringIds(page["pending"])) out.ids.push_back(id);
        cursor = page["pending"]["next_cursor"].asString();
        ++out.pages;
    } while (!cursor.empty() && out.pages < 100);
    return out;
}

std::vector<std::string> slice(const std::vector<std::string>& v, std::size_t from, std::size_t to) {
    EXPECT_LE(from, to);
    EXPECT_LE(to, v.size());
    return std::vector<std::string>(v.begin() + static_cast<std::ptrdiff_t>(from),
                                    v.begin() + static_cast<std::ptrdiff_t>(to));
}

}  // namespace

TEST(WhoamiPages, CatalogDeclaresOptionalListArguments) {
    bool found = false;
    for (const auto& def : mcp::catalog()) {
        if (std::string_view(def.name) != "whoami") continue;
        found = true;
        const Json::Value schema = def.schema();
        const Json::Value& props = schema["properties"];
        EXPECT_EQ(props["memberships_cursor"]["type"].asString(), "string");
        EXPECT_EQ(props["memberships_limit"]["type"].asString(), "integer");
        EXPECT_EQ(props["pending_cursor"]["type"].asString(), "string");
        EXPECT_EQ(props["pending_limit"]["type"].asString(), "integer");
        EXPECT_EQ(props.getMemberNames().size(), 4u);
        ASSERT_TRUE(schema["required"].empty() || schema["required"].isNull());
    }
    EXPECT_TRUE(found);
}

TEST(WhoamiPages, MembershipsTraversalMatchesFullListAcrossBuckets) {
    const WhoamiFixture f = seedAgent(mixedLinks());
    ASSERT_EQ(scaling::bucketFor(boundaryOrgId(0)), 0);
    ASSERT_EQ(scaling::bucketFor(boundaryOrgId(127)), 127);
    ASSERT_EQ(scaling::bucketFor(boundaryOrgId(255)), 255);
    const std::vector<std::string> expected = fullIds(*f.h->app, f.self.agent_id, MemberStatus::ACTIVE);
    ASSERT_EQ(expected.size(), 10u);
    ASSERT_TRUE(std::is_sorted(expected.begin(), expected.end()));

    const Traversal paged = walkMemberships(*f.h, f.self, 4);
    EXPECT_EQ(paged.ids, expected);
    EXPECT_EQ(paged.pages, 3);

    const Traversal single = walkMemberships(*f.h, f.self, 100);
    EXPECT_EQ(single.ids, expected);
    EXPECT_EQ(single.pages, 1);

    const Traversal unit = walkMemberships(*f.h, f.self, 1);
    EXPECT_EQ(unit.ids, expected);
    EXPECT_EQ(unit.pages, 11);

    const Json::Value exact = whoami(*f.h, f.self, {{"memberships_limit", Json::Value(10)}});
    ASSERT_FALSE(f.h->isError(exact)) << exact.toStyledString();
    EXPECT_EQ(itemOrgIds(exact["memberships"]), expected);
    EXPECT_EQ(exact["memberships"]["next_cursor"].asString(),
              mcp::encodeCursor(mcp::CursorNamespace::WhoamiMemberships, expected.back()));

    const Json::Value beyond = whoami(*f.h, f.self,
                                      {{"memberships_limit", Json::Value(10)},
                                       {"memberships_cursor", exact["memberships"]["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(beyond)) << beyond.toStyledString();
    EXPECT_TRUE(itemOrgIds(beyond["memberships"]).empty());
    EXPECT_EQ(beyond["memberships"]["next_cursor"].asString(), "");
}

TEST(WhoamiPages, PendingTraversalMatchesFullListAcrossBuckets) {
    const WhoamiFixture f = seedAgent(mixedLinks());
    const std::vector<std::string> expected = fullIds(*f.h->app, f.self.agent_id, MemberStatus::PENDING);
    ASSERT_EQ(expected.size(), 6u);
    ASSERT_TRUE(std::is_sorted(expected.begin(), expected.end()));
    EXPECT_NE(scaling::bucketFor(expected.front()), scaling::bucketFor(expected.back()));

    const Traversal paged = walkPending(*f.h, f.self, 4);
    EXPECT_EQ(paged.ids, expected);
    EXPECT_EQ(paged.pages, 2);

    const Traversal single = walkPending(*f.h, f.self, 100);
    EXPECT_EQ(single.ids, expected);
    EXPECT_EQ(single.pages, 1);

    const Traversal unit = walkPending(*f.h, f.self, 1);
    EXPECT_EQ(unit.ids, expected);
    EXPECT_EQ(unit.pages, 7);

    const Json::Value exact = whoami(*f.h, f.self, {{"pending_limit", Json::Value(6)}});
    ASSERT_FALSE(f.h->isError(exact)) << exact.toStyledString();
    EXPECT_EQ(stringIds(exact["pending"]), expected);
    EXPECT_EQ(exact["pending"]["next_cursor"].asString(),
              mcp::encodeCursor(mcp::CursorNamespace::WhoamiPending, expected.back()));

    const Json::Value beyond =
        whoami(*f.h, f.self, {{"pending_limit", Json::Value(6)},
                              {"pending_cursor", exact["pending"]["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(beyond)) << beyond.toStyledString();
    EXPECT_TRUE(stringIds(beyond["pending"]).empty());
    EXPECT_EQ(beyond["pending"]["next_cursor"].asString(), "");
}

TEST(WhoamiPages, CursorsAdvanceIndependently) {
    const WhoamiFixture f = seedAgent(mixedLinks());
    const std::vector<std::string> active = fullIds(*f.h->app, f.self.agent_id, MemberStatus::ACTIVE);
    const std::vector<std::string> pending = fullIds(*f.h->app, f.self.agent_id, MemberStatus::PENDING);
    ASSERT_EQ(active.size(), 10u);
    ASSERT_EQ(pending.size(), 6u);

    const Json::Value first =
        whoami(*f.h, f.self, {{"memberships_limit", Json::Value(4)}, {"pending_limit", Json::Value(4)}});
    ASSERT_FALSE(f.h->isError(first)) << first.toStyledString();
    EXPECT_EQ(itemOrgIds(first["memberships"]), slice(active, 0, 4));
    EXPECT_EQ(stringIds(first["pending"]), slice(pending, 0, 4));

    const Json::Value membershipsOnly =
        whoami(*f.h, f.self, {{"memberships_limit", Json::Value(4)},
                              {"memberships_cursor", first["memberships"]["next_cursor"]},
                              {"pending_limit", Json::Value(4)}});
    ASSERT_FALSE(f.h->isError(membershipsOnly)) << membershipsOnly.toStyledString();
    EXPECT_EQ(itemOrgIds(membershipsOnly["memberships"]), slice(active, 4, 8));
    EXPECT_EQ(stringIds(membershipsOnly["pending"]), slice(pending, 0, 4));

    const Json::Value pendingOnly =
        whoami(*f.h, f.self, {{"memberships_limit", Json::Value(4)},
                              {"pending_limit", Json::Value(4)},
                              {"pending_cursor", first["pending"]["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(pendingOnly)) << pendingOnly.toStyledString();
    EXPECT_EQ(itemOrgIds(pendingOnly["memberships"]), slice(active, 0, 4));
    EXPECT_EQ(stringIds(pendingOnly["pending"]), slice(pending, 4, 6));
    EXPECT_EQ(pendingOnly["pending"]["next_cursor"].asString(), "");

    const Json::Value both =
        whoami(*f.h, f.self, {{"memberships_limit", Json::Value(4)},
                              {"memberships_cursor", membershipsOnly["memberships"]["next_cursor"]},
                              {"pending_limit", Json::Value(4)},
                              {"pending_cursor", first["pending"]["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(both)) << both.toStyledString();
    EXPECT_EQ(itemOrgIds(both["memberships"]), slice(active, 8, 10));
    EXPECT_EQ(both["memberships"]["next_cursor"].asString(), "");
    EXPECT_EQ(stringIds(both["pending"]), slice(pending, 4, 6));
}

TEST(WhoamiPages, RendersMembershipFieldsAndPendingOrgIds) {
    const WhoamiFixture f = seedAgent(mixedLinks());
    const Json::Value out = whoami(*f.h, f.self);
    ASSERT_FALSE(f.h->isError(out)) << out.toStyledString();
    EXPECT_EQ(out["agent_id"].asString(), f.self.agent_id);
    EXPECT_EQ(out["name"].asString(), f.agentName);
    ASSERT_EQ(out.getMemberNames().size(), 4u);
    ASSERT_EQ(out["memberships"].getMemberNames().size(), 2u);
    ASSERT_EQ(out["pending"].getMemberNames().size(), 2u);

    const Json::Value& items = out["memberships"]["items"];
    ASSERT_EQ(items.size(), 10u);
    for (const auto& item : items) {
        ASSERT_EQ(item.getMemberNames().size(), 4u);
        const std::string orgId = item["org_id"].asString();
        const LinkedOrg& org = f.linked(orgId);
        EXPECT_EQ(org.status, MemberStatus::ACTIVE) << orgId;
        EXPECT_EQ(item["name"].asString(), org.name);
        EXPECT_EQ(item["role"].asString(), std::string(toString(org.role)));
        EXPECT_DOUBLE_EQ(item["voting_power"].asDouble(), org.votingPower);
    }
    EXPECT_EQ(itemOrgIds(out["memberships"]), fullIds(*f.h->app, f.self.agent_id, MemberStatus::ACTIVE));

    const Json::Value& pending = out["pending"]["items"];
    ASSERT_EQ(pending.size(), 6u);
    std::set<std::string> pendingSet;
    for (const auto& orgId : pending) {
        ASSERT_TRUE(orgId.isString());
        pendingSet.insert(orgId.asString());
        EXPECT_EQ(f.linked(orgId.asString()).status, MemberStatus::PENDING);
    }
    EXPECT_EQ(pendingSet.size(), 6u);
    EXPECT_EQ(out["memberships"]["next_cursor"].asString(), "");
    EXPECT_EQ(out["pending"]["next_cursor"].asString(), "");
}

TEST(WhoamiPages, LimitAndCursorErrorsNameTheOffendingField) {
    const WhoamiFixture f = seedAgent(mixedLinks());
    const std::string activeCursor =
        mcp::encodeCursor(mcp::CursorNamespace::WhoamiMemberships, "org");
    const std::string pendingCursor = mcp::encodeCursor(mcp::CursorNamespace::WhoamiPending, "org");

    for (const char* field : {"memberships_limit", "pending_limit"}) {
        for (const Json::Value& bad : {Json::Value(0), Json::Value(101), Json::Value("5")}) {
            const Json::Value out = whoami(*f.h, f.self, {{field, bad}});
            EXPECT_EQ(f.h->errorCode(out), -32602) << field << " " << bad.toStyledString();
        }
    }

    for (const auto& [field, bad] : std::vector<std::pair<std::string, Json::Value>>{
             {"memberships_cursor", Json::Value("not-a-cursor")},
             {"memberships_cursor", Json::Value(pendingCursor)},
             {"pending_cursor", Json::Value("not-a-cursor")},
             {"pending_cursor", Json::Value(activeCursor)},
             {"pending_cursor", Json::Value(17)}}) {
        const Json::Value out = whoami(*f.h, f.self, {{field, bad}});
        EXPECT_EQ(f.h->errorCode(out), -32602) << field << " " << bad.toStyledString();
        EXPECT_EQ(out["field"].asString(), field);
    }
}
