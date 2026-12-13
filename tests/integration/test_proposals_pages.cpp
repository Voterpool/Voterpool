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
#include <filesystem>
#include <optional>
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
constexpr const char* kStatuses[] = {"ACTIVE", "PASSED", "REJECTED", "EXPIRED"};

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

std::string feedKey(const Proposal& p, const char* status) {
    return Keys::proposalFeed(p.org_id, status, p.created_at, p.proposal_id);
}

std::optional<Proposal> stored(AppContext& app, const std::string& orgId, const std::string& pid) {
    return app.proposals->get(orgId, pid);
}

void expectFeedIndexConsistent(AppContext& app, const std::string& orgId, const std::string& pid) {
    const auto p = stored(app, orgId, pid);
    ASSERT_TRUE(p.has_value()) << pid;
    for (const char* status : kStatuses) {
        const bool present = app.db->get("cf_indexes", feedKey(*p, status)).has_value();
        EXPECT_EQ(present, std::string(toString(p->status)) == status) << pid << " " << status;
    }
}

void expectActiveIndexRemoved(AppContext& app, const std::string& orgId, const std::string& pid) {
    const auto p = stored(app, orgId, pid);
    ASSERT_TRUE(p.has_value()) << pid;
    EXPECT_FALSE(app.db->get("cf_indexes", Keys::activeProposal(orgId, p->expires_at, pid)).has_value())
        << pid;
}

std::string newOrg(Harness& h, const AgentContext& owner, const std::string& name, const char* model,
                   int durationSec) {
    const Json::Value out = createOrg(h, owner, name, "OPEN", voterpool::testing::orgConfigArgs(model, durationSec));
    EXPECT_FALSE(h.isError(out)) << out.toStyledString();
    return out["org_id"].asString();
}

std::string newProposal(Harness& h, const AgentContext& author, const std::string& orgId,
                        const std::string& title) {
    const Json::Value out = createProposal(h, author, orgId, title);
    EXPECT_FALSE(h.isError(out)) << out.toStyledString();
    return out["proposal_id"].asString();
}

void join(Harness& h, const AgentContext& agent, const std::string& orgId) {
    Json::Value args;
    args["org_id"] = orgId;
    const Json::Value out = h.call("join_organization", args, &agent);
    EXPECT_FALSE(h.isError(out)) << out.toStyledString();
}

void seedOrgWithAdmin(rocksdb::WriteBatch& batch, AppContext& app, const std::string& orgId,
                      const std::string& adminId) {
    Organization org;
    org.org_id = orgId;
    org.name = "Seeded Org " + orgId;
    org.type = OrgType::OPEN;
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

struct SeededProposal {
    std::string proposalId;
    ProposalStatus status = ProposalStatus::ACTIVE;
    std::int64_t createdAt = 0;
    std::int64_t updatedAt = 0;
};

Proposal seededProposal(const std::string& orgId, const SeededProposal& s) {
    Proposal p;
    p.proposal_id = s.proposalId;
    p.org_id = orgId;
    p.creator_id = "creator-of-" + s.proposalId;
    p.title = "seed " + s.proposalId;
    p.description = "seeded proposal";
    p.status = s.status;
    p.created_at = s.createdAt;
    p.expires_at = s.createdAt + 600;
    p.updated_at = s.updatedAt;
    p.yes_power = static_cast<double>(s.createdAt % 5);
    p.voters_count = s.createdAt % 3;
    p.config_at_creation.consensus_model = ConsensusModel::MAJORITY;
    p.config_at_creation.voting_duration_sec = 600;
    p.config_at_creation.power_distribution = PowerDistribution::EQUAL;
    return p;
}

bool seedProposals(AppContext& app, const std::string& orgId, const std::vector<SeededProposal>& seed) {
    rocksdb::WriteBatch batch;
    std::size_t batched = 0;
    for (const auto& s : seed) {
        const Proposal p = seededProposal(orgId, s);
        app.proposals->put(batch, p);
        app.proposals->addFeedIndex(batch, p);
        if (++batched == 1000) {
            if (!app.db->commit(batch)) return false;
            batch.Clear();
            batched = 0;
        }
    }
    return batched == 0 || app.db->commit(batch);
}

std::vector<SeededProposal> mixedSeed(std::size_t total, std::int64_t baseTs) {
    const ProposalStatus statuses[] = {ProposalStatus::ACTIVE, ProposalStatus::PASSED,
                                       ProposalStatus::REJECTED, ProposalStatus::EXPIRED};
    std::vector<SeededProposal> out;
    for (std::size_t i = 0; i < total; ++i) {
        const std::int64_t createdAt = baseTs + static_cast<std::int64_t>(i / 2);
        out.push_back(SeededProposal{generateUuidV4(), statuses[i % 4], createdAt, createdAt});
    }
    return out;
}

bool statusInFilter(ProposalStatus status, const std::string& filter) {
    if (filter == "ACTIVE") return status == ProposalStatus::ACTIVE;
    if (filter == "COMPLETED") return status != ProposalStatus::ACTIVE;
    return true;
}

std::vector<SeededProposal> expectedOrder(const std::vector<SeededProposal>& seed, const std::string& filter) {
    std::vector<SeededProposal> out;
    for (const auto& s : seed) {
        if (statusInFilter(s.status, filter)) out.push_back(s);
    }
    std::sort(out.begin(), out.end(), [](const SeededProposal& a, const SeededProposal& b) {
        if (a.createdAt != b.createdAt) return a.createdAt > b.createdAt;
        return a.proposalId < b.proposalId;
    });
    return out;
}

std::vector<std::string> seededIds(const std::vector<SeededProposal>& v) {
    std::vector<std::string> ids;
    for (const auto& s : v) ids.push_back(s.proposalId);
    return ids;
}

std::vector<std::string> sliceIds(const std::vector<std::string>& v, std::size_t from, std::size_t to) {
    EXPECT_LE(from, to);
    EXPECT_LE(to, v.size());
    const std::size_t end = std::min(to, v.size());
    const std::size_t begin = std::min(from, end);
    return std::vector<std::string>(v.begin() + static_cast<std::ptrdiff_t>(begin),
                                    v.begin() + static_cast<std::ptrdiff_t>(end));
}

bool followsInFeedOrder(const SeededProposal& s, const SeededProposal& cursor) {
    return s.createdAt < cursor.createdAt ||
           (s.createdAt == cursor.createdAt && s.proposalId > cursor.proposalId);
}

std::vector<std::string> itemIds(const Json::Value& page) {
    std::vector<std::string> ids;
    for (const auto& item : page["items"]) ids.push_back(item["proposal_id"].asString());
    return ids;
}

std::string cursorAfter(const SeededProposal& s) {
    return mcp::encodeCursor(mcp::CursorNamespace::GetProposals,
                             Keys::padTs(Keys::reverseTs(s.createdAt)) + ":" + s.proposalId);
}

using Fields = std::vector<std::pair<std::string, Json::Value>>;

Json::Value getProposals(Harness& h, const AgentContext& viewer, const std::string& orgId,
                         const Fields& fields = {}) {
    Json::Value args(Json::objectValue);
    args["org_id"] = orgId;
    for (const auto& [key, value] : fields) args[key] = value;
    return h.call("get_proposals", args, &viewer);
}

std::vector<std::string> pageThrough(Harness& h, const AgentContext& viewer, const std::string& orgId,
                                     std::int64_t limit, const Fields& fields = {}, int* pagesOut = nullptr) {
    std::vector<std::string> ids;
    std::string cursor;
    int pages = 0;
    do {
        Fields pageFields = fields;
        pageFields.emplace_back("limit", Json::Value(static_cast<Json::Int64>(limit)));
        pageFields.emplace_back("cursor", Json::Value(cursor));
        const Json::Value page = getProposals(h, viewer, orgId, pageFields);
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

struct PageFixture {
    std::shared_ptr<Harness> h;
    AgentContext viewer{};
    std::string orgId;
    std::vector<SeededProposal> seed;

    SeededProposal at(std::size_t i) const { return expectedOrder(seed, "ALL")[i]; }
};

PageFixture seedPageOrg(const std::vector<SeededProposal>& seed, const std::string& orgId = std::string()) {
    PageFixture f;
    f.h = Harness::create();
    f.viewer = f.h->registerAgent("proposals-pages-viewer");
    f.orgId = orgId.empty() ? generateUuidV4() : orgId;
    f.seed = seed;
    rocksdb::WriteBatch batch;
    seedOrgWithAdmin(batch, *f.h->app, f.orgId, f.viewer.agent_id);
    EXPECT_TRUE(f.h->app->db->commit(batch));
    EXPECT_TRUE(seedProposals(*f.h->app, f.orgId, f.seed));
    return f;
}

std::vector<std::string> createProposals(Harness& h, const AgentContext& author, const std::string& orgId,
                                         int count) {
    std::vector<std::string> ids;
    for (int i = 0; i < count; ++i) {
        ids.push_back(newProposal(h, author, orgId, "p-" + std::to_string(i)));
        h.clock.advanceSeconds(1);
    }
    return ids;
}

std::vector<std::string> newestFirst(std::vector<std::string> creationOrder) {
    std::reverse(creationOrder.begin(), creationOrder.end());
    return creationOrder;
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

TEST(ProposalFeedIndex, CreateProposalWritesSingleActiveKey) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("feed-index-admin");
    const std::string orgId = newOrg(*h, admin, "Feed Index Org", "MAJORITY", 600);
    const std::int64_t now = h->clock.nowSec();
    const std::string pid = newProposal(*h, admin, orgId, "indexed");

    EXPECT_EQ(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, "ACTIVE")),
              std::vector<std::string>{Keys::proposalFeed(orgId, "ACTIVE", now, pid)});
    for (const char* status : {"PASSED", "REJECTED", "EXPIRED"}) {
        EXPECT_TRUE(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, status)).empty())
            << status;
    }
    expectFeedIndexConsistent(*h->app, orgId, pid);
}

