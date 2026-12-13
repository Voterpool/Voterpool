#include "common/FeedCatalog.h"
#include "core/CryptoUtil.h"
#include "server/AppContext.h"
#include "storage/Keys.h"
#include "storage/SchemaVersion.h"
#include "tests/common/Scenario.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace voterpool;
using namespace voterpool::testing;

namespace {

// Пишет v1-базу с двумя валидными и одной битой записью.
void writeRawV1DbWithCorruptRecord(const std::string& dir, std::vector<std::string>& validKeys,
                                   std::string& corruptKey) {
    StorageConfig cfg;
    cfg.path = dir;
    RocksDBWrapper db(cfg);
    ASSERT_TRUE(db.open());
    rocksdb::WriteBatch batch;
    db.put(batch, "default", kSchemaVersionKey, "1");
    for (int i = 0; i < 2; ++i) {
        Json::Value legacy;
        legacy["proposal_id"] = generateUuidV4();
        legacy["org_id"] = generateUuidV4();
        legacy["creator_id"] = generateUuidV4();
        legacy["title"] = i == 0 ? "valid one" : "valid two";
        legacy["type"] = "STANDARD";
        legacy["status"] = "ACTIVE";
        legacy["created_at"] = 1700000000;
        legacy["expires_at"] = 1700000600;
        legacy["yes_power"] = 0.0;
        legacy["no_power"] = 0.0;
        legacy["abstain_power"] = 0.0;
        legacy["voters_count"] = 0;
        legacy["total_voting_power_at_creation"] = 10.0 + i;
        std::string key = Keys::proposal(legacy["org_id"].asString(), legacy["proposal_id"].asString());
        db.put(batch, "cf_proposals", key, Codec::dump(legacy));
        validKeys.push_back(key);
    }
    corruptKey = Keys::proposal(generateUuidV4(), generateUuidV4());
    db.put(batch, "cf_proposals", corruptKey, "{not-valid-json!!");
    ASSERT_TRUE(db.commit(batch));
    db.close();
}

std::optional<Json::Value> readProposal(RocksDBWrapper& db, const std::string& key) {
    auto v = db.get("cf_proposals", key);
    if (!v) return std::nullopt;
    return Codec::parse(*v);
}

int schemaVersionOnDisk(const std::string& dir) {
    StorageConfig cfg;
    cfg.path = dir;
    RocksDBWrapper db(cfg);
    if (!db.open()) return -1;
    int v = -1;
    if (auto raw = db.get("default", kSchemaVersionKey)) v = std::stoi(*raw);
    db.close();
    return v;
}

// Фейлящийся старт без Harness: его деструктор удаляет директорию с данными.
void initAppContextExpectThrow(const AppConfig& cfg) {
    AppContext ctx;
    ctx.config = cfg;
    EXPECT_THROW(ctx.init(nullptr), std::runtime_error);
}

}  // namespace

TEST(Migration, FreshDatabaseInitializedAtCurrentVersion) {
    auto h = Harness::create();
    auto v = h->app->db->get("default", kSchemaVersionKey);
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(std::stoi(*v), VOTERPOOL_SCHEMA_VERSION);
}

