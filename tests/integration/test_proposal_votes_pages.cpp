#include "common/FeedCatalog.h"
#include "common/Harness.h"

#include "core/CryptoUtil.h"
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

std::vector<std::string> voterIds(const std::vector<Vote>& votes) {
    std::vector<std::string> ids;
    for (const auto& v : votes) ids.push_back(v.agent_id);
    return ids;
}

template <class It>
std::vector<Vote> slice(It first, It last) {
    return std::vector<Vote>(first, last);
}

void seedOrgWithAdmin(rocksdb::WriteBatch& batch, AppContext& app, const std::string& orgId,
                      const std::string& adminId) {
    Organization org;
    org.org_id = orgId;
    org.name = "Votes Org " + orgId;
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

void seedMember(rocksdb::WriteBatch& batch, AppContext& app, const std::string& orgId,
                const std::string& agentId, MemberStatus status = MemberStatus::ACTIVE) {
    Membership m;
    m.org_id = orgId;
    m.agent_id = agentId;
    m.role = MemberRole::MEMBER;
    m.status = status;
    m.voting_power = status == MemberStatus::ACTIVE ? 1.0 : 0.0;
    m.created_at = 1700000000;
    m.updated_at = m.created_at;
    app.identity->recordMembershipLink(batch, m);
}

Vote seededVote(const std::string& pid, const std::string& agentId, std::size_t ordinal) {
    Vote v;
    v.proposal_id = pid;
    v.agent_id = agentId;
    v.decision = ordinal % 2 == 0 ? VoteDecision::YES : VoteDecision::NO;
    v.power_at_vote = 1.0 + static_cast<double>(ordinal % 3);
    v.created_at = 1700000100 + static_cast<std::int64_t>(ordinal);
    return v;
}

Proposal seededProposal(const std::string& orgId, const std::string& pid, std::int64_t voters) {
    Proposal p;
    p.proposal_id = pid;
    p.org_id = orgId;
    p.creator_id = "creator-of-" + pid;
    p.title = "seed " + pid;
    p.description = "seeded proposal";
    p.status = ProposalStatus::ACTIVE;
    p.created_at = 1700000000;
    p.expires_at = p.created_at + 600;
    p.updated_at = p.created_at;
    p.voters_count = voters;
    p.config_at_creation.consensus_model = ConsensusModel::MAJORITY;
    p.config_at_creation.voting_duration_sec = 600;
    p.config_at_creation.power_distribution = PowerDistribution::EQUAL;
    return p;
}

void seedProposalWithVotes(rocksdb::WriteBatch& batch, AppContext& app, const std::string& orgId,
                           const std::string& pid, const std::vector<std::string>& voterAgentIds,
                           bool withMemberships) {
    const Proposal p = seededProposal(orgId, pid, static_cast<std::int64_t>(voterAgentIds.size()));
    app.proposals->put(batch, p);
    app.proposals->addFeedIndex(batch, p);
    app.proposals->addLookup(batch, p);
    for (std::size_t i = 0; i < voterAgentIds.size(); ++i) {
        if (withMemberships) seedMember(batch, app, orgId, voterAgentIds[i]);
        app.votes->put(batch, orgId, seededVote(pid, voterAgentIds[i], i));
    }
}

using Fields = std::vector<std::pair<std::string, Json::Value>>;

Json::Value getProposal(Harness& h, const AgentContext& viewer, const std::string& pid,
                        const Fields& fields = {}) {
    Json::Value args(Json::objectValue);
    args["proposal_id"] = pid;
    for (const auto& [key, value] : fields) args[key] = value;
    return h.call("get_proposal", args, &viewer);
}

std::vector<std::string> itemIds(const Json::Value& votesPage) {
    std::vector<std::string> ids;
    for (const auto& item : votesPage["items"]) ids.push_back(item["agent_id"].asString());
    return ids;
}

std::string cursorAfter(const std::string& agentId) {
    return mcp::encodeCursor(mcp::CursorNamespace::GetProposalVotes, agentId);
}

std::vector<std::string> pageThrough(Harness& h, const AgentContext& viewer, const std::string& pid,
                                     std::int64_t limit, int* pagesOut = nullptr) {
    std::vector<std::string> ids;
    std::string cursor;
    int pages = 0;
    do {
        Fields fields;
        fields.emplace_back("votes_limit", Json::Value(static_cast<Json::Int64>(limit)));
        fields.emplace_back("votes_cursor", Json::Value(cursor));
        const Json::Value card = getProposal(h, viewer, pid, fields);
        EXPECT_FALSE(h.isError(card)) << card.toStyledString();
        EXPECT_TRUE(card["votes"].isObject()) << card.toStyledString();
        if (h.isError(card) || !card["votes"].isObject()) break;
        for (const auto& item : card["votes"]["items"]) {
            EXPECT_EQ(item.getMemberNames().size(), 3u);
        }
        const std::vector<std::string> pageIds = itemIds(card["votes"]);
        ids.insert(ids.end(), pageIds.begin(), pageIds.end());
        const std::string next = card["votes"]["next_cursor"].asString();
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

struct VotesFixture {
    std::shared_ptr<Harness> h;
    AgentContext admin;
    std::string orgId;
    std::string pid;
    std::vector<Vote> expectedVotes;

    static VotesFixture create(const std::string& orgId, int voterCount, const char* label,
                                AppConfig overrides = {}) {
        VotesFixture f;
        f.h = Harness::create(overrides);
        f.admin = f.h->registerAgent(std::string(label) + "-admin");
        std::vector<std::string> voters;
        for (int i = 0; i < voterCount; ++i) {
            voters.push_back(f.h->registerAgent(std::string(label) + "-voter-" + std::to_string(i)).agent_id);
        }
        f.orgId = orgId;
        f.pid = generateUuidV4();
        rocksdb::WriteBatch batch;
        seedOrgWithAdmin(batch, *f.h->app, orgId, f.admin.agent_id);
        seedProposalWithVotes(batch, *f.h->app, orgId, f.pid, voters, true);
        EXPECT_TRUE(f.h->app->db->commit(batch));
        f.expectedVotes = f.h->app->votes->listByProposal(orgId, f.pid);
        return f;
    }

    std::vector<std::string> expectedIds() const { return voterIds(expectedVotes); }
};

const std::string kMiddleOrg = "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa";

}  // namespace

TEST(ProposalVotesIndex, PageAfterMatchesSortedSliceOfListByProposal) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("votes-index-admin");
    const std::string orgId = boundaryOrgId(255);
    std::vector<std::string> voters;
    for (int i = 0; i < 11; ++i) {
        voters.push_back(h->registerAgent("votes-index-" + std::to_string(i)).agent_id);
    }
    const std::string pid = generateUuidV4();
    rocksdb::WriteBatch batch;
    seedOrgWithAdmin(batch, *h->app, orgId, admin.agent_id);
    seedProposalWithVotes(batch, *h->app, orgId, pid, voters, true);
    ASSERT_TRUE(h->app->db->commit(batch));

    VoteRepository& votes = *h->app->votes;
    const std::vector<Vote> expected = votes.listByProposal(orgId, pid);
    ASSERT_EQ(expected.size(), 11u);
    ASSERT_TRUE(std::is_sorted(expected.begin(), expected.end(),
                               [](const Vote& a, const Vote& b) { return a.agent_id < b.agent_id; }));
    for (const auto& v : expected) EXPECT_EQ(v.proposal_id, pid);

    const std::vector<Vote> first = votes.listByProposalAfter(orgId, pid, "", 3);
    ASSERT_EQ(first.size(), 3u);
    EXPECT_EQ(voterIds(first), voterIds(slice(expected.begin(), expected.begin() + 3)));
    for (std::size_t i = 0; i < first.size(); ++i) {
        EXPECT_EQ(first[i].decision, expected[i].decision);
        EXPECT_DOUBLE_EQ(first[i].power_at_vote, expected[i].power_at_vote);
    }
    EXPECT_LT(first.front().agent_id, first.back().agent_id);

    const std::vector<Vote> second = votes.listByProposalAfter(orgId, pid, first.back().agent_id, 3);
    ASSERT_EQ(second.size(), 3u);
    EXPECT_EQ(voterIds(second), voterIds(slice(expected.begin() + 3, expected.begin() + 6)));
    EXPECT_GT(second.front().agent_id, first.back().agent_id);

    const std::vector<Vote> third = votes.listByProposalAfter(orgId, pid, second.back().agent_id, 3);
    ASSERT_EQ(third.size(), 3u);
    EXPECT_EQ(voterIds(third), voterIds(slice(expected.begin() + 6, expected.begin() + 9)));
    EXPECT_GT(third.front().agent_id, second.back().agent_id);

    const std::vector<Vote> fourth = votes.listByProposalAfter(orgId, pid, third.back().agent_id, 3);
    ASSERT_EQ(fourth.size(), 2u);
    EXPECT_EQ(voterIds(fourth), voterIds(slice(expected.begin() + 9, expected.end())));
    EXPECT_TRUE(votes.listByProposalAfter(orgId, pid, fourth.back().agent_id, 3).empty());

    EXPECT_EQ(voterIds(votes.listByProposalAfter(orgId, pid, "", 100)), voterIds(expected));
    EXPECT_EQ(voterIds(votes.listByProposalAfter(orgId, pid, expected[4].agent_id, 100)),
              voterIds(slice(expected.begin() + 5, expected.end())));
    EXPECT_TRUE(votes.listByProposalAfter(orgId, pid, "", 0).empty());
    EXPECT_TRUE(votes.listByProposalAfter(orgId, "no-such-proposal", "", 50).empty());
}

TEST(ProposalVotesIndex, CorruptVoteRecordIsSkipped) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("votes-corrupt-admin");
    const std::string orgId = boundaryOrgId(0);
    const std::string pid = generateUuidV4();
    rocksdb::WriteBatch batch;
    seedOrgWithAdmin(batch, *h->app, orgId, admin.agent_id);
    seedProposalWithVotes(batch, *h->app, orgId, pid, {"0001", "0003"}, false);
    h->app->db->put(batch, "cf_votes", Keys::vote(orgId, pid, "0002"), "{not json");
    ASSERT_TRUE(h->app->db->commit(batch));

    VoteRepository& votes = *h->app->votes;
    ASSERT_EQ(votes.listByProposal(orgId, pid).size(), 2u);

    const std::vector<Vote> first = votes.listByProposalAfter(orgId, pid, "", 1);
    ASSERT_EQ(first.size(), 1u);
    EXPECT_EQ(first.front().agent_id, "0001");
    const std::vector<Vote> second = votes.listByProposalAfter(orgId, pid, "0001", 1);
    ASSERT_EQ(second.size(), 1u);
    EXPECT_EQ(second.front().agent_id, "0003");
    EXPECT_TRUE(votes.listByProposalAfter(orgId, pid, "0003", 1).empty());
    EXPECT_EQ(voterIds(votes.listByProposalAfter(orgId, pid, "", 50)),
              std::vector<std::string>({"0001", "0003"}));
}