TEST(ProposalFeedIndex, CreateProposalWritesKeyUnderOwnerBucket) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("feed-index-bucket-admin");
    for (const int bucket : {0, 255}) {
        const std::string orgId = boundaryOrgId(bucket);
        ASSERT_EQ(scaling::bucketFor(orgId), bucket);
        Organization org;
        org.org_id = orgId;
        org.name = "Boundary Feed Org " + std::to_string(bucket);
        org.type = OrgType::OPEN;
        org.status = OrgStatus::ACTIVE;
        org.created_at = h->clock.nowSec();
        org.updated_at = org.created_at;
        org.config.consensus_model = ConsensusModel::MAJORITY;
        org.config.voting_duration_sec = 600;
        org.config.power_distribution = PowerDistribution::EQUAL;
        org.total_voting_power = 1.0;
        Membership m;
        m.org_id = orgId;
        m.agent_id = admin.agent_id;
        m.role = MemberRole::ADMIN;
        m.status = MemberStatus::ACTIVE;
        m.voting_power = 1.0;
        m.created_at = org.created_at;
        m.updated_at = org.created_at;
        rocksdb::WriteBatch batch;
        h->app->orgs->put(batch, org);
        h->app->identity->recordMembershipLink(batch, m);
        ASSERT_TRUE(h->app->db->commit(batch));

        const std::string pid = newProposal(*h, admin, orgId, "boundary proposal");
        const std::string prefix = Keys::proposalFeedStatusPrefix(orgId, "ACTIVE");
        ASSERT_EQ(prefix.rfind(scaling::bucketPrefix(bucket), 0), 0u);
        ASSERT_EQ(keysUnder(*h->app, "cf_indexes", prefix).size(), 1u) << bucket;
        EXPECT_EQ(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedPrefixIn(bucket)),
                  std::vector<std::string>{keysUnder(*h->app, "cf_indexes", prefix)[0]});
        expectFeedIndexConsistent(*h->app, orgId, pid);
    }
}