TEST(Migration, V1RecordsBackfilledAndUnknownFieldsPreserved) {
    std::string dir = tempDbDir();

    // v1-запись с неизвестным полем, без config_at_creation.
    StorageConfig rawCfg;
    rawCfg.path = dir;
    RocksDBWrapper db(rawCfg);
    ASSERT_TRUE(db.open());
    rocksdb::WriteBatch batch;
    db.put(batch, "default", kSchemaVersionKey, "1");
    Json::Value legacy;
    legacy["proposal_id"] = generateUuidV4();
    legacy["org_id"] = generateUuidV4();
    legacy["creator_id"] = generateUuidV4();
    legacy["title"] = "legacy proposal";
    legacy["type"] = "STANDARD";
    legacy["status"] = "ACTIVE";
    legacy["created_at"] = 1700000000;
    legacy["expires_at"] = 1700000600;
    legacy["yes_power"] = 0.0;
    legacy["no_power"] = 0.0;
    legacy["abstain_power"] = 0.0;
    legacy["voters_count"] = 0;
    legacy["total_voting_power_at_creation"] = 10.0;
    legacy["future_field"] = "keep-me";
    db.put(batch, "cf_proposals", Keys::proposal(legacy["org_id"].asString(), legacy["proposal_id"].asString()),
           Codec::dump(legacy));
    ASSERT_TRUE(db.commit(batch));
    db.close();

    AppConfig cfg;
    cfg.storage.path = dir;
    auto h = Harness::create(cfg);

    auto it = h->app->db->newIterator("cf_proposals");
    it->SeekToFirst();
    ASSERT_TRUE(it->Valid());
    auto json = Codec::parse(it->value().ToString());
    ASSERT_TRUE(json.has_value());
    EXPECT_TRUE(json->isMember("config_at_creation"));
    EXPECT_EQ((*json)["future_field"].asString(), "keep-me");

    auto version = h->app->db->get("default", kSchemaVersionKey);
    EXPECT_EQ(std::stoi(*version), VOTERPOOL_SCHEMA_VERSION);
}

TEST(Migration, NewerSchemaThanBinaryIsFatal) {
    std::string dir = tempDbDir();
    {
        StorageConfig cfg;
        cfg.path = dir;
        RocksDBWrapper db(cfg);
        ASSERT_TRUE(db.open());
        rocksdb::WriteBatch batch;
        db.put(batch, "default", kSchemaVersionKey, std::to_string(VOTERPOOL_SCHEMA_VERSION + 5));
        ASSERT_TRUE(db.commit(batch));
        db.close();
    }
    StorageConfig cfg;
    cfg.path = dir;
    RocksDBWrapper db(cfg);
    ASSERT_TRUE(db.open());
    SchemaManager schema(db);
    EXPECT_EQ(schema.run(), SchemaGateResult::kFatalNewerSchema);
    db.close();
    std::filesystem::remove_all(dir);
}

TEST(Migration, CorruptRecordAbortsMigrationWithoutWrites) {
    std::string dir = tempDbDir();
    std::vector<std::string> validKeys;
    std::string corruptKey;
    writeRawV1DbWithCorruptRecord(dir, validKeys, corruptKey);

    StorageConfig cfg;
    cfg.path = dir;
    RocksDBWrapper db(cfg);
    ASSERT_TRUE(db.open());
    SchemaManager schema(db);
    EXPECT_EQ(schema.run(), SchemaGateResult::kError);

    // Версия не повышена, диск не тронут: соседние записи без нового поля,
    // битая запись — в исходных байтах.
    auto version = db.get("default", kSchemaVersionKey);
    ASSERT_TRUE(version.has_value());
    EXPECT_EQ(std::stoi(*version), 1);

    for (const auto& key : validKeys) {
        auto json = readProposal(db, key);
        ASSERT_TRUE(json.has_value()) << key;
        EXPECT_FALSE(json->isMember("config_at_creation")) << "disk must stay untouched: " << key;
    }
    auto raw = db.get("cf_proposals", corruptKey);
    ASSERT_TRUE(raw.has_value());
    EXPECT_EQ(*raw, "{not-valid-json!!");
    db.close();
}

TEST(Migration, InitThrowsOnMigrationError) {
    std::string dir = tempDbDir();
    std::vector<std::string> validKeys;
    std::string corruptKey;
    writeRawV1DbWithCorruptRecord(dir, validKeys, corruptKey);

    AppConfig cfg;
    cfg.storage.path = dir;
    DbHealth::instance().reset();
    initAppContextExpectThrow(cfg);
    DbHealth::instance().reset();

    // Старт фатален: версия на диске осталась 1.
    EXPECT_EQ(schemaVersionOnDisk(dir), 1);
    std::filesystem::remove_all(dir);
}