TEST(ProposalVotesPages, CatalogDeclaresOptionalVotesCursorAndVotesLimit) {
    for (const auto& def : mcp::catalog()) {
        if (std::string_view(def.name) != "get_proposal") continue;
        const Json::Value schema = def.schema();
        const Json::Value& props = schema["properties"];
        EXPECT_EQ(props["votes_cursor"]["type"].asString(), "string");
        EXPECT_EQ(props["votes_limit"]["type"].asString(), "integer");
        ASSERT_EQ(schema["required"].size(), 1u);
        EXPECT_EQ(schema["required"][0].asString(), "proposal_id");
        EXPECT_FALSE(props.isMember("cursor"));
        EXPECT_FALSE(props.isMember("limit"));
        return;
    }
    ADD_FAILURE() << "get_proposal is missing from the catalog";
}

TEST(ProposalVotesPages, ItemsAreVotesInAgentIdOrderWithFullFields) {
    auto f = VotesFixture::create(kMiddleOrg, 12, "votes-order");
    ASSERT_EQ(f.expectedVotes.size(), 12u);

    const Json::Value card = getProposal(*f.h, f.admin, f.pid);
    ASSERT_FALSE(f.h->isError(card)) << card.toStyledString();
    EXPECT_EQ(card["proposal_id"].asString(), f.pid);
    EXPECT_EQ(card["org_id"].asString(), f.orgId);
    EXPECT_EQ(card["status"].asString(), "ACTIVE");
    EXPECT_EQ(card["voters_count"].asInt64(), 12);
    ASSERT_TRUE(card["votes"].isObject()) << card.toStyledString();
    ASSERT_EQ(card["votes"].getMemberNames().size(), 2u);
    EXPECT_EQ(itemIds(card["votes"]), f.expectedIds());
    EXPECT_EQ(card["votes"]["next_cursor"].asString(), "");

    ASSERT_TRUE(card["votes"]["items"].isArray());
    ASSERT_EQ(card["votes"]["items"].size(), f.expectedVotes.size());
    for (std::size_t i = 0; i < f.expectedVotes.size(); ++i) {
        const Json::Value& item = card["votes"]["items"][static_cast<int>(i)];
        ASSERT_EQ(item.getMemberNames().size(), 3u);
        EXPECT_EQ(item["agent_id"].asString(), f.expectedVotes[i].agent_id);
        EXPECT_EQ(item["decision"].asString(), toString(f.expectedVotes[i].decision));
        EXPECT_DOUBLE_EQ(item["power_at_vote"].asDouble(), f.expectedVotes[i].power_at_vote);
    }
}