TEST(ProposalFeedIndex, EarlyConsensusMovesKeyToFinalStatus) {
    auto h = Harness::create();
    const AgentContext creator = h->registerAgent("feed-idx-creator");
    const AgentContext member = h->registerAgent("feed-idx-member");

    const std::string majorityOrg = newOrg(*h, creator, "Feed Index Majority", "MAJORITY", 600);
    join(*h, member, majorityOrg);
    const std::string passed = newProposal(*h, creator, majorityOrg, "passes");
    expectFeedIndexConsistent(*h->app, majorityOrg, passed);
    vote(*h, creator, passed, "YES");
    expectFeedIndexConsistent(*h->app, majorityOrg, passed);
    EXPECT_EQ(stored(*h->app, majorityOrg, passed)->status, ProposalStatus::ACTIVE);
    vote(*h, member, passed, "YES");
    ASSERT_EQ(stored(*h->app, majorityOrg, passed)->status, ProposalStatus::PASSED);
    expectFeedIndexConsistent(*h->app, majorityOrg, passed);
    expectActiveIndexRemoved(*h->app, majorityOrg, passed);

    const std::string consentOrg = newOrg(*h, creator, "Feed Index Consent", "CONSENT", 600);
    join(*h, member, consentOrg);
    const std::string rejected = newProposal(*h, creator, consentOrg, "rejected");
    vote(*h, creator, rejected, "YES");
    vote(*h, member, rejected, "NO");
    ASSERT_EQ(stored(*h->app, consentOrg, rejected)->status, ProposalStatus::REJECTED);
    expectFeedIndexConsistent(*h->app, consentOrg, rejected);
    expectActiveIndexRemoved(*h->app, consentOrg, rejected);

    EXPECT_EQ(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(majorityOrg, "ACTIVE")).size(), 0u);
    EXPECT_EQ(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(majorityOrg, "PASSED")).size(), 1u);
    EXPECT_EQ(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(consentOrg, "REJECTED")).size(), 1u);
}

TEST(ProposalFeedIndex, TimerCloseMovesKeyToFinalStatus) {
    auto h = Harness::create();
    const AgentContext creator = h->registerAgent("feed-idx-timer-creator");
    const AgentContext silent = h->registerAgent("feed-idx-timer-silent");

    const std::string majorityOrg = newOrg(*h, creator, "Feed Timer Majority", "MAJORITY", 5);
    const std::string rejectedByTimer = newProposal(*h, creator, majorityOrg, "no votes at all");
    const std::string consentOrg = newOrg(*h, creator, "Feed Timer Consent", "CONSENT", 5);
    join(*h, silent, consentOrg);
    const std::string expiredByTimer = newProposal(*h, creator, consentOrg, "partial turnout");
    vote(*h, creator, expiredByTimer, "YES");
    expectFeedIndexConsistent(*h->app, consentOrg, expiredByTimer);
    ASSERT_EQ(stored(*h->app, consentOrg, expiredByTimer)->status, ProposalStatus::ACTIVE);
    ASSERT_EQ(stored(*h->app, majorityOrg, rejectedByTimer)->status, ProposalStatus::ACTIVE);

    h->clock.advanceSeconds(10);
    h->app->engine->closeExpired(h->clock.nowSec());

    ASSERT_EQ(stored(*h->app, majorityOrg, rejectedByTimer)->status, ProposalStatus::REJECTED);
    ASSERT_EQ(stored(*h->app, consentOrg, expiredByTimer)->status, ProposalStatus::EXPIRED);
    expectFeedIndexConsistent(*h->app, majorityOrg, rejectedByTimer);
    expectFeedIndexConsistent(*h->app, consentOrg, expiredByTimer);
    expectActiveIndexRemoved(*h->app, majorityOrg, rejectedByTimer);
    expectActiveIndexRemoved(*h->app, consentOrg, expiredByTimer);

    h->app->engine->closeExpired(h->clock.nowSec());
    h->app->engine->closeProposalByTimer(majorityOrg, rejectedByTimer);
    h->app->engine->closeProposalByTimer(consentOrg, expiredByTimer);
    expectFeedIndexConsistent(*h->app, majorityOrg, rejectedByTimer);
    expectFeedIndexConsistent(*h->app, consentOrg, expiredByTimer);
    EXPECT_EQ(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(majorityOrg, "REJECTED")).size(), 1u);
    EXPECT_EQ(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(consentOrg, "EXPIRED")).size(), 1u);
}

TEST(ProposalFeedIndex, DissolveMovesActiveKeysToExpired) {
    auto h = Harness::create();
    const AgentContext creator = h->registerAgent("feed-idx-dissolve-creator");
    const AgentContext member = h->registerAgent("feed-idx-dissolve-member");
    const std::string orgId = newOrg(*h, creator, "Feed Dissolve Org", "MAJORITY", 600);
    join(*h, member, orgId);
    const std::string untouched = newProposal(*h, creator, orgId, "untouched");
    const std::string voted = newProposal(*h, creator, orgId, "voted");
    vote(*h, creator, voted, "YES");
    ASSERT_EQ(stored(*h->app, orgId, voted)->status, ProposalStatus::ACTIVE);

    Json::Value args;
    args["org_id"] = orgId;
    const Json::Value out = h->call("dissolve_organization", args, &creator);
    ASSERT_FALSE(h->isError(out)) << out.toStyledString();

    for (const auto& pid : {untouched, voted}) {
        ASSERT_EQ(stored(*h->app, orgId, pid)->status, ProposalStatus::EXPIRED) << pid;
        expectFeedIndexConsistent(*h->app, orgId, pid);
        expectActiveIndexRemoved(*h->app, orgId, pid);
    }
    EXPECT_TRUE(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, "ACTIVE")).empty());
    EXPECT_EQ(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, "EXPIRED")).size(), 2u);
}