TEST(Migration, RestartAfterFixingCorruptionCompletesMigration) {
    std::string dir = tempDbDir();
    std::vector<std::string> validKeys;
    std::string corruptKey;
    writeRawV1DbWithCorruptRecord(dir, validKeys, corruptKey);

    // Первый старт падает фатально (без Harness — см. InitThrowsOnMigrationError).
    AppConfig cfgFirst;
    cfgFirst.storage.path = dir;
    DbHealth::instance().reset();
    initAppContextExpectThrow(cfgFirst);
    DbHealth::instance().reset();

    // Оператор удаляет битую запись (после разбора/восстановления из checkpoint).
    {
        StorageConfig rawCfg;
        rawCfg.path = dir;
        RocksDBWrapper raw(rawCfg);
        ASSERT_TRUE(raw.open());
        rocksdb::WriteBatch batch;
        raw.remove(batch, "cf_proposals", corruptKey);
        ASSERT_TRUE(raw.commit(batch));
        raw.close();
    }

    // Повторный старт (Harness): миграция выполняется заново и завершается.
    AppConfig cfgSecond;
    cfgSecond.storage.path = dir;
    auto h = Harness::create(cfgSecond);
    ASSERT_NE(h->app->db, nullptr);

    // Уже преобразованные записи мигрированы ровно один раз, дефолты на месте.
    for (const auto& key : validKeys) {
        auto json = readProposal(*h->app->db, key);
        ASSERT_TRUE(json.has_value()) << key;
        ASSERT_TRUE(json->isMember("config_at_creation")) << key;
        EXPECT_EQ((*json)["config_at_creation"]["consensus_model"].asString(), "MAJORITY");
        EXPECT_EQ((*json)["config_at_creation"]["quorum_percentage"].asInt(), 51);
    }
    auto version = h->app->db->get("default", kSchemaVersionKey);
    ASSERT_TRUE(version.has_value());
    EXPECT_EQ(std::stoi(*version), VOTERPOOL_SCHEMA_VERSION);
}

