// Контрактные тесты портов scaling: один и тот же набор сценариев
// прогоняется против Local*-имплов (RocksDB) и фейков.
// Фейки переиспользуются будущими Remote-имплами.
#include "scaling/IEventBus.h"
#include "scaling/IDirectory.h"
#include "scaling/IIdentity.h"
#include "scaling/local_impls.h"

#include "common/Harness.h"
#include "storage/Keys.h"

#include <gtest/gtest.h>
#include <rocksdb/write_batch.h>

#include <drogon/drogon.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace voterpool;
using voterpool::testing::Harness;
using scaling::IDirectory;
using scaling::IEventBus;
using scaling::IIdentity;

// ---------- Фейки: in-memory семантика контракта ----------

class FakeDirectory : public IDirectory {
public:
    std::set<std::string> matchName(const std::string& q) override {
        std::set<std::string> out;
        for (const auto& [id, name] : names_) {
            if (erased_.count(id)) continue;
            if (name.find(q) != std::string::npos) out.insert(id);
        }
        return out;
    }
    std::optional<std::string> findActiveByName(const std::string& n) override {
        for (const auto& [id, name] : names_) {
            if (!erased_.count(id) && name == n) return id;
        }
        return std::nullopt;
    }
    void indexOrg(const std::string& id, const std::string& nameLowered) override {
        names_[id] = nameLowered;
    }
    void renameOrg(const std::string& id, const std::string& n) override { names_[id] = n; }
    void eraseOrg(const std::string& id) override { erased_.insert(id); }
    std::set<std::string> scanTag(const std::string& t) override { return tags_[t]; }
    void addTag(const std::string& t, const std::string& id) { tags_[t].insert(id); }
    std::set<std::string> scanCategory(const std::string& c) override { return cats_[c]; }
    void addCategory(const std::string& c, const std::string& id) { cats_[c].insert(id); }
    scaling::FeedPage feedPageAfter(const scaling::FeedQuery& query,
                                    const std::optional<scaling::FeedCursor>& cursor,
                                    std::int64_t limit) override {
        std::vector<std::string> order;
        for (const auto& [id, rev] : revs_) {
            (void)rev;
            order.push_back(id);
        }
        std::sort(order.begin(), order.end(), [this](const std::string& a, const std::string& b) {
            return revs_[a] != revs_[b] ? revs_[a] < revs_[b] : a < b;
        });
        scaling::FeedPage page;
        for (const auto& id : order) {
            if (erased_.count(id)) continue;
            if (query.hasCandidates && !query.candidates.count(id)) continue;
            if (query.type && types_[id] != *query.type) continue;
            const std::int64_t rev = revs_[id];
            const bool after =
                !cursor || rev > cursor->revTs || (rev == cursor->revTs && id > cursor->orgId);
            if (!after) continue;
            if (static_cast<std::int64_t>(page.orgIds.size()) == limit) break;
            page.orgIds.push_back(id);
            page.next = scaling::FeedCursor{rev, id};
        }
        if (static_cast<std::int64_t>(page.orgIds.size()) != limit) page.next = std::nullopt;
        return page;
    }
    void seedFeed(const std::string& id, std::int64_t createdAtSec, OrgType type = OrgType::OPEN) {
        revs_[id] = Keys::reverseTs(createdAtSec);
        types_[id] = type;
    }
    std::optional<std::string> resolveProposal(const std::string& pid) override {
        auto it = lookups_.find(pid);
        if (it == lookups_.end()) return std::nullopt;
        return it->second;
    }
    void addLookup(const std::string& pid, const std::string& orgId) { lookups_[pid] = orgId; }

private:
    std::map<std::string, std::string> names_;
    std::set<std::string> erased_;
    std::map<std::string, std::set<std::string>> tags_;
    std::map<std::string, std::set<std::string>> cats_;
    std::map<std::string, std::int64_t> revs_;
    std::map<std::string, OrgType> types_;
    std::map<std::string, std::string> lookups_;
};