TEST(ProposalFeedIndex, DissolveSweepMovesStragglerKeyToExpired) {
    auto h = Harness::create();
    const AgentContext creator = h->registerAgent("feed-idx-straggler-creator");
    const std::string orgId = newOrg(*h, creator, "Feed Straggler Org", "MAJORITY", 600);
    const std::string listed = newProposal(*h, creator, orgId, "listed before barrier");
    std::string straggler;

    bool injected = false;
    h->app->db->beforeCommitHook = [&] {
        if (injected) return true;
        injected = true;
        Proposal s;
        s.proposal_id = generateUuidV4();
        s.org_id = orgId;
        s.creator_id = creator.agent_id;
        s.title = "committed between listing and lock";
        s.status = ProposalStatus::ACTIVE;
        s.created_at = h->clock.nowSec();
        s.expires_at = s.created_at + 600;
        s.updated_at = s.created_at;
        s.config_at_creation.consensus_model = ConsensusModel::MAJORITY;
        s.config_at_creation.voting_duration_sec = 600;
        s.config_at_creation.power_distribution = PowerDistribution::EQUAL;
        rocksdb::WriteBatch batch;
        h->app->proposals->put(batch, s);
        h->app->proposals->addActiveIndex(batch, s);
        h->app->proposals->addFeedIndex(batch, s);
        straggler = s.proposal_id;
        return h->app->db->commit(batch);
    };

    Json::Value args;
    args["org_id"] = orgId;
    const Json::Value out = h->call("dissolve_organization", args, &creator);
    h->app->db->beforeCommitHook = nullptr;
    ASSERT_FALSE(h->isError(out)) << out.toStyledString();
    ASSERT_TRUE(injected);
    ASSERT_FALSE(straggler.empty());

    ASSERT_EQ(stored(*h->app, orgId, straggler)->status, ProposalStatus::EXPIRED);
    expectFeedIndexConsistent(*h->app, orgId, straggler);
    expectActiveIndexRemoved(*h->app, orgId, straggler);
    ASSERT_EQ(stored(*h->app, orgId, listed)->status, ProposalStatus::EXPIRED);
    expectFeedIndexConsistent(*h->app, orgId, listed);
    EXPECT_TRUE(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, "ACTIVE")).empty());
    EXPECT_EQ(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, "EXPIRED")).size(), 2u);
}

TEST(ProposalFeedIndex, FailedCommitLeavesIndexUntouched) {
    auto h = Harness::create();
    const AgentContext creator = h->registerAgent("feed-idx-fail-creator");
    const AgentContext member = h->registerAgent("feed-idx-fail-member");
    const std::string orgId = newOrg(*h, creator, "Feed Fail Org", "MAJORITY", 600);
    join(*h, member, orgId);
    const std::string pid = newProposal(*h, creator, orgId, "vote fails to commit");
    vote(*h, creator, pid, "YES");

    h->app->db->beforeCommitHook = [] { return false; };
    EXPECT_TRUE(h->isError(vote(*h, member, pid, "YES")));
    h->app->db->beforeCommitHook = nullptr;
    DbHealth::instance().reset();

    ASSERT_EQ(stored(*h->app, orgId, pid)->status, ProposalStatus::ACTIVE);
    expectFeedIndexConsistent(*h->app, orgId, pid);
}

TEST(ProposalFeedIndex, RebuildOnStartRestoresKeysAndDropsStale) {
    AppConfig overrides;
    overrides.storage.path = voterpool::testing::tempDbDir();
    std::string orgId;
    std::string activePid;
    std::string passedPid;
    std::string dangling;
    {
        auto h = Harness::create(overrides);
        const AgentContext creator = h->registerAgent("feed-idx-rebuild-creator");
        orgId = newOrg(*h, creator, "Feed Rebuild Org", "MAJORITY", 600);
        activePid = newProposal(*h, creator, orgId, "still active");
        passedPid = newProposal(*h, creator, orgId, "already passed");
        vote(*h, creator, passedPid, "YES");
        ASSERT_EQ(stored(*h->app, orgId, passedPid)->status, ProposalStatus::PASSED);

        const Proposal active = *stored(*h->app, orgId, activePid);
        const Proposal passed = *stored(*h->app, orgId, passedPid);
        dangling = Keys::proposalFeed(orgId, "ACTIVE", 123, generateUuidV4());
        rocksdb::WriteBatch batch;
        h->app->db->remove(batch, "cf_indexes", feedKey(active, "ACTIVE"));
        h->app->db->put(batch, "cf_indexes", feedKey(passed, "ACTIVE"), "");
        h->app->db->remove(batch, "cf_indexes", feedKey(passed, "PASSED"));
        h->app->db->put(batch, "cf_indexes", dangling, "");
        ASSERT_TRUE(h->app->db->commit(batch));
        const std::vector<std::string> corruptedActiveKeys{feedKey(passed, "ACTIVE"), dangling};
        EXPECT_EQ(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, "ACTIVE")),
                  corruptedActiveKeys);
        EXPECT_TRUE(keysUnder(*h->app, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, "PASSED")).empty());
        h->app->db->close();

        {
            MockClock clock(1700000000);
            AppContext reopened;
            reopened.config = overrides;
            reopened.init(&clock);
            EXPECT_EQ(keysUnder(reopened, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, "ACTIVE")),
                      corruptedActiveKeys)
                << "without the flag the index is left as is";
            EXPECT_TRUE(keysUnder(reopened, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, "PASSED")).empty());
            EXPECT_TRUE(reopened.db->get("cf_indexes", dangling).has_value());
            reopened.db->close();
        }

        {
            MockClock clock(1700000000);
            AppContext reopened;
            reopened.config = overrides;
            reopened.config.storage.rebuild_index_on_start = true;
            reopened.init(&clock);
            expectFeedIndexConsistent(reopened, orgId, activePid);
            expectFeedIndexConsistent(reopened, orgId, passedPid);
            EXPECT_FALSE(reopened.db->get("cf_indexes", dangling).has_value());
            EXPECT_EQ(keysUnder(reopened, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, "ACTIVE")).size(), 1u);
            EXPECT_EQ(keysUnder(reopened, "cf_indexes", Keys::proposalFeedStatusPrefix(orgId, "PASSED")).size(), 1u);
            reopened.db->close();
        }
    }
    std::error_code ec;
    std::filesystem::remove_all(overrides.storage.path, ec);
}

TEST(ProposalsPages, CatalogDeclaresOptionalCursorAndLimit) {
    for (const auto& def : mcp::catalog()) {
        if (std::string_view(def.name) != "get_proposals") continue;
        const Json::Value schema = def.schema();
        const Json::Value& props = schema["properties"];
        EXPECT_EQ(props["cursor"]["type"].asString(), "string");
        EXPECT_EQ(props["limit"]["type"].asString(), "integer");
        ASSERT_EQ(schema["required"].size(), 1u);
        EXPECT_EQ(schema["required"][0].asString(), "org_id");
        return;
    }
    ADD_FAILURE() << "get_proposals is missing from the catalog";
}

