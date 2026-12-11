#include "scaling/local_impls.h"

#include "server/NativeAuthProvider.h"
#include "storage/Keys.h"

#include <drogon/drogon.h>

#include <algorithm>
#include <optional>
#include <vector>

namespace voterpool::scaling {

namespace {

bool admitsOrg(const std::optional<Organization>& org, const FeedQuery& query) {
    if (!org || org->status != OrgStatus::ACTIVE) return false;
    if (query.type && org->type != *query.type) return false;
    return true;
}

bool followsCursor(const FeedCursor& cursor, const FeedEntry& entry) {
    return entry.revTs > cursor.revTs || (entry.revTs == cursor.revTs && entry.orgId > cursor.orgId);
}

}  // namespace

std::set<std::string> LocalDirectory::matchName(const std::string& nameLowered) {
    return names_.matchQuery(nameLowered);
}

std::optional<std::string> LocalDirectory::findActiveByName(const std::string& nameLowered) {
    return names_.findActiveByName(nameLowered);
}

void LocalDirectory::indexOrg(const std::string& orgId, const std::string& nameLowered) {
    names_.add(orgId, nameLowered);
}

void LocalDirectory::renameOrg(const std::string& orgId, const std::string& newNameLowered) {
    names_.rename(orgId, newNameLowered);
}

void LocalDirectory::eraseOrg(const std::string& orgId) {
    names_.erase(orgId);
}

std::set<std::string> LocalDirectory::scanTag(const std::string& tagLowered) {
    return indexes_.scanTag(tagLowered);
}

std::set<std::string> LocalDirectory::scanCategory(const std::string& categoryLowered) {
    return indexes_.scanCategory(categoryLowered);
}

FeedPage LocalDirectory::feedPageAfter(const FeedQuery& query,
                                       const std::optional<FeedCursor>& cursor,
                                       std::int64_t limit) {
    const bool direct = query.hasCandidates && query.candidates.size() <= candidateDirectMax_;
    return direct ? feedPageFromCandidates(query, cursor, limit)
                  : feedPageFromFeed(query, cursor, limit);
}

FeedPage LocalDirectory::feedPageFromFeed(const FeedQuery& query,
                                          const std::optional<FeedCursor>& cursor,
                                          std::int64_t limit) {
    std::string cursorTail;
    if (cursor) cursorTail = Keys::padTs(cursor->revTs) + ":" + cursor->orgId;
    const auto admit = [this, &query](const std::string& orgId) {
        if (query.hasCandidates && !query.candidates.count(orgId)) return false;
        return admitsOrg(orgs_.get(orgId), query);
    };
    const std::vector<FeedEntry> entries = indexes_.scanFeedActiveAfter(cursorTail, limit, admit);

    FeedPage page;
    page.orgIds.reserve(entries.size());
    for (const auto& entry : entries) page.orgIds.push_back(entry.orgId);
    if (static_cast<std::int64_t>(entries.size()) == limit) {
        page.next = FeedCursor{entries.back().revTs, entries.back().orgId};
    }
    return page;
}

FeedPage LocalDirectory::feedPageFromCandidates(const FeedQuery& query,
                                                const std::optional<FeedCursor>& cursor,
                                                std::int64_t limit) {
    std::vector<FeedEntry> matches;
    for (const auto& orgId : query.candidates) {
        auto org = orgs_.get(orgId);
        if (!admitsOrg(org, query)) continue;
        matches.push_back(FeedEntry{Keys::reverseTs(org->created_at), orgId});
    }
    std::sort(matches.begin(), matches.end(), [](const FeedEntry& a, const FeedEntry& b) {
        return a.revTs != b.revTs ? a.revTs < b.revTs : a.orgId < b.orgId;
    });

    FeedPage page;
    for (const auto& entry : matches) {
        if (cursor && !followsCursor(*cursor, entry)) continue;
        if (static_cast<std::int64_t>(page.orgIds.size()) == limit) break;
        page.orgIds.push_back(entry.orgId);
        page.next = FeedCursor{entry.revTs, entry.orgId};
    }
    if (static_cast<std::int64_t>(page.orgIds.size()) != limit) page.next = std::nullopt;
    return page;
}

std::optional<std::string> LocalDirectory::resolveProposal(const std::string& proposalId) {
    const std::string orgId = proposals_.lookupOrg(proposalId);
    if (orgId.empty()) return std::nullopt;
    return orgId;
}

LocalIdentity::LocalIdentity(AgentRepository& agents, OrgRepository& orgs)
    : agents_(agents), orgs_(orgs), tokenProvider_(std::make_unique<NativeAuthProvider>(agents)) {}

std::optional<AgentContext> LocalIdentity::resolveToken(const std::string& token) {
    return tokenProvider_->validate(token);
}

bool LocalIdentity::createAgent(const std::string& agentId, const std::string& name,
                                const std::string& apiKeyHash, std::string* outErr) {
    return agents_.create(agentId, name, apiKeyHash, outErr);
}

std::optional<Agent> LocalIdentity::getProfile(const std::string& agentId) {
    return agents_.get(agentId);
}

bool LocalIdentity::putProfile(const Agent& agent) {
    return agents_.put(agent);
}

std::int64_t LocalIdentity::countAgents() {
    return agents_.count();
}

std::vector<Membership> LocalIdentity::listOrgsOfAgent(const std::string& agentId) {
    return orgs_.listOrgsOfAgent(agentId);
}

MembershipPage LocalIdentity::orgsOfAgentPageAfter(const std::string& agentId,
                                                   const std::string& afterOrgId,
                                                   std::int64_t limit,
                                                   MembershipStatusFilter filter) {
    std::optional<MemberStatus> status;
    if (filter == MembershipStatusFilter::ActiveOnly) status = MemberStatus::ACTIVE;
    if (filter == MembershipStatusFilter::PendingOnly) status = MemberStatus::PENDING;
    const auto admit = [&status](const Membership& m) { return !status || m.status == *status; };
    MembershipPage page;
    page.items = orgs_.listOrgsOfAgentAfter(agentId, afterOrgId, limit, admit);
    if (static_cast<std::int64_t>(page.items.size()) == limit) {
        page.nextOrgId = page.items.back().org_id;
    }
    return page;
}

void LocalIdentity::recordMembershipLink(rocksdb::WriteBatch& batch, const Membership& m) {
    // putMembership пишет membership и agent_orgs одним батчем — пара атомарна.
    orgs_.putMembership(batch, m);
}

void LocalIdentity::removeMembershipLink(rocksdb::WriteBatch& batch, const std::string& orgId,
                                         const std::string& agentId) {
    orgs_.deleteMembership(batch, orgId, agentId);
}

void LocalEventBus::subscribeAllOrgs(const std::vector<std::string>& orgIds,
                                     const std::string& agentId,
                                     drogon::ResponseStreamPtr stream) {
    hub_.registerStreams(orgIds, agentId, std::move(stream));
}

void LocalEventBus::registerKeepAlive(drogon::ResponseStreamPtr stream) {
    hub_.registerKeepAlive(std::move(stream));
}

void LocalEventBus::deliver(const SseEvent& event) {
    hub_.deliver(event);
}

void LocalEventBus::heartbeat() {
    hub_.heartbeat();
}

void LocalEventBus::shutdownAll() {
    hub_.shutdownAll();
}

std::size_t LocalEventBus::connectionCount() {
    return hub_.connectionCount();
}

}  // namespace voterpool::scaling