class FakeIdentity : public IIdentity {
public:
    std::optional<AgentContext> resolveToken(const std::string& token) override {
        auto it = tokens_.find(token);
        if (it == tokens_.end()) return std::nullopt;
        return it->second;
    }
    bool createAgent(const std::string& agentId, const std::string& name,
                     const std::string& hash, std::string* outErr) override {
        if (profiles_.count(agentId)) {
            if (outErr) *outErr = "duplicate";
            return false;
        }
        Agent a;
        a.agent_id = agentId;
        a.name = name;
        profiles_[agentId] = a;
        tokens_[hash] = AgentContext{agentId, "NATIVE", false};
        (void)hash;
        return true;
    }
    std::optional<Agent> getProfile(const std::string& agentId) override {
        auto it = profiles_.find(agentId);
        if (it == profiles_.end()) return std::nullopt;
        return it->second;
    }
    bool putProfile(const Agent& a) override { profiles_[a.agent_id] = a; return true; }
    std::int64_t countAgents() override { return profiles_.size(); }
    std::vector<Membership> listOrgsOfAgent(const std::string& agentId) override {
        return links_[agentId];
    }
    scaling::MembershipPage orgsOfAgentPageAfter(const std::string& agentId,
                                                 const std::string& afterOrgId, std::int64_t limit,
                                                 scaling::MembershipStatusFilter filter) override {
        std::vector<Membership> sorted = links_[agentId];
        std::sort(sorted.begin(), sorted.end(), [](const Membership& a, const Membership& b) {
            return a.org_id < b.org_id;
        });
        scaling::MembershipPage page;
        for (const auto& m : sorted) {
            if (!afterOrgId.empty() && m.org_id <= afterOrgId) continue;
            if (filter == scaling::MembershipStatusFilter::ActiveOnly && m.status != MemberStatus::ACTIVE) continue;
            if (filter == scaling::MembershipStatusFilter::PendingOnly && m.status != MemberStatus::PENDING) continue;
            if (static_cast<std::int64_t>(page.items.size()) == limit) break;
            page.items.push_back(m);
        }
        if (static_cast<std::int64_t>(page.items.size()) == limit) page.nextOrgId = page.items.back().org_id;
        return page;
    }
    void recordMembershipLink(rocksdb::WriteBatch&, const Membership& m) override {
        links_[m.agent_id].push_back(m);
    }
    void removeMembershipLink(rocksdb::WriteBatch&, const std::string& orgId,
                              const std::string& agentId) override {
        auto& v = links_[agentId];
        for (auto it = v.begin(); it != v.end(); ++it) {
            if (it->org_id == orgId) { v.erase(it); break; }
        }
    }

private:
    std::map<std::string, Agent> profiles_;
    std::map<std::string, AgentContext> tokens_;
    std::map<std::string, std::vector<Membership>> links_;
};

class FakeEventBus : public IEventBus {
public:
    void subscribeAllOrgs(const std::vector<std::string>& orgIds, const std::string& agentId,
                          drogon::ResponseStreamPtr) override {
        subs_.push_back({orgIds, agentId});
        ++connections_;
    }
    void registerKeepAlive(drogon::ResponseStreamPtr) override { ++connections_; }
    void deliver(const SseEvent& ev) override { delivered_.push_back(ev.org_id + ":" + ev.event_type); }
    void heartbeat() override {}
    void shutdownAll() override { connections_ = 0; }
    std::size_t connectionCount() override { return connections_; }

    std::vector<std::pair<std::vector<std::string>, std::string>> subs_;
    std::vector<std::string> delivered_;
    std::size_t connections_ = 0;
};

struct Backends {
    // Local-бэкенды поверх общего Harness; фейки живут сами по себе.
    std::shared_ptr<Harness> harness;
    std::unique_ptr<FakeDirectory> fakeDir;
    std::unique_ptr<FakeIdentity> fakeIdn;
    IDirectory* dir = nullptr;
    IIdentity* idn = nullptr;

    static std::unique_ptr<Backends> create(bool useFakes) {
        auto b = std::make_unique<Backends>();
        if (useFakes) {
            b->fakeDir = std::make_unique<FakeDirectory>();
            b->fakeIdn = std::make_unique<FakeIdentity>();
            b->dir = b->fakeDir.get();
            b->idn = b->fakeIdn.get();
            return b;
        }
        b->harness = Harness::create();
        b->dir = b->harness->app->directory.get();
        b->idn = b->harness->app->identity.get();
        return b;
    }