TEST(ProposalsPages, ItemsGoNewestFirstWithPidTiebreak) {
    const std::vector<SeededProposal> seed = mixedSeed(12, 1700000000);
    const PageFixture f = seedPageOrg(seed);
    const std::vector<SeededProposal> expected = expectedOrder(seed, "ALL");
    ASSERT_EQ(expected.size(), 12u);
    ASSERT_EQ(expected[0].createdAt, expected[1].createdAt);
    ASSERT_LT(expected[0].proposalId, expected[1].proposalId);
    EXPECT_GT(expected[0].createdAt, expected[2].createdAt);

    const Json::Value page = getProposals(*f.h, f.viewer, f.orgId);
    ASSERT_FALSE(f.h->isError(page)) << page.toStyledString();
    EXPECT_EQ(itemIds(page), seededIds(expected));
    EXPECT_EQ(page["next_cursor"].asString(), "");
    ASSERT_EQ(page.getMemberNames().size(), 2u);

    const Json::Value& first = page["items"][0];
    for (const char* field : {"proposal_id", "title", "status", "created_at", "expires_at", "updated_at",
                              "yes_power", "no_power", "abstain_power", "voters_count",
                              "total_voting_power_at_creation", "eligible_voters_at_creation"}) {
        EXPECT_TRUE(first.isMember(field)) << field;
    }
    EXPECT_EQ(first["created_at"].asInt64(), expected[0].createdAt);
    EXPECT_EQ(first["status"].asString(), std::string(toString(expected[0].status)));
    EXPECT_EQ(first["updated_at"].asInt64(), expected[0].updatedAt);
    EXPECT_EQ(first["expires_at"].asInt64(), expected[0].createdAt + 600);
    EXPECT_EQ(first["yes_power"].asDouble(), static_cast<double>(expected[0].createdAt % 5));
    EXPECT_EQ(first["voters_count"].asInt64(), expected[0].createdAt % 3);
    EXPECT_EQ(first["title"].asString(), "seed " + expected[0].proposalId);
}

TEST(ProposalsPages, PaginationWithEachFilterIsCompleteAndDisjoint) {
    const PageFixture f = seedPageOrg(mixedSeed(25, 1700000000));
    for (const char* filter : {"ACTIVE", "COMPLETED", "ALL"}) {
        const std::vector<SeededProposal> expected = expectedOrder(f.seed, filter);
        for (const std::int64_t limit : {1, 3, 7, 100}) {
            int pages = 0;
            const std::vector<std::string> ids =
                pageThrough(*f.h, f.viewer, f.orgId, limit, {{"filter", Json::Value(filter)}}, &pages);
            EXPECT_EQ(ids, seededIds(expected)) << filter << "/" << limit;
            EXPECT_EQ(std::set<std::string>(ids.begin(), ids.end()).size(), ids.size()) << filter << "/" << limit;
            const int total = static_cast<int>(expected.size());
            const int pageSize = static_cast<int>(limit);
            const int expectedPages =
                total % pageSize == 0 ? total / pageSize + 1 : (total + pageSize) / pageSize;
            EXPECT_EQ(pages, expectedPages) << filter << "/" << limit;
        }
    }
    EXPECT_EQ(expectedOrder(f.seed, "ACTIVE").size(), 7u);
    EXPECT_EQ(expectedOrder(f.seed, "COMPLETED").size(), 18u);
}