namespace {

const std::string kVectorsPath = std::string(VOTERPOOL_FIXTURES_DIR) + "/bucket_vectors.json";

std::string boundaryOrgId(int bucket) {
    return voterpool::testing::boundaryOrgId(kVectorsPath, bucket);
}

struct SeededProposal {
    std::string orgId;
    std::string proposalId;
    ProposalStatus status = ProposalStatus::ACTIVE;
    std::int64_t createdAt = 0;
};

using RawRecords = std::vector<std::pair<std::string, std::string>>;
using DbDump = std::map<std::string, std::string>;

std::string serializedProposal(const SeededProposal& s) {
    Proposal p;
    p.proposal_id = s.proposalId;
    p.org_id = s.orgId;
    p.creator_id = "creator-of-" + s.proposalId;
    p.title = "seed " + s.proposalId;
    p.description = "seeded proposal";
    p.status = s.status;
    p.created_at = s.createdAt;
    p.expires_at = s.createdAt + 600;
    p.updated_at = s.createdAt;
    p.config_at_creation.consensus_model = ConsensusModel::MAJORITY;
    p.config_at_creation.voting_duration_sec = 600;
    p.config_at_creation.power_distribution = PowerDistribution::EQUAL;
    return Codec::serializeProposal(p);
}

std::string proposalKey(const SeededProposal& s) {
    return Keys::proposal(s.orgId, s.proposalId);
}

std::string feedKey(const SeededProposal& s) {
    return Keys::proposalFeed(s.orgId, toString(s.status), s.createdAt, s.proposalId);
}

std::vector<SeededProposal> fourStatusesPerBoundaryOrg() {
    const ProposalStatus statuses[] = {ProposalStatus::ACTIVE, ProposalStatus::PASSED,
                                       ProposalStatus::REJECTED, ProposalStatus::EXPIRED};
    std::vector<SeededProposal> out;
    std::int64_t ts = 1700000000;
    for (const int bucket : {0, 255}) {
        for (const ProposalStatus status : statuses) {
            out.push_back(SeededProposal{boundaryOrgId(bucket), generateUuidV4(), status, ts});
            ++ts;
        }
    }
    return out;
}

std::vector<SeededProposal> bulkActive(std::size_t total) {
    std::vector<SeededProposal> out;
    const std::string orgs[] = {boundaryOrgId(0), boundaryOrgId(255)};
    for (std::size_t i = 0; i < total; ++i) {
        out.push_back(SeededProposal{orgs[i % 2], generateUuidV4(), ProposalStatus::ACTIVE,
                                     1700000000 + static_cast<std::int64_t>(i)});
    }
    return out;
}

RawRecords v3Records(const std::vector<SeededProposal>& proposals,
                     const std::string& corruptValue = std::string()) {
    RawRecords out;
    for (const auto& s : proposals) out.emplace_back(proposalKey(s), serializedProposal(s));
    if (!corruptValue.empty()) {
        out.emplace_back(Keys::proposal(generateUuidV4(), generateUuidV4()), corruptValue);
    }
    return out;
}

void writeRawV3(const std::string& dir, const RawRecords& proposals) {
    StorageConfig cfg;
    cfg.path = dir;
    RocksDBWrapper db(cfg);
    ASSERT_TRUE(db.open());
    rocksdb::WriteBatch batch;
    db.put(batch, "default", kSchemaVersionKey, "3");
    for (const auto& [key, value] : proposals) db.put(batch, "cf_proposals", key, value);
    ASSERT_TRUE(db.commit(batch));
    db.close();
}

DbDump dumpDb(const std::string& dir) {
    StorageConfig cfg;
    cfg.path = dir;
    RocksDBWrapper db(cfg);
    DbDump out;
    if (!db.open()) {
        ADD_FAILURE() << "cannot open " << dir;
        return out;
    }
    for (const char* cf : RocksDBWrapper::kCfNames) {
        auto it = db.newIterator(cf);
        for (it->SeekToFirst(); it->Valid(); it->Next()) {
            out[std::string(cf) + '\x01' + it->key().ToString()] = it->value().ToString();
        }
    }
    db.close();
    return out;
}

std::set<std::string> feedKeys(const DbDump& dump) {
    std::set<std::string> out;
    for (const auto& [key, value] : dump) {
        if (key.find(":proposal_feed:") != std::string::npos) out.insert(key);
    }
    return out;
}

std::set<std::string> expectedFeedKeys(const std::vector<SeededProposal>& proposals) {
    std::set<std::string> out;
    for (const auto& s : proposals) out.insert(std::string("cf_indexes\x01") + feedKey(s));
    return out;
}

std::unique_ptr<AppContext> openAppAt(const std::string& dir) {
    DbHealth::instance().reset();
    AppConfig cfg;
    cfg.storage.path = dir;
    auto app = std::make_unique<AppContext>();
    app->config = cfg;
    static voterpool::MockClock clk(1700001000);
    app->init(&clk);
    return app;
}

std::string versionOnDisk(const DbDump& dump) {
    const auto it = dump.find(std::string("default\x01") + kSchemaVersionKey);
    return it == dump.end() ? std::string() : it->second;
}

std::string migrationMetricLine(const std::string& from, const std::string& to) {
    const std::string needle = "voterpool_schema_migration_records_total{from=\"" + from + "\",to=\"" +
                               to + "\"} ";
    const std::string body = MetricsRegistry::instance().expose();
    const std::size_t at = body.find(needle);
    if (at == std::string::npos) return "0";
    const std::size_t end = body.find('\n', at);
    return body.substr(at + needle.size(), end - at - needle.size());
}

}  // namespace