TEST(ProposalVotesPages, PaginationIsCompleteDisjointAndMatchesVotersCount) {
    auto f = VotesFixture::create(kMiddleOrg, 24, "votes-pages");
    ASSERT_EQ(f.expectedVotes.size(), 24u);
    for (const std::int64_t limit : {1, 3, 7, 100}) {
        int pages = 0;
        const std::vector<std::string> ids = pageThrough(*f.h, f.admin, f.pid, limit, &pages);
        EXPECT_EQ(ids, f.expectedIds()) << limit;
        EXPECT_EQ(std::set<std::string>(ids.begin(), ids.end()).size(), ids.size()) << limit;

        const Json::Value card = getProposal(*f.h, f.admin, f.pid);
        ASSERT_FALSE(f.h->isError(card)) << card.toStyledString();
        EXPECT_EQ(ids.size(), static_cast<std::size_t>(card["voters_count"].asInt64())) << limit;

        const int total = static_cast<int>(f.expectedVotes.size());
        const int pageSize = static_cast<int>(limit);
        const int expectedPages =
            total % pageSize == 0 ? total / pageSize + 1 : (total + pageSize) / pageSize;
        EXPECT_EQ(pages, expectedPages) << limit;
    }
}

TEST(ProposalVotesPages, ExactFullPageCarriesCursorToEmptyPage) {
    auto f = VotesFixture::create(kMiddleOrg, 4, "votes-exact");
    ASSERT_EQ(f.expectedVotes.size(), 4u);
    const std::vector<std::string> expected = f.expectedIds();

    const Json::Value full = getProposal(*f.h, f.admin, f.pid, {{"votes_limit", Json::Value(4)}});
    ASSERT_FALSE(f.h->isError(full)) << full.toStyledString();
    EXPECT_EQ(itemIds(full["votes"]), expected);
    EXPECT_EQ(full["votes"]["next_cursor"].asString(), cursorAfter(expected.back()));

    const Json::Value empty = getProposal(*f.h, f.admin, f.pid,
                                          {{"votes_limit", Json::Value(4)},
                                           {"votes_cursor", full["votes"]["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(empty)) << empty.toStyledString();
    ASSERT_TRUE(empty["votes"].isObject());
    EXPECT_EQ(empty["votes"].getMemberNames().size(), 2u);
    EXPECT_TRUE(empty["votes"]["items"].empty());
    EXPECT_EQ(empty["votes"]["next_cursor"].asString(), "");
    EXPECT_EQ(empty["proposal_id"].asString(), f.pid);

    const Json::Value shortPage = getProposal(*f.h, f.admin, f.pid, {{"votes_limit", Json::Value(5)}});
    ASSERT_FALSE(f.h->isError(shortPage)) << shortPage.toStyledString();
    EXPECT_EQ(itemIds(shortPage["votes"]), expected);
    EXPECT_EQ(shortPage["votes"]["next_cursor"].asString(), "");
}

TEST(ProposalVotesPages, CardWithoutVotesHasEmptyItemsAndCursor) {
    auto f = VotesFixture::create(kMiddleOrg, 0, "votes-empty");
    ASSERT_TRUE(f.expectedVotes.empty());

    const Json::Value card = getProposal(*f.h, f.admin, f.pid);
    ASSERT_FALSE(f.h->isError(card)) << card.toStyledString();
    ASSERT_TRUE(card["votes"].isObject()) << card.toStyledString();
    EXPECT_TRUE(card["votes"]["items"].isArray());
    EXPECT_TRUE(card["votes"]["items"].empty());
    EXPECT_EQ(card["votes"]["next_cursor"].asString(), "");
    EXPECT_EQ(card["voters_count"].asInt64(), 0);
    for (const char* field :
         {"proposal_id", "org_id", "creator_id", "title", "description", "type", "status",
          "yes_power", "no_power", "abstain_power", "total_voting_power_at_creation",
          "created_at", "expires_at", "updated_at", "config_delta_applied", "action_applied"}) {
        EXPECT_TRUE(card.isMember(field)) << field;
    }
}

TEST(ProposalVotesPages, BoundaryBucketOrgsArePaginatedCompletely) {
    auto h = Harness::create();
    const AgentContext admin = h->registerAgent("votes-boundary-admin");
    std::vector<std::string> voters;
    for (int i = 0; i < 9; ++i) {
        voters.push_back(h->registerAgent("votes-boundary-" + std::to_string(i)).agent_id);
    }
    const std::vector<std::pair<std::string, int>> orgs{{boundaryOrgId(0), 0},
                                                        {boundaryOrgId(127), 127},
                                                        {boundaryOrgId(255), 255},
                                                        {kMiddleOrg, scaling::bucketFor(kMiddleOrg)}};
    for (const auto& [orgId, bucket] : orgs) {
        ASSERT_EQ(scaling::bucketFor(orgId), bucket);
        const std::string pid = generateUuidV4();
        rocksdb::WriteBatch batch;
        seedOrgWithAdmin(batch, *h->app, orgId, admin.agent_id);
        seedProposalWithVotes(batch, *h->app, orgId, pid, voters, true);
        ASSERT_TRUE(h->app->db->commit(batch));
        const std::vector<std::string> expected = voterIds(h->app->votes->listByProposal(orgId, pid));
        ASSERT_EQ(expected.size(), 9u);
        for (const std::int64_t limit : {2, 3, 100}) {
            EXPECT_EQ(pageThrough(*h, admin, pid, limit), expected) << bucket << "/" << limit;
        }
        const std::vector<std::string> keys =
            keysUnder(*h->app, "cf_votes", Keys::vote(orgId, pid, ""));
        ASSERT_EQ(keys.size(), 9u);
        for (const auto& key : keys) {
            EXPECT_EQ(key.rfind(scaling::bucketPrefix(bucket), 0), 0u) << key;
        }
    }
}

TEST(ProposalVotesPages, PageReadsSingleRangeWithConstantSeeks) {
    auto f = VotesFixture::create(kMiddleOrg, 120, "votes-seek");
    const std::vector<std::string> expected = f.expectedIds();
    ASSERT_EQ(expected.size(), 120u);

    Json::Value first;
    const SeekDelta firstDelta = seekDelta(*f.h, [&] {
        first = getProposal(*f.h, f.admin, f.pid, {{"votes_limit", Json::Value(50)}});
    });
    ASSERT_FALSE(f.h->isError(first)) << first.toStyledString();
    EXPECT_EQ(itemIds(first["votes"]), std::vector<std::string>(expected.begin(), expected.begin() + 50));
    EXPECT_LE(firstDelta.seeks, 3u);
    EXPECT_EQ(firstDelta.nexts, 50u);

    Json::Value deep;
    const SeekDelta deepDelta = seekDelta(*f.h, [&] {
        deep = getProposal(*f.h, f.admin, f.pid,
                           {{"votes_limit", Json::Value(50)},
                            {"votes_cursor", Json::Value(cursorAfter(expected[59]))}});
    });
    ASSERT_FALSE(f.h->isError(deep)) << deep.toStyledString();
    EXPECT_EQ(itemIds(deep["votes"]), std::vector<std::string>(expected.begin() + 60, expected.begin() + 110));
    EXPECT_LE(deepDelta.seeks, firstDelta.seeks + 2);
    EXPECT_LE(deepDelta.nexts, firstDelta.nexts + 1);
}

TEST(ProposalVotesPages, AccessAndArgumentRulesAreUnchanged) {
    auto f = VotesFixture::create(kMiddleOrg, 3, "votes-access");
    ASSERT_EQ(f.expectedVotes.size(), 3u);

    const AgentContext outsider = f.h->registerAgent("votes-outsider");
    EXPECT_EQ(f.h->errorCode(getProposal(*f.h, outsider, f.pid)), -32002);

    const AgentContext pending = f.h->registerAgent("votes-pending-viewer");
    rocksdb::WriteBatch batch;
    seedMember(batch, *f.h->app, f.orgId, pending.agent_id, MemberStatus::PENDING);
    ASSERT_TRUE(f.h->app->db->commit(batch));
    EXPECT_EQ(f.h->errorCode(getProposal(*f.h, pending, f.pid)), -32002);

    EXPECT_EQ(f.h->errorCode(getProposal(*f.h, f.admin, generateUuidV4())), -32004);
    EXPECT_EQ(f.h->errorCode(getProposal(*f.h, f.admin, "not-a-uuid")), -32602);

    Json::Value noPid(Json::objectValue);
    noPid["votes_cursor"] = std::string("x");
    EXPECT_EQ(f.h->errorCode(f.h->call("get_proposal", noPid, &f.admin)), -32602);

    const Json::Value emptyCursor = getProposal(*f.h, f.admin, f.pid, {{"votes_cursor", Json::Value("")}});
    ASSERT_FALSE(f.h->isError(emptyCursor)) << emptyCursor.toStyledString();
    EXPECT_EQ(itemIds(emptyCursor["votes"]), f.expectedIds());
    EXPECT_EQ(emptyCursor["votes"]["next_cursor"].asString(), "");
}

TEST(ProposalVotesPages, VotesLimitAndVotesCursorErrorsAreRejected) {
    auto f = VotesFixture::create(kMiddleOrg, 3, "votes-errors");
    ASSERT_EQ(f.expectedVotes.size(), 3u);

    for (const Json::Value& bad : {Json::Value(0), Json::Value(101), Json::Value(-1), Json::Value("5")}) {
        const Json::Value out = getProposal(*f.h, f.admin, f.pid, {{"votes_limit", bad}});
        EXPECT_EQ(f.h->errorCode(out), -32602) << bad.toStyledString();
    }
    const std::string foreign = mcp::encodeCursor(mcp::CursorNamespace::ListMembers, f.expectedIds().front());
    const std::string whoami =
        mcp::encodeCursor(mcp::CursorNamespace::WhoamiMemberships, f.expectedIds().front());
    const std::string emptyKey = mcp::encodeCursor(mcp::CursorNamespace::GetProposalVotes, "");
    for (const Json::Value& bad :
         {Json::Value("not-a-cursor"), Json::Value(foreign), Json::Value(whoami), Json::Value(emptyKey),
          Json::Value(17)}) {
        const Json::Value out = getProposal(*f.h, f.admin, f.pid, {{"votes_cursor", bad}});
        EXPECT_EQ(f.h->errorCode(out), -32602) << bad.toStyledString();
        EXPECT_EQ(out["field"].asString(), "votes_cursor") << bad.toStyledString();
    }

    Json::Value forMembers(Json::objectValue);
    forMembers["org_id"] = f.orgId;
    forMembers["cursor"] = cursorAfter(f.expectedIds().front());
    EXPECT_EQ(f.h->errorCode(f.h->call("list_members", forMembers, &f.admin)), -32602);
}

TEST(ProposalVotesPages, HandlerValidatesVotesLimitAndCursorWithoutStrictGate) {
    AppConfig overrides;
    overrides.mcp.strict_arguments = false;
    auto f = VotesFixture::create(kMiddleOrg, 1, "votes-tolerant", overrides);
    ASSERT_EQ(f.expectedVotes.size(), 1u);

    Json::Value out = getProposal(*f.h, f.admin, f.pid, {{"votes_limit", Json::Value("5")}});
    EXPECT_EQ(f.h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "votes_limit must be an integer");

    out = getProposal(*f.h, f.admin, f.pid, {{"votes_limit", Json::Value(101)}});
    EXPECT_EQ(f.h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "votes_limit must be in [1;100]");

    out = getProposal(*f.h, f.admin, f.pid, {{"votes_cursor", Json::Value(17)}});
    EXPECT_EQ(f.h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "Argument must be a string: votes_cursor");
    EXPECT_EQ(out["field"].asString(), "votes_cursor");

    out = getProposal(*f.h, f.admin, f.pid, {{"votes_cursor", Json::Value("not-a-cursor")}});
    EXPECT_EQ(f.h->errorCode(out), -32602);
    EXPECT_EQ(out["reason"].asString(), "Invalid cursor");
    EXPECT_EQ(out["field"].asString(), "votes_cursor");

    out = getProposal(*f.h, f.admin, f.pid, {{"votes_cursor", Json::Value("")}});
    ASSERT_FALSE(f.h->isError(out)) << out.toStyledString();
    EXPECT_EQ(itemIds(out["votes"]), f.expectedIds());
    EXPECT_EQ(out["votes"]["next_cursor"].asString(), "");
}

TEST(ProposalVotesPages, VoteCastBetweenPagesAfterCursorAppearsBeforeCursorIsNotDuplicated) {
    auto f = VotesFixture::create(kMiddleOrg, 5, "votes-between");
    const std::vector<std::string> expected = f.expectedIds();
    ASSERT_EQ(expected.size(), 5u);

    const Json::Value first = getProposal(*f.h, f.admin, f.pid, {{"votes_limit", Json::Value(2)}});
    ASSERT_FALSE(f.h->isError(first)) << first.toStyledString();
    EXPECT_EQ(itemIds(first["votes"]), std::vector<std::string>({expected[0], expected[1]}));
    const std::string cursor = first["votes"]["next_cursor"].asString();
    EXPECT_EQ(cursor, cursorAfter(expected[1]));

    const std::string after = "ffffffff-ffff-4fff-8fff-ffffffffffff";
    const std::string before = "00000000-0000-4000-8000-000000000000";
    ASSERT_GT(after, expected.back());
    ASSERT_LT(before, expected.front());
    rocksdb::WriteBatch lateVotes;
    f.h->app->votes->put(lateVotes, f.orgId, seededVote(f.pid, after, 0));
    f.h->app->votes->put(lateVotes, f.orgId, seededVote(f.pid, before, 1));
    ASSERT_TRUE(f.h->app->db->commit(lateVotes));

    const Json::Value second = getProposal(
        *f.h, f.admin, f.pid, {{"votes_limit", Json::Value(2)}, {"votes_cursor", Json::Value(cursor)}});
    ASSERT_FALSE(f.h->isError(second)) << second.toStyledString();
    EXPECT_EQ(itemIds(second["votes"]), std::vector<std::string>({expected[2], expected[3]}));

    const Json::Value third = getProposal(
        *f.h, f.admin, f.pid,
        {{"votes_limit", Json::Value(2)}, {"votes_cursor", second["votes"]["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(third)) << third.toStyledString();
    EXPECT_EQ(itemIds(third["votes"]), std::vector<std::string>({expected[4], after}));
    EXPECT_EQ(third["votes"]["next_cursor"].asString(), cursorAfter(after));

    const Json::Value fourth = getProposal(
        *f.h, f.admin, f.pid,
        {{"votes_limit", Json::Value(2)}, {"votes_cursor", third["votes"]["next_cursor"]}});
    ASSERT_FALSE(f.h->isError(fourth)) << fourth.toStyledString();
    EXPECT_TRUE(itemIds(fourth["votes"]).empty());
    EXPECT_EQ(fourth["votes"]["next_cursor"].asString(), "");
}
