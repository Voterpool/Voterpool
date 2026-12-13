#pragma once

#include "core/IClock.h"
#include "domain/Proposal.h"
#include "storage/Codec.h"
#include "storage/RocksDBWrapper.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace voterpool {

class ProposalRepository {
public:
    explicit ProposalRepository(RocksDBWrapper& db, IClock& clock) : db_(db), clock_(clock) {}

    void put(rocksdb::WriteBatch& batch, const Proposal& p);
    bool put(const Proposal& p);
    std::optional<Proposal> get(const std::string& orgId, const std::string& proposalId);
    void remove(rocksdb::WriteBatch& batch, const std::string& orgId, const std::string& proposalId);
    std::vector<Proposal> listByOrg(const std::string& orgId);
    std::vector<Proposal> listByOrgAfter(const std::string& orgId,
                                         const std::vector<ProposalStatus>& statuses,
                                         const std::string& cursorTail, std::int64_t limit,
                                         const std::function<bool(const Proposal&)>& admit);
    std::vector<Proposal> listByOrgAll();

    void addActiveIndex(rocksdb::WriteBatch& batch, const Proposal& p);
    void removeActiveIndex(rocksdb::WriteBatch& batch, const Proposal& p);
    void addFeedIndex(rocksdb::WriteBatch& batch, const Proposal& p);
    void moveFeedIndex(rocksdb::WriteBatch& batch, ProposalStatus previous, const Proposal& p);
    bool rebuildFeedIndex(std::size_t& restored);
    void addLookup(rocksdb::WriteBatch& batch, const Proposal& p);
    std::string lookupOrg(const std::string& proposalId);
    std::int64_t countActiveGauge() const { return activeCount_.load(std::memory_order_relaxed); }
    void adjustActiveCount(std::int64_t delta) { activeCount_.fetch_add(delta, std::memory_order_relaxed); }
    std::int64_t recountActive();

private:
    RocksDBWrapper& db_;
    IClock& clock_;
    std::atomic<std::int64_t> activeCount_{0};
};

}  // namespace voterpool