TEST(Migration, V3PopulatedDatabaseIndexedOncePerProposal) {
    const std::vector<SeededProposal> seed = fourStatusesPerBoundaryOrg();
    ASSERT_EQ(seed.size(), 8u);
    ASSERT_EQ(scaling::bucketFor(boundaryOrgId(0)), 0);
    ASSERT_EQ(scaling::bucketFor(boundaryOrgId(255)), 255);
    const std::string dir = tempDbDir();
    writeRawV3(dir, v3Records(seed));
    const DbDump before = dumpDb(dir);
    ASSERT_EQ(versionOnDisk(before), "3");

    MetricsRegistry::instance().resetForTests();
    auto app = openAppAt(dir);
    EXPECT_EQ(app->db->get("default", kSchemaVersionKey).value_or(""), "4");
    app.reset();

    const DbDump after = dumpDb(dir);
    EXPECT_EQ(versionOnDisk(after), "4");
    EXPECT_EQ(feedKeys(after), expectedFeedKeys(seed));
    for (const auto& s : seed) {
        const std::string key = std::string("cf_proposals\x01") + proposalKey(s);
        ASSERT_EQ(before.count(key), 1u);
        ASSERT_EQ(after.count(key), 1u) << key;
        EXPECT_EQ(after.at(key), before.at(key)) << key;
    }
    EXPECT_EQ(after.size(), before.size() + seed.size());
    EXPECT_EQ(migrationMetricLine("3", "4"), "8");
    std::filesystem::remove_all(dir);
}

TEST(Migration, V3ReopenIsNoOp) {
    const std::string dir = tempDbDir();
    writeRawV3(dir, v3Records(fourStatusesPerBoundaryOrg()));
    {
        auto app = openAppAt(dir);
    }
    const DbDump migrated = dumpDb(dir);
    ASSERT_EQ(versionOnDisk(migrated), "4");
    {
        auto app = openAppAt(dir);
    }
    EXPECT_EQ(dumpDb(dir), migrated);
    std::filesystem::remove_all(dir);
}

TEST(Migration, V3ResumeAfterFailedCommitMatchesReference) {
    const RawRecords records = v3Records(fourStatusesPerBoundaryOrg());
    const std::string dirFail = tempDbDir();
    const std::string dirRef = tempDbDir();
    writeRawV3(dirFail, records);
    writeRawV3(dirRef, records);
    {
        auto app = openAppAt(dirRef);
    }
    const DbDump reference = dumpDb(dirRef);

    {
        StorageConfig cfg;
        cfg.path = dirFail;
        RocksDBWrapper db(cfg);
        ASSERT_TRUE(db.open());
        int commits = 0;
        db.beforeCommitHook = [&commits] { return ++commits > 1 ? false : true; };
        SchemaManager mgr(db);
        EXPECT_EQ(mgr.run(), SchemaGateResult::kError);
        EXPECT_EQ(db.get("default", kSchemaVersionKey).value_or(""), "3");
        db.beforeCommitHook = nullptr;
        db.close();
    }
    EXPECT_EQ(versionOnDisk(dumpDb(dirFail)), "3");

    {
        StorageConfig cfg;
        cfg.path = dirFail;
        RocksDBWrapper db(cfg);
        ASSERT_TRUE(db.open());
        SchemaManager mgr(db);
        const auto gate = mgr.run();
        EXPECT_TRUE(gate == SchemaGateResult::kUpToDate || gate == SchemaGateResult::kMigrated)
            << "gate=" << static_cast<int>(gate);
        EXPECT_EQ(mgr.dbVersion(), VOTERPOOL_SCHEMA_VERSION);
        db.close();
    }
    EXPECT_EQ(dumpDb(dirFail), reference);

    {
        StorageConfig cfg;
        cfg.path = dirFail;
        RocksDBWrapper db(cfg);
        ASSERT_TRUE(db.open());
        SchemaManager mgr(db);
        EXPECT_EQ(mgr.run(), SchemaGateResult::kUpToDate);
        db.close();
    }
    EXPECT_EQ(dumpDb(dirFail), reference);
    std::filesystem::remove_all(dirFail);
    std::filesystem::remove_all(dirRef);
}

