#pragma once

#include "scaling/BucketResolver.h"
#include "server/AppContext.h"
#include "storage/Codec.h"
#include "storage/Keys.h"

#include <cstdint>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include <json/json.h>
#include <rocksdb/write_batch.h>

namespace voterpool::testing {

struct FeedCatalogOrg {
    std::string orgId;
    std::string name;
    std::vector<std::string> tags;
    std::string category;
    OrgType type = OrgType::OPEN;
    std::int64_t createdAtSec = 0;
};

inline std::string boundaryOrgId(const std::string& vectorsPath, int bucket) {
    std::ifstream in(vectorsPath);
    Json::Value root;
    Json::CharReaderBuilder rb;
    std::string errs;
    if (!Json::parseFromStream(rb, in, &root, &errs)) return {};
    for (const auto& v : root["vectors"]) {
        if (v["bucket"].asInt() == bucket && v.isMember("boundary") && v["boundary"].asBool()) {
            return v["org_id"].asString();
        }
    }
    return {};
}

inline std::vector<std::string> catalogIds(std::size_t total) {
    std::set<std::string> unique;
    std::vector<std::string> ids;
    const auto tryAdd = [&](const std::int64_t n) {
        const std::string id = "feed-" + std::to_string(n);
        if (unique.insert(id).second) ids.push_back(id);
    };
    std::vector<std::size_t> perBucket(static_cast<std::size_t>(scaling::kBucketCount), 0);
    std::size_t covered = 0;
    for (std::int64_t n = 0; covered < perBucket.size() && ids.size() < total; ++n) {
        const std::string id = "feed-" + std::to_string(n);
        const std::size_t bucket = static_cast<std::size_t>(scaling::bucketFor(id));
        if (perBucket[bucket] != 0) continue;
        perBucket[bucket] = 1;
        ++covered;
        tryAdd(n);
    }
    for (std::int64_t n = 0; ids.size() < total; ++n) tryAdd(n);
    return ids;
}

inline void seedFeedCatalogOrg(AppContext& app, rocksdb::WriteBatch& batch, const FeedCatalogOrg& entry) {
    Organization org;
    org.org_id = entry.orgId;
    org.name = entry.name;
    org.short_description = "feed catalog";
    org.tags = entry.tags;
    org.category = entry.category;
    org.type = entry.type;
    org.created_at = entry.createdAtSec;
    org.updated_at = entry.createdAtSec;
    app.orgs->put(batch, org);
    app.indexes->addFeedActive(batch, org);
    app.indexes->setTags(batch, org);
    app.indexes->setCategory(batch, org);
    app.directory->indexOrg(org.org_id, Keys::nameLower(org.name));
}

inline bool seedFeedCatalog(AppContext& app, const std::vector<FeedCatalogOrg>& orgs) {
    rocksdb::WriteBatch batch;
    std::size_t batched = 0;
    for (const auto& entry : orgs) {
        seedFeedCatalogOrg(app, batch, entry);
        if (++batched == 1000) {
            if (!app.db->commit(batch)) return false;
            batch.Clear();
            batched = 0;
        }
    }
    return batched == 0 || app.db->commit(batch);
}

inline std::vector<FeedCatalogOrg> spreadCatalog(std::size_t total, std::int64_t baseTs) {
    std::vector<FeedCatalogOrg> orgs;
    const std::vector<std::string> ids = catalogIds(total);
    for (std::size_t i = 0; i < ids.size(); ++i) {
        orgs.push_back(FeedCatalogOrg{ids[i], "catalog org " + std::to_string(i), {}, "", OrgType::OPEN,
                                      baseTs + static_cast<std::int64_t>(i)});
    }
    return orgs;
}

}  // namespace voterpool::testing