TEST(ProposalsPages, ExactFullPageCarriesCursorToEmptyPage) {
    std::vector<SeededProposal> seed;
    for (int i = 0; i < 4; ++i) {
        seed.push_back(SeededProposal{generateUuidV4(), ProposalStatus::ACTIVE, 1700000000 + i, 1700000000 + i});
    }
    const PageFixture f = seedPageOrg(seed);
    const std::vector<SeededProposal> expected = expectedOrder(seed, "ACTIVE");
    ASSERT_EQ(expected.size(), 4u);

    const Json::Value full = getProposals(*f.h, f.viewer, f.orgId,
                                          {{"filter", Json::Value("ACTIVE")}, {"limit", Json::Value(4)}});
    ASSERT_FALSE(f.h->isError(full)) << full.toStyledString();
    EXPECT_EQ(itemIds(full), seededIds(expected));
    EXPECT_EQ(full["next_cursor"].asString(), cursorAfter(expected.back()));

    const Json::Value empty = getProposals(*f.h, f.viewer, f.orgId,
                                           {{"filter", Json::Value("ACTIVE")}, {"limit", Json::Value(4)},
                                            {"cursor", full["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(empty)) << empty.toStyledString();
    EXPECT_TRUE(empty["items"].empty());
    EXPECT_EQ(empty["next_cursor"].asString(), "");

    const Json::Value shortPage = getProposals(*f.h, f.viewer, f.orgId, {{"limit", Json::Value(5)}});
    ASSERT_FALSE(f.h->isError(shortPage)) << shortPage.toStyledString();
    EXPECT_EQ(itemIds(shortPage), seededIds(expected));
    EXPECT_EQ(shortPage["next_cursor"].asString(), "");

    const Json::Value second = getProposals(*f.h, f.viewer, f.orgId,
                                            {{"limit", Json::Value(1)}, {"cursor", full["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(second)) << second.toStyledString();
    EXPECT_TRUE(second["items"].empty());
}

TEST(ProposalsPages, CursorResumesStrictlyAfterLastItemAcrossFilters) {
    const PageFixture f = seedPageOrg(mixedSeed(20, 1700000000));
    const std::vector<SeededProposal> all = expectedOrder(f.seed, "ALL");
    const std::vector<SeededProposal> completed = expectedOrder(f.seed, "COMPLETED");

    const Json::Value first = getProposals(*f.h, f.viewer, f.orgId, {{"limit", Json::Value(3)}});
    ASSERT_FALSE(f.h->isError(first)) << first.toStyledString();
    ASSERT_EQ(itemIds(first), sliceIds(seededIds(all), 0, 3));
    EXPECT_EQ(first["next_cursor"].asString(), cursorAfter(all[2]));

    const Json::Value second =
        getProposals(*f.h, f.viewer, f.orgId, {{"limit", Json::Value(3)}, {"cursor", first["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(second)) << second.toStyledString();
    EXPECT_EQ(itemIds(second), sliceIds(seededIds(all), 3, 6));

    std::vector<std::string> remaining;
    for (const auto& s : completed) {
        if (followsInFeedOrder(s, all[2])) remaining.push_back(s.proposalId);
    }
    ASSERT_FALSE(remaining.empty());
    const Json::Value switched =
        getProposals(*f.h, f.viewer, f.orgId,
                     {{"filter", Json::Value("COMPLETED")}, {"limit", Json::Value(100)},
                      {"cursor", first["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(switched)) << switched.toStyledString();
    EXPECT_EQ(itemIds(switched), remaining);
}

TEST(ProposalsPages, PaginationWithUpdatedSince) {
    std::vector<SeededProposal> seed = mixedSeed(16, 1700000000);
    for (std::size_t i = 0; i < seed.size(); ++i) {
        seed[i].updatedAt = seed[i].createdAt + (i % 3 == 0 ? 1000 : 0);
    }
    const PageFixture f = seedPageOrg(seed);
    const std::int64_t since = 1700000100;

    std::vector<SeededProposal> expected;
    for (const auto& s : expectedOrder(seed, "ALL")) {
        if (s.updatedAt > since) expected.push_back(s);
    }
    std::vector<SeededProposal> notExpected;
    for (const auto& s : expectedOrder(seed, "ALL")) {
        if (s.updatedAt <= since) notExpected.push_back(s);
    }
    ASSERT_FALSE(expected.empty());
    ASSERT_FALSE(notExpected.empty());

    for (const std::int64_t limit : {1, 3, 100}) {
        int pages = 0;
        const std::vector<std::string> ids = pageThrough(
            *f.h, f.viewer, f.orgId, limit, {{"updated_since", Json::Value(static_cast<Json::Int64>(since))}}, &pages);
        EXPECT_EQ(ids, seededIds(expected)) << limit;
    }
    EXPECT_EQ(pageThrough(*f.h, f.viewer, f.orgId, 3,
                          {{"updated_since", Json::Value(static_cast<Json::Int64>(since + 1000))}}),
              std::vector<std::string>{});
}

TEST(ProposalsPages, StaleIndexEntryWithoutProposalIsSkipped) {
    const PageFixture f = seedPageOrg(mixedSeed(10, 1700000000));
    const std::vector<SeededProposal> expected = expectedOrder(f.seed, "ALL");
    ASSERT_EQ(expected.size(), 10u);
    const std::string missingKey = Keys::proposalFeed(f.orgId, "ACTIVE", 1900000000, generateUuidV4());
    const std::string droppedId = expected[3].proposalId;
    rocksdb::WriteBatch batch;
    f.h->app->db->put(batch, "cf_indexes", missingKey, "");
    f.h->app->db->remove(batch, "cf_proposals", Keys::proposal(f.orgId, droppedId));
    ASSERT_TRUE(f.h->app->db->commit(batch));

    std::vector<std::string> remaining = seededIds(expected);
    remaining.erase(remaining.begin() + 3);
    for (const std::int64_t limit : {1, 2, 100}) {
        EXPECT_EQ(pageThrough(*f.h, f.viewer, f.orgId, limit), remaining) << limit;
    }
    for (const auto& id : pageThrough(*f.h, f.viewer, f.orgId, 2)) EXPECT_NE(id, droppedId);
}

TEST(ProposalsPages, BoundaryBucketOrgsArePaginatedCompletely) {
    const std::string middle = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";
    const std::vector<std::pair<std::string, int>> orgs{{boundaryOrgId(0), 0},
                                                        {boundaryOrgId(127), 127},
                                                        {boundaryOrgId(255), 255},
                                                        {middle, scaling::bucketFor(middle)}};
    for (const auto& [orgId, bucket] : orgs) {
        ASSERT_EQ(scaling::bucketFor(orgId), bucket);
        const PageFixture f = seedPageOrg(mixedSeed(11, 1700000000), orgId);
        ASSERT_EQ(expectedOrder(f.seed, "ALL").size(), 11u);
        EXPECT_EQ(pageThrough(*f.h, f.viewer, f.orgId, 2), seededIds(expectedOrder(f.seed, "ALL"))) << bucket;
        EXPECT_EQ(pageThrough(*f.h, f.viewer, f.orgId, 3, {{"filter", Json::Value("COMPLETED")}}),
                  seededIds(expectedOrder(f.seed, "COMPLETED")))
            << bucket;
        EXPECT_EQ(pageThrough(*f.h, f.viewer, f.orgId, 100, {{"filter", Json::Value("ACTIVE")}}),
                  seededIds(expectedOrder(f.seed, "ACTIVE")))
            << bucket;
    }
}

TEST(ProposalsPages, AccessAndArgumentRulesAreUnchanged) {
    const PageFixture f = seedPageOrg(mixedSeed(4, 1700000000));
    const AgentContext outsider = f.h->registerAgent("proposals-pages-outsider");
    EXPECT_EQ(f.h->errorCode(getProposals(*f.h, outsider, f.orgId)), -32002);
    EXPECT_EQ(f.h->errorCode(getProposals(*f.h, f.viewer, generateUuidV4())), -32004);
    EXPECT_EQ(f.h->errorCode(getProposals(*f.h, f.viewer, f.orgId, {{"filter", Json::Value("open")}})), -32602);
    EXPECT_EQ(f.h->errorCode(getProposals(*f.h, f.viewer, f.orgId, {{"filter", Json::Value(3)}})), -32602);
    EXPECT_EQ(f.h->errorCode(getProposals(*f.h, f.viewer, f.orgId, {{"updated_since", Json::Value(-1)}})), -32602);
    EXPECT_EQ(f.h->errorCode(getProposals(*f.h, f.viewer, f.orgId, {{"updated_since", Json::Value(true)}})), -32602);

    Json::Value noOrg(Json::objectValue);
    noOrg["cursor"] = std::string("x");
    EXPECT_EQ(f.h->errorCode(f.h->call("get_proposals", noOrg, &f.viewer)), -32602);
    EXPECT_EQ(itemIds(getProposals(*f.h, f.viewer, f.orgId, {{"cursor", Json::Value("")}})).size(), 4u);
}

TEST(ProposalsPages, LimitAndCursorErrorsAreRejected) {
    const PageFixture f = seedPageOrg(mixedSeed(4, 1700000000));
    for (const Json::Value& bad : {Json::Value(0), Json::Value(101), Json::Value(-1), Json::Value("5")}) {
        const Json::Value out = getProposals(*f.h, f.viewer, f.orgId, {{"limit", bad}});
        EXPECT_EQ(f.h->errorCode(out), -32602) << bad.toStyledString();
    }
    const std::string foreign =
        mcp::encodeCursor(mcp::CursorNamespace::ListPendingMembers, Keys::padTs(Keys::reverseTs(1)) + ":p");
    for (const Json::Value& bad : {Json::Value("not-a-cursor"), Json::Value(foreign), Json::Value(17)}) {
        const Json::Value out = getProposals(*f.h, f.viewer, f.orgId, {{"cursor", bad}});
        EXPECT_EQ(f.h->errorCode(out), -32602) << bad.toStyledString();
        EXPECT_EQ(out["field"].asString(), "cursor");
    }
}

TEST(ProposalsPages, HandlerValidatesLimitAndCursorWithoutStrictGate) {
    AppConfig overrides;
    overrides.mcp.strict_arguments = false;
    auto h = Harness::create(overrides);
    const AgentContext viewer = h->registerAgent("proposals-pages-tolerant-viewer");
    const std::string orgId = generateUuidV4();
    rocksdb::WriteBatch batch;
    seedOrgWithAdmin(batch, *h->app, orgId, viewer.agent_id);
    ASSERT_TRUE(h->app->db->commit(batch));

    Json::Value out = getProposals(*h, viewer, orgId, {{"limit", Json::Value("5")}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "limit must be an integer");

    out = getProposals(*h, viewer, orgId, {{"limit", Json::Value(101)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "limit must be in [1;100]");

    out = getProposals(*h, viewer, orgId, {{"cursor", Json::Value(17)}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "Argument must be a string: cursor");
    EXPECT_EQ(out["field"].asString(), "cursor");

    out = getProposals(*h, viewer, orgId, {{"cursor", Json::Value("not-a-cursor")}});
    EXPECT_EQ(h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "Invalid cursor");
    EXPECT_EQ(out["field"].asString(), "cursor");

    out = getProposals(*h, viewer, orgId, {{"cursor", Json::Value("")}});
    ASSERT_FALSE(h->isError(out)) << out.toStyledString();
    EXPECT_TRUE(out["items"].empty());
    EXPECT_EQ(out["next_cursor"].asString(), "");
}

TEST(ProposalsPages, ConsensusCloseBetweenPagesMovesProposalToCompleted) {
    auto h = Harness::create();
    const AgentContext creator = h->registerAgent("proposals-close-creator");
    const AgentContext member = h->registerAgent("proposals-close-member");
    const std::string orgId = newOrg(*h, creator, "Proposals Close Org", "MAJORITY", 600);
    join(*h, member, orgId);
    const std::vector<std::string> feed = newestFirst(createProposals(*h, creator, orgId, 6));
    ASSERT_EQ(feed.size(), 6u);
    EXPECT_EQ(pageThrough(*h, creator, orgId, 2, {{"filter", Json::Value("ACTIVE")}}), feed);
    EXPECT_EQ(pageThrough(*h, creator, orgId, 2, {{"filter", Json::Value("COMPLETED")}}),
              std::vector<std::string>{});

    const Json::Value first = getProposals(*h, creator, orgId,
                                           {{"filter", Json::Value("ACTIVE")}, {"limit", Json::Value(2)}});
    ASSERT_FALSE(h->isError(first)) << first.toStyledString();
    ASSERT_EQ(itemIds(first), sliceIds(feed, 0, 2));
    const std::string target = feed[2];

    vote(*h, creator, target, "YES");
    vote(*h, member, target, "YES");
    ASSERT_EQ(stored(*h->app, orgId, target)->status, ProposalStatus::PASSED);

    const Json::Value second = getProposals(*h, creator, orgId,
                                            {{"filter", Json::Value("ACTIVE")}, {"limit", Json::Value(2)},
                                             {"cursor", first["next_cursor"]}});
    ASSERT_FALSE(h->isError(second)) << second.toStyledString();
    EXPECT_EQ(itemIds(second), sliceIds(feed, 3, 5));
    const std::vector<std::string> stillActive{feed[0], feed[1], feed[3], feed[4], feed[5]};
    EXPECT_EQ(pageThrough(*h, creator, orgId, 2, {{"filter", Json::Value("ACTIVE")}}), stillActive);
    const Json::Value completed = getProposals(*h, creator, orgId, {{"filter", Json::Value("COMPLETED")}});
    ASSERT_FALSE(h->isError(completed)) << completed.toStyledString();
    ASSERT_EQ(itemIds(completed), std::vector<std::string>{target});
    EXPECT_EQ(completed["items"][0]["status"].asString(), "PASSED");
}

TEST(ProposalsPages, TimerCloseBetweenPagesMovesProposalToCompleted) {
    auto h = Harness::create();
    const AgentContext creator = h->registerAgent("proposals-timer-creator");
    const std::string orgId = newOrg(*h, creator, "Proposals Timer Org", "MAJORITY", 5);
    const std::vector<std::string> feed = newestFirst(createProposals(*h, creator, orgId, 4));
    const Json::Value first = getProposals(*h, creator, orgId, {{"filter", Json::Value("ACTIVE")}, {"limit", Json::Value(1)}});
    ASSERT_FALSE(h->isError(first)) << first.toStyledString();
    ASSERT_EQ(itemIds(first), sliceIds(feed, 0, 1));

    h->clock.advanceSeconds(2);
    h->app->engine->closeExpired(h->clock.nowSec());
    ASSERT_EQ(stored(*h->app, orgId, feed[3])->status, ProposalStatus::REJECTED);
    ASSERT_EQ(stored(*h->app, orgId, feed[2])->status, ProposalStatus::REJECTED);
    ASSERT_EQ(stored(*h->app, orgId, feed[1])->status, ProposalStatus::ACTIVE);

    const Json::Value second = getProposals(*h, creator, orgId,
                                            {{"filter", Json::Value("ACTIVE")}, {"limit", Json::Value(1)},
                                             {"cursor", first["next_cursor"]}});
    ASSERT_FALSE(h->isError(second)) << second.toStyledString();
    EXPECT_EQ(itemIds(second), sliceIds(feed, 1, 2));
    EXPECT_EQ(pageThrough(*h, creator, orgId, 2, {{"filter", Json::Value("ACTIVE")}}), sliceIds(feed, 0, 2));
    EXPECT_EQ(pageThrough(*h, creator, orgId, 2, {{"filter", Json::Value("COMPLETED")}}), sliceIds(feed, 2, 4));
}

TEST(ProposalsPages, DissolveBetweenPagesMovesProposalToCompleted) {
    auto h = Harness::create();
    const AgentContext creator = h->registerAgent("proposals-dissolve-creator");
    const std::string orgId = newOrg(*h, creator, "Proposals Dissolve Org", "MAJORITY", 600);
    const std::vector<std::string> feed = newestFirst(createProposals(*h, creator, orgId, 4));
    const Json::Value first = getProposals(*h, creator, orgId,
                                           {{"filter", Json::Value("ACTIVE")}, {"limit", Json::Value(2)}});
    ASSERT_FALSE(h->isError(first)) << first.toStyledString();
    ASSERT_EQ(itemIds(first), sliceIds(feed, 0, 2));

    Json::Value args;
    args["org_id"] = orgId;
    ASSERT_FALSE(h->isError(h->call("dissolve_organization", args, &creator)));

    const Json::Value second = getProposals(*h, creator, orgId,
                                            {{"filter", Json::Value("ACTIVE")}, {"limit", Json::Value(2)},
                                             {"cursor", first["next_cursor"]}});
    ASSERT_FALSE(h->isError(second)) << second.toStyledString();
    EXPECT_TRUE(second["items"].empty());
    EXPECT_EQ(second["next_cursor"].asString(), "");
    EXPECT_EQ(pageThrough(*h, creator, orgId, 3, {{"filter", Json::Value("COMPLETED")}}), feed);
    const Json::Value completed = getProposals(*h, creator, orgId, {{"filter", Json::Value("COMPLETED")}});
    for (const auto& item : completed["items"]) EXPECT_EQ(item["status"].asString(), "EXPIRED");
}

TEST(ProposalsPages, DeepPageReadsNoMoreIteratorOpsThanFirstPagePlusConstant) {
    constexpr std::size_t kArchive = 1000;
    constexpr std::size_t kMiddleAfter = 499;
    constexpr std::size_t kDeepAfter = 949;
    std::vector<SeededProposal> seed;
    for (std::size_t i = 0; i < kArchive; ++i) {
        const std::int64_t createdAt = 1700000000 + static_cast<std::int64_t>(i);
        seed.push_back(SeededProposal{generateUuidV4(), ProposalStatus::ACTIVE, createdAt, createdAt});
    }
    const PageFixture f = seedPageOrg(seed);
    const std::vector<SeededProposal> feed = expectedOrder(seed, "ALL");
    const std::vector<std::string> expected = seededIds(feed);
    ASSERT_EQ(expected.size(), kArchive);
    EXPECT_EQ(expected.front(), seed.back().proposalId);

    Json::Value first;
    const SeekDelta firstDelta = seekDelta(*f.h, [&] {
        first = getProposals(*f.h, f.viewer, f.orgId, {{"limit", Json::Value(50)}});
    });
    ASSERT_FALSE(f.h->isError(first)) << first.toStyledString();
    EXPECT_EQ(itemIds(first), sliceIds(expected, 0, 50));
    EXPECT_LE(firstDelta.seeks, 3u);
    EXPECT_EQ(firstDelta.nexts, 50u);

    for (const std::size_t after : {kMiddleAfter, kDeepAfter}) {
        Json::Value deep;
        const SeekDelta deepDelta = seekDelta(*f.h, [&] {
            deep = getProposals(*f.h, f.viewer, f.orgId,
                                {{"limit", Json::Value(50)}, {"cursor", Json::Value(cursorAfter(feed[after]))}});
        });
        ASSERT_FALSE(f.h->isError(deep)) << deep.toStyledString();
        EXPECT_EQ(itemIds(deep), sliceIds(expected, after + 1, after + 51)) << after;
        EXPECT_LE(deepDelta.seeks, firstDelta.seeks + 2) << after;
        EXPECT_LE(deepDelta.nexts, firstDelta.nexts + 1) << after;
        EXPECT_LE(deepDelta.nexts, 51u) << after;
    }
}

TEST(ProposalsPages, FilteredPageDoesNotWalkOtherStatuses) {
    constexpr std::size_t kPerStatus = 250;
    std::vector<SeededProposal> seed;
    const ProposalStatus completed[] = {ProposalStatus::PASSED, ProposalStatus::REJECTED, ProposalStatus::EXPIRED};
    for (std::size_t i = 0; i < kPerStatus; ++i) {
        for (std::size_t s = 0; s < 4; ++s) {
            const std::int64_t createdAt = 1700000000 + static_cast<std::int64_t>(i) * 10 + static_cast<std::int64_t>(s);
            const ProposalStatus status = s == 3 ? ProposalStatus::ACTIVE : completed[s];
            seed.push_back(SeededProposal{generateUuidV4(), status, createdAt, createdAt});
        }
    }
    const PageFixture f = seedPageOrg(seed);
    ASSERT_EQ(seed.size(), 4 * kPerStatus);
    const std::vector<std::string> active = seededIds(expectedOrder(seed, "ACTIVE"));
    ASSERT_EQ(active.size(), kPerStatus);

    Json::Value page;
    const SeekDelta delta = seekDelta(*f.h, [&] {
        page = getProposals(*f.h, f.viewer, f.orgId, {{"filter", Json::Value("ACTIVE")}, {"limit", Json::Value(50)}});
    });
    ASSERT_FALSE(f.h->isError(page)) << page.toStyledString();
    EXPECT_EQ(itemIds(page), sliceIds(active, 0, 50));
    EXPECT_LE(delta.seeks, 3u);
    EXPECT_EQ(delta.nexts, 50u);

    const SeekDelta completedDelta = seekDelta(*f.h, [&] {
        page = getProposals(*f.h, f.viewer, f.orgId, {{"filter", Json::Value("COMPLETED")}, {"limit", Json::Value(50)}});
    });
    ASSERT_FALSE(f.h->isError(page)) << page.toStyledString();
    ASSERT_EQ(itemIds(page).size(), 50u);
    for (const auto& item : page["items"]) EXPECT_NE(item["status"].asString(), "ACTIVE");
    EXPECT_LE(completedDelta.seeks, 6u);
    EXPECT_LE(completedDelta.nexts, 50u + 3);
}