TEST(Migration, V3ResumeAfterFailedSecondBatchMatchesReference) {
    const std::vector<SeededProposal> seed = bulkActive(10001);
    const RawRecords records = v3Records(seed);
    const std::string dirFail = tempDbDir();
    const std::string dirRef = tempDbDir();
    writeRawV3(dirFail, records);
    writeRawV3(dirRef, records);
    {
        auto app = openAppAt(dirRef);
    }
    const DbDump reference = dumpDb(dirRef);
    ASSERT_EQ(feedKeys(reference).size(), seed.size());

    {
        StorageConfig cfg;
        cfg.path = dirFail;
        RocksDBWrapper db(cfg);
        ASSERT_TRUE(db.open());
        int commits = 0;
        db.beforeCommitHook = [&commits] { return ++commits > 1 ? false : true; };
        SchemaManager mgr(db);
        EXPECT_EQ(mgr.run(), SchemaGateResult::kError);
        db.beforeCommitHook = nullptr;
        db.close();
    }
    const DbDump partial = dumpDb(dirFail);
    EXPECT_EQ(versionOnDisk(partial), "3");
    EXPECT_EQ(feedKeys(partial).size(), 10000u);

    {
        StorageConfig cfg;
        cfg.path = dirFail;
        RocksDBWrapper db(cfg);
        ASSERT_TRUE(db.open());
        SchemaManager mgr(db);
        const auto gate = mgr.run();
        EXPECT_TRUE(gate == SchemaGateResult::kUpToDate || gate == SchemaGateResult::kMigrated)
            << "gate=" << static_cast<int>(gate);
        EXPECT_EQ(mgr.dbVersion(), VOTERPOOL_SCHEMA_VERSION);
        db.close();
    }
    EXPECT_EQ(dumpDb(dirFail), reference);
    std::filesystem::remove_all(dirFail);
    std::filesystem::remove_all(dirRef);
}

TEST(Migration, V3DryRunLeavesDatabaseUntouchedAndReportsCount) {
    const std::string dir = tempDbDir();
    writeRawV3(dir, v3Records(fourStatusesPerBoundaryOrg()));
    const DbDump before = dumpDb(dir);

    StorageConfig cfg;
    cfg.path = dir;
    RocksDBWrapper db(cfg);
    ASSERT_TRUE(db.open());
    SchemaManager mgr(db, /*dryRun=*/true);
    EXPECT_EQ(mgr.run(), SchemaGateResult::kUpToDate);
    ASSERT_EQ(mgr.dryRunReport().size(), 1u);
    EXPECT_EQ(mgr.dryRunReport()[0].first, "cf_proposals");
    EXPECT_EQ(mgr.dryRunReport()[0].second, 8);
    db.close();

    EXPECT_EQ(dumpDb(dir), before);
    std::filesystem::remove_all(dir);
}

TEST(Migration, V3CorruptProposalIsFatalBeforeWrites) {
    const std::string dir = tempDbDir();
    writeRawV3(dir, v3Records(fourStatusesPerBoundaryOrg(), "{not-valid-json!!"));
    const DbDump before = dumpDb(dir);

    {
        StorageConfig cfg;
        cfg.path = dir;
        RocksDBWrapper db(cfg);
        ASSERT_TRUE(db.open());
        SchemaManager mgr(db);
        EXPECT_EQ(mgr.run(), SchemaGateResult::kError);
        db.close();
    }
    EXPECT_EQ(dumpDb(dir), before);
    EXPECT_EQ(versionOnDisk(dumpDb(dir)), "3");
    EXPECT_TRUE(feedKeys(dumpDb(dir)).empty());

    AppConfig cfg;
    cfg.storage.path = dir;
    DbHealth::instance().reset();
    initAppContextExpectThrow(cfg);
    DbHealth::instance().reset();
    EXPECT_EQ(versionOnDisk(dumpDb(dir)), "3");
    std::filesystem::remove_all(dir);
}