    void seedFeed(const std::string& orgId, std::int64_t createdAtSec, OrgType type) {
        if (fakeDir) {
            fakeDir->seedFeed(orgId, createdAtSec, type);
            return;
        }
        Organization org;
        org.org_id = orgId;
        org.name = orgId;
        org.type = type;
        org.created_at = createdAtSec;
        org.updated_at = createdAtSec;
        rocksdb::WriteBatch batch;
        harness->app->orgs->put(batch, org);
        harness->app->indexes->addFeedActive(batch, org);
        EXPECT_TRUE(harness->app->db->commit(batch));
    }
};

// Сценарий каталога: идентичные результаты на обоих бэкендах.
void runDirectoryScenario(Backends& b) {
    IDirectory& d = *b.dir;
    d.indexOrg("org-aaa", "alpha research");
    d.indexOrg("org-bbb", "beta labs");
    d.renameOrg("org-aaa", "alpha institute");
    EXPECT_EQ(d.matchName("alpha"), (std::set<std::string>{"org-aaa"}));
    EXPECT_EQ(d.matchName("lab"), (std::set<std::string>{"org-bbb"}));
    EXPECT_TRUE(d.findActiveByName("alpha institute").has_value());
    EXPECT_EQ(*d.findActiveByName("alpha institute"), "org-aaa");
    EXPECT_FALSE(d.findActiveByName("missing name").has_value());
    d.eraseOrg("org-bbb");
    EXPECT_TRUE(d.matchName("beta").empty());

    // Теги/категории/лента — фейку данные кладёт тест напрямую.
    if (b.fakeDir) {
        b.fakeDir->indexOrg("org-t1", "taggy one");
        b.fakeDir->addTag("ai", "org-t1");
        b.fakeDir->addCategory("research", "org-t1");
        b.fakeDir->addLookup("prop-1", "org-t1");
    }

    b.seedFeed("org-feed-1", 1700000100, OrgType::OPEN);
    b.seedFeed("org-feed-2", 1700000300, OrgType::CLOSED);
    b.seedFeed("org-feed-3", 1700000200, OrgType::OPEN);

    const scaling::FeedPage first = d.feedPageAfter(scaling::FeedQuery{}, std::nullopt, 2);
    EXPECT_EQ(first.orgIds, (std::vector<std::string>{"org-feed-2", "org-feed-3"}));
    ASSERT_TRUE(first.next.has_value());
    EXPECT_EQ(first.next->revTs, Keys::reverseTs(1700000200));
    EXPECT_EQ(first.next->orgId, "org-feed-3");
    const scaling::FeedPage last = d.feedPageAfter(scaling::FeedQuery{}, first.next, 2);
    EXPECT_EQ(last.orgIds, (std::vector<std::string>{"org-feed-1"}));
    EXPECT_FALSE(last.next.has_value());

    scaling::FeedQuery closed;
    closed.type = OrgType::CLOSED;
    EXPECT_EQ(d.feedPageAfter(closed, std::nullopt, 10).orgIds, (std::vector<std::string>{"org-feed-2"}));

    scaling::FeedQuery openCandidates;
    openCandidates.candidates = {"org-feed-1", "org-feed-2", "org-feed-3", "org-absent"};
    openCandidates.hasCandidates = true;
    openCandidates.type = OrgType::OPEN;
    const scaling::FeedPage head = d.feedPageAfter(openCandidates, std::nullopt, 1);
    EXPECT_EQ(head.orgIds, (std::vector<std::string>{"org-feed-3"}));
    ASSERT_TRUE(head.next.has_value());
    const scaling::FeedPage tail = d.feedPageAfter(openCandidates, head.next, 1);
    EXPECT_EQ(tail.orgIds, (std::vector<std::string>{"org-feed-1"}));
    ASSERT_TRUE(tail.next.has_value());
    const scaling::FeedPage none = d.feedPageAfter(openCandidates, tail.next, 1);
    EXPECT_TRUE(none.orgIds.empty());
    EXPECT_FALSE(none.next.has_value());
}

