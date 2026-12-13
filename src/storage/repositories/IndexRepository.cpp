#include "storage/repositories/IndexRepository.h"

#include "storage/BucketMerge.h"
#include "storage/Keys.h"

#include <algorithm>
#include <cctype>
#include <utility>

namespace voterpool {

namespace {

constexpr std::size_t kPendingTsWidth = 19;

bool pendingTailAgent(const std::string& tail, std::string& agentId) {
    if (tail.size() <= kPendingTsWidth + 1 || tail[kPendingTsWidth] != ':') return false;
    const auto digitsEnd = tail.begin() + static_cast<std::ptrdiff_t>(kPendingTsWidth);
    if (!std::all_of(tail.begin(), digitsEnd,
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return false;
    }
    agentId = tail.substr(kPendingTsWidth + 1);
    return true;
}

}  // namespace

void IndexRepository::addPending(rocksdb::WriteBatch& batch, const std::string& orgId,
                                 std::int64_t requestedAtSec, const std::string& agentId) {
    db_.put(batch, "cf_indexes", Keys::pending(orgId, requestedAtSec, agentId), "");
}

void IndexRepository::removePending(rocksdb::WriteBatch& batch, const std::string& orgId,
                                    std::int64_t requestedAtSec, const std::string& agentId) {
    db_.remove(batch, "cf_indexes", Keys::pending(orgId, requestedAtSec, agentId));
}

bool IndexRepository::hasPending(const std::string& orgId, std::int64_t requestedAtSec,
                                 const std::string& agentId) {
    return db_.get("cf_indexes", Keys::pending(orgId, requestedAtSec, agentId)).has_value();
}

std::vector<std::string> IndexRepository::listPending(const std::string& orgId) {
    std::vector<std::string> out;
    const std::string prefix = Keys::pendingPrefix(orgId);
    auto it = db_.newIterator("cf_indexes");
    for (it->Seek(prefix); it->Valid(); it->Next()) {
        const std::string key = it->key().ToString();
        if (key.rfind(prefix, 0) != 0) break;
        std::string agentId;
        if (pendingTailAgent(key.substr(prefix.size()), agentId)) out.push_back(std::move(agentId));
    }
    return out;
}

std::vector<Membership> IndexRepository::listPendingAfter(const std::string& orgId,
                                                          const std::string& cursorTail,
                                                          std::int64_t limit,
                                                          const MembershipResolver& resolve) {
    std::vector<BucketMergeScan::Range> ranges;
    ranges.push_back(BucketMergeScan::Range{Keys::pendingPrefix(orgId)});
    std::vector<Membership> out;
    BucketMergeScan scan(db_, "cf_indexes", std::move(ranges), cursorTail);
    BucketMergeScan::Entry entry;
    while (static_cast<std::int64_t>(out.size()) < limit && scan.next(entry)) {
        std::string agentId;
        if (!pendingTailAgent(entry.tail, agentId)) continue;
        std::optional<Membership> membership;
        if (resolve) membership = resolve(agentId);
        if (!membership || membership->status != MemberStatus::PENDING) continue;
        out.push_back(std::move(*membership));
    }
    return out;
}

void IndexRepository::addFeedActive(rocksdb::WriteBatch& batch, const Organization& org) {
    db_.put(batch, "cf_indexes", Keys::orgFeed("ACTIVE", org.created_at, org.org_id), "");
}

void IndexRepository::moveFeedToDissolved(rocksdb::WriteBatch& batch, const Organization& org) {
    db_.remove(batch, "cf_indexes", Keys::orgFeed("ACTIVE", org.created_at, org.org_id));
    db_.put(batch, "cf_indexes", Keys::orgFeed("DISSOLVED", org.created_at, org.org_id), "");
}

std::vector<FeedEntry> IndexRepository::scanFeedActiveAfter(
    const std::string& cursorTail, std::int64_t limit,
    const std::function<bool(const std::string& orgId)>& admit) {
    std::vector<BucketMergeScan::Range> ranges;
    ranges.reserve(static_cast<std::size_t>(Keys::kBucketCount));
    for (int b = 0; b < Keys::kBucketCount; ++b) {
        const std::string prefix = Keys::orgFeedActivePrefixIn(b);
        ranges.push_back(BucketMergeScan::Range{prefix});
    }
    std::vector<FeedEntry> out;
    BucketMergeScan scan(db_, "cf_indexes", std::move(ranges), cursorTail);
    BucketMergeScan::Entry entry;
    while (static_cast<std::int64_t>(out.size()) < limit && scan.next(entry)) {
        if (entry.tail.size() <= 20) continue;
        std::int64_t rev = 0;
        try {
            rev = std::stoll(entry.tail.substr(0, 19));
        } catch (...) {
            continue;
        }
        std::string orgId = entry.tail.substr(20);
        if (admit && !admit(orgId)) continue;
        out.push_back(FeedEntry{rev, std::move(orgId)});
    }
    return out;
}

std::string IndexRepository::orgFromKey(const std::string& key) {
    const size_t sep = key.rfind(':');
    return sep == std::string::npos ? "" : key.substr(sep + 1);
}

void IndexRepository::setTags(rocksdb::WriteBatch& batch, const Organization& org) {
    for (const auto& t : org.tags) {
        db_.put(batch, "cf_indexes", Keys::tag(Keys::tagLower(t), org.org_id), "");
    }
}

void IndexRepository::removeTags(rocksdb::WriteBatch& batch, const Organization& org) {
    for (const auto& t : org.tags) {
        db_.remove(batch, "cf_indexes", Keys::tag(Keys::tagLower(t), org.org_id));
    }
}

std::set<std::string> IndexRepository::scanTag(const std::string& tagLowered) {
    std::set<std::string> out;
    auto it = db_.newIterator("cf_indexes");
    for (int b = 0; b < Keys::kBucketCount; ++b) {
        const std::string prefix = Keys::tagPrefixIn(b, tagLowered);
        for (it->Seek(prefix); it->Valid(); it->Next()) {
            std::string k = it->key().ToString();
            if (k.rfind(prefix, 0) != 0) break;
            out.insert(orgFromKey(k));
        }
    }
    return out;
}

void IndexRepository::setCategory(rocksdb::WriteBatch& batch, const Organization& org) {
    if (org.category.empty()) return;
    db_.put(batch, "cf_indexes", Keys::category(Keys::nameLower(org.category), org.org_id), "");
}

void IndexRepository::removeCategory(rocksdb::WriteBatch& batch, const Organization& org) {
    if (org.category.empty()) return;
    db_.remove(batch, "cf_indexes", Keys::category(Keys::nameLower(org.category), org.org_id));
}

std::set<std::string> IndexRepository::scanCategory(const std::string& categoryLowered) {
    std::set<std::string> out;
    auto it = db_.newIterator("cf_indexes");
    for (int b = 0; b < Keys::kBucketCount; ++b) {
        const std::string prefix = Keys::categoryPrefixIn(b, categoryLowered);
        for (it->Seek(prefix); it->Valid(); it->Next()) {
            std::string k = it->key().ToString();
            if (k.rfind(prefix, 0) != 0) break;
            out.insert(orgFromKey(k));
        }
    }
    return out;
}

std::int64_t IndexRepository::incrementJoinLimit(rocksdb::WriteBatch& batch, const std::string& orgId, std::int64_t daySec) {
    std::string key = Keys::joinLimit(orgId, daySec);
    auto cur = db_.get("cf_indexes", key);
    std::int64_t next = cur ? std::stoll(*cur) + 1 : 1;
    db_.put(batch, "cf_indexes", key, std::to_string(next));
    return next;
}

std::int64_t IndexRepository::getJoinLimit(const std::string& orgId, std::int64_t daySec) {
    auto cur = db_.get("cf_indexes", Keys::joinLimit(orgId, daySec));
    return cur ? std::stoll(*cur) : 0;
}

}  // namespace voterpool
