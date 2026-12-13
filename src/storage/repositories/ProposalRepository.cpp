#include "storage/repositories/ProposalRepository.h"

#include "storage/BucketMerge.h"
#include "storage/Keys.h"

namespace voterpool {

void ProposalRepository::put(rocksdb::WriteBatch& batch, const Proposal& p) {
    db_.put(batch, "cf_proposals", Keys::proposal(p.org_id, p.proposal_id), Codec::serializeProposal(p));
}

bool ProposalRepository::put(const Proposal& p) {
    rocksdb::WriteBatch batch;
    put(batch, p);
    return db_.commit(batch);
}

std::optional<Proposal> ProposalRepository::get(const std::string& orgId, const std::string& proposalId) {
    auto v = db_.get("cf_proposals", Keys::proposal(orgId, proposalId));
    if (!v) return std::nullopt;
    return Codec::deserializeProposal(*v);
}

std::vector<Proposal> ProposalRepository::listByOrgAll() {
    std::vector<Proposal> out;
    auto it = db_.newIterator("cf_proposals");
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
        auto p = Codec::deserializeProposal(it->value().ToString());
        if (p) out.push_back(std::move(*p));
    }
    return out;
}

void ProposalRepository::remove(rocksdb::WriteBatch& batch, const std::string& orgId, const std::string& proposalId) {
    db_.remove(batch, "cf_proposals", Keys::proposal(orgId, proposalId));
}

std::vector<Proposal> ProposalRepository::listByOrg(const std::string& orgId) {
    std::vector<Proposal> out;
    auto it = db_.newIterator("cf_proposals");
    for (it->Seek(Keys::proposalPrefix(orgId)); it->Valid(); it->Next()) {
        std::string k = it->key().ToString();
        if (k.rfind(Keys::proposalPrefix(orgId), 0) != 0) break;
        auto p = Codec::deserializeProposal(it->value().ToString());
        if (p) out.push_back(std::move(*p));
    }
    return out;
}

std::vector<Proposal> ProposalRepository::listByOrgAfter(
    const std::string& orgId, const std::vector<ProposalStatus>& statuses,
    const std::string& cursorTail, std::int64_t limit,
    const std::function<bool(const Proposal&)>& admit) {
    std::vector<BucketMergeScan::Range> ranges;
    ranges.reserve(statuses.size());
    for (const ProposalStatus status : statuses) {
        ranges.push_back(BucketMergeScan::Range{Keys::proposalFeedStatusPrefix(orgId, toString(status))});
    }
    std::vector<Proposal> out;
    BucketMergeScan scan(db_, "cf_indexes", std::move(ranges), cursorTail);
    BucketMergeScan::Entry entry;
    while (static_cast<std::int64_t>(out.size()) < limit && scan.next(entry)) {
        auto p = get(orgId, entry.tail.substr(entry.tail.find(':') + 1));
        if (!p) continue;
        if (admit && !admit(*p)) continue;
        out.push_back(std::move(*p));
    }
    return out;
}

void ProposalRepository::addActiveIndex(rocksdb::WriteBatch& batch, const Proposal& p) {
    db_.put(batch, "cf_indexes", Keys::activeProposal(p.org_id, p.expires_at, p.proposal_id), p.org_id);
}

void ProposalRepository::removeActiveIndex(rocksdb::WriteBatch& batch, const Proposal& p) {
    db_.remove(batch, "cf_indexes", Keys::activeProposal(p.org_id, p.expires_at, p.proposal_id));
}

void ProposalRepository::addFeedIndex(rocksdb::WriteBatch& batch, const Proposal& p) {
    db_.put(batch, "cf_indexes",
            Keys::proposalFeed(p.org_id, toString(p.status), p.created_at, p.proposal_id), "");
}

void ProposalRepository::moveFeedIndex(rocksdb::WriteBatch& batch, ProposalStatus previous,
                                       const Proposal& p) {
    if (previous == p.status) return;
    db_.remove(batch, "cf_indexes",
               Keys::proposalFeed(p.org_id, toString(previous), p.created_at, p.proposal_id));
    addFeedIndex(batch, p);
}

bool ProposalRepository::rebuildFeedIndex(std::size_t& restored) {
    std::vector<std::string> stale;
    auto it = db_.newIterator("cf_indexes");
    for (int b = 0; b < Keys::kBucketCount; ++b) {
        const std::string prefix = Keys::proposalFeedPrefixIn(b);
        for (it->Seek(prefix); it->Valid(); it->Next()) {
            std::string k = it->key().ToString();
            if (k.rfind(prefix, 0) != 0) break;
            stale.push_back(std::move(k));
        }
    }
    std::size_t built = 0;
    rocksdb::WriteBatch batch;
    for (const auto& k : stale) db_.remove(batch, "cf_indexes", k);
    for (const auto& p : listByOrgAll()) {
        addFeedIndex(batch, p);
        ++built;
    }
    if (!db_.commit(batch)) return false;
    restored = built;
    return true;
}

void ProposalRepository::addLookup(rocksdb::WriteBatch& batch, const Proposal& p) {
    db_.put(batch, "cf_indexes", Keys::proposalLookup(p.proposal_id), p.org_id);
}

std::string ProposalRepository::lookupOrg(const std::string& proposalId) {
    auto v = db_.get("cf_indexes", Keys::proposalLookup(proposalId));
    return v.value_or("");
}

std::int64_t ProposalRepository::recountActive() {
    std::int64_t n = 0;
    auto it = db_.newIterator("cf_proposals");
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
        auto p = Codec::deserializeProposal(it->value().ToString());
        if (p && p->status == ProposalStatus::ACTIVE) ++n;
    }
    activeCount_.store(n, std::memory_order_relaxed);
    return n;
}

}  // namespace voterpool