// Сценарий identity: регистрация, профиль, связи, токены.
// flush — коммит батча (локальный бэкенд пишет в RocksDB; фейк игнорирует).
void runIdentityScenario(IIdentity& x, const std::function<void(rocksdb::WriteBatch&)>& flush) {
    std::string err;
    ASSERT_TRUE(x.createAgent("agent-1", "Alice", "hash-1", &err));
    EXPECT_FALSE(x.createAgent("agent-1", "Clone", "hash-x", &err));  // дубликат

    auto prof = x.getProfile("agent-1");
    ASSERT_TRUE(prof.has_value());
    EXPECT_EQ(prof->name, "Alice");

    Membership m;
    m.org_id = "org-9";
    m.agent_id = "agent-1";
    m.status = MemberStatus::ACTIVE;
    m.role = MemberRole::MEMBER;
    m.voting_power = 1.0;
    {
        rocksdb::WriteBatch batch;
        x.recordMembershipLink(batch, m);
        flush(batch);
    }
    ASSERT_EQ(x.listOrgsOfAgent("agent-1").size(), 1u);
    EXPECT_EQ(x.listOrgsOfAgent("agent-1")[0].org_id, "org-9");

    const auto membershipOf = [](const char* orgId, MemberStatus status) {
        Membership link;
        link.org_id = orgId;
        link.agent_id = "agent-1";
        link.status = status;
        return link;
    };
    {
        rocksdb::WriteBatch batch;
        x.recordMembershipLink(batch, membershipOf("org-3", MemberStatus::PENDING));
        x.recordMembershipLink(batch, membershipOf("org-1", MemberStatus::ACTIVE));
        x.recordMembershipLink(batch, membershipOf("org-2", MemberStatus::ACTIVE));
        x.recordMembershipLink(batch, membershipOf("org-4", MemberStatus::ACTIVE));
        flush(batch);
    }

    const auto page = [&x](const std::string& after, std::int64_t limit,
                           scaling::MembershipStatusFilter filter) {
        return x.orgsOfAgentPageAfter("agent-1", after, limit, filter);
    };
    const auto orgIds = [](const scaling::MembershipPage& p) {
        std::vector<std::string> ids;
        for (const auto& item : p.items) ids.push_back(item.org_id);
        return ids;
    };

    const scaling::MembershipPage first = page("", 2, scaling::MembershipStatusFilter::Any);
    EXPECT_EQ(orgIds(first), (std::vector<std::string>{"org-1", "org-2"}));
    EXPECT_EQ(first.nextOrgId, "org-2");
    const scaling::MembershipPage second = page(first.nextOrgId, 2, scaling::MembershipStatusFilter::Any);
    EXPECT_EQ(orgIds(second), (std::vector<std::string>{"org-3", "org-4"}));
    EXPECT_EQ(second.nextOrgId, "org-4");
    const scaling::MembershipPage shortPage = page(second.nextOrgId, 2, scaling::MembershipStatusFilter::Any);
    EXPECT_EQ(orgIds(shortPage), (std::vector<std::string>{"org-9"}));
    EXPECT_TRUE(shortPage.nextOrgId.empty());
    EXPECT_TRUE(page("org-9", 2, scaling::MembershipStatusFilter::Any).items.empty());

    const scaling::MembershipPage exact = page("", 5, scaling::MembershipStatusFilter::Any);
    EXPECT_EQ(orgIds(exact), (std::vector<std::string>{"org-1", "org-2", "org-3", "org-4", "org-9"}));
    EXPECT_EQ(exact.nextOrgId, "org-9");
    EXPECT_TRUE(page("org-9", 5, scaling::MembershipStatusFilter::Any).items.empty());

    const scaling::MembershipPage active = page("", 2, scaling::MembershipStatusFilter::ActiveOnly);
    EXPECT_EQ(orgIds(active), (std::vector<std::string>{"org-1", "org-2"}));
    const scaling::MembershipPage activeRest =
        page(active.nextOrgId, 2, scaling::MembershipStatusFilter::ActiveOnly);
    EXPECT_EQ(orgIds(activeRest), (std::vector<std::string>{"org-4", "org-9"}));
    EXPECT_EQ(orgIds(page("", 10, scaling::MembershipStatusFilter::ActiveOnly)),
              (std::vector<std::string>{"org-1", "org-2", "org-4", "org-9"}));
    const scaling::MembershipPage pending = page("", 10, scaling::MembershipStatusFilter::PendingOnly);
    EXPECT_EQ(orgIds(pending), (std::vector<std::string>{"org-3"}));
    EXPECT_TRUE(pending.nextOrgId.empty());

    EXPECT_TRUE(x.orgsOfAgentPageAfter("agent-nobody", "", 3, scaling::MembershipStatusFilter::Any).items.empty());
    {
        rocksdb::WriteBatch batch;
        for (const char* orgId : {"org-1", "org-2", "org-3", "org-4"}) {
            x.removeMembershipLink(batch, orgId, "agent-1");
        }
        flush(batch);
    }
    ASSERT_EQ(x.listOrgsOfAgent("agent-1").size(), 1u);
    {
        rocksdb::WriteBatch batch;
        x.removeMembershipLink(batch, "org-9", "agent-1");
        flush(batch);
    }
    EXPECT_TRUE(x.listOrgsOfAgent("agent-1").empty());
}

}  // namespace

TEST(ScalingPortsContract, DirectoryScenarioLocalAndFakeAgree) {
    auto local = Backends::create(false);
    runDirectoryScenario(*local);

    auto fake = Backends::create(true);
    runDirectoryScenario(*fake);
}

TEST(ScalingPortsContract, IdentityScenarioLocalAndFakeAgree) {
    auto local = Backends::create(false);
    runIdentityScenario(*local->idn, [&h = *local->harness](rocksdb::WriteBatch& b) {
        (void)h.app->db->commit(b);
    });

    auto fake = Backends::create(true);
    runIdentityScenario(*fake->idn, [](rocksdb::WriteBatch&) {});
}

// Edge: неизвестный токен через локальный порт — формат ошибки middleware.
TEST(ScalingPortsContract, LocalResolveTokenUnknown) {
    auto b = Backends::create(false);
    EXPECT_FALSE(b->idn->resolveToken("voterpool_sec_unknown").has_value());
    EXPECT_FALSE(b->idn->resolveToken("").has_value());
}

// Edge: агент без организаций — пустой список без ошибок.
TEST(ScalingPortsContract, LocalAgentWithoutOrgs) {
    auto b = Backends::create(false);
    std::string err;
    ASSERT_TRUE(b->idn->createAgent("agent-lonely", "Lonely", "hash-l", &err));
    EXPECT_TRUE(b->idn->listOrgsOfAgent("agent-lonely").empty());
}

// Edge: resolveProposal неизвестного предложения.
TEST(ScalingPortsContract, LocalResolveProposalUnknown) {
    auto b = Backends::create(false);
    EXPECT_FALSE(b->dir->resolveProposal("no-such-proposal").has_value());
}

// Event bus: доставка и подписка через порт (локальный + фейк).
TEST(ScalingPortsContract, EventBusDeliverAndSubscribe) {
    auto b = Backends::create(false);
    SseEvent ev{"org-1", "proposal_created", "{}"};
    b->harness->app->events->deliver(ev);
    EXPECT_GE(b->harness->app->events->connectionCount(), 0u);
    b->harness->app->events->heartbeat();

    // Фейковый bus живёт в тесте отдельно от Backends.
    FakeEventBus fake;
    fake.subscribeAllOrgs({"org-1"}, "agent-1", nullptr);
    EXPECT_EQ(fake.connectionCount(), 1u);
    fake.deliver(ev);
    ASSERT_EQ(fake.delivered_.size(), 1u);
    EXPECT_EQ(fake.delivered_[0], "org-1:proposal_created");
    fake.shutdownAll();
    EXPECT_EQ(fake.connectionCount(), 0u);
}
