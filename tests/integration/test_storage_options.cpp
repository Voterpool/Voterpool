#include "storage/RocksDBWrapper.h"
#include "tests/common/Harness.h"

#include <gtest/gtest.h>

#include <rocksdb/write_batch.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>

using namespace voterpool;

namespace {

void expectStorageOptions(const RocksDBWrapper& db, std::uint64_t writeBufferSize, int maxWriteBufferNumber,
                          std::uint64_t arenaBlockSize) {
    for (const char* name : RocksDBWrapper::kCfNames) {
        const rocksdb::Options opts = db.raw()->GetOptions(db.cf(name));
        EXPECT_EQ(opts.write_buffer_size, writeBufferSize) << name;
        EXPECT_EQ(opts.max_write_buffer_number, maxWriteBufferNumber) << name;
        EXPECT_EQ(opts.arena_block_size, arenaBlockSize) << name;
    }
}

}

TEST(StorageOptions, ColumnFamiliesFollowStorageConfigOnFreshAndReopenedDb) {
    StorageConfig cfg;
    cfg.path = voterpool::testing::tempDbDir();
    cfg.write_buffer_size = 8u * 1024 * 1024;
    cfg.max_write_buffer_number = 4;
    cfg.arena_block_size = 32u * 1024;

    {
        RocksDBWrapper db(cfg);
        ASSERT_TRUE(db.open());
        expectStorageOptions(db, 8u * 1024 * 1024, 4, 32u * 1024);
        rocksdb::WriteBatch batch;
        db.put(batch, "cf_proposals", "probe", "value");
        ASSERT_TRUE(db.commit(batch));
        db.close();
    }
    {
        RocksDBWrapper db(cfg);
        ASSERT_TRUE(db.open());
        SCOPED_TRACE("после переоткрытия");
        expectStorageOptions(db, 8u * 1024 * 1024, 4, 32u * 1024);
        EXPECT_EQ(db.get("cf_proposals", "probe").value_or(""), "value");
        db.close();
    }
    std::error_code ec;
    std::filesystem::remove_all(cfg.path, ec);
}

TEST(StorageOptions, ReopenAppliesChangedStorageConfig) {
    StorageConfig cfg;
    cfg.path = voterpool::testing::tempDbDir();
    {
        RocksDBWrapper db(cfg);
        ASSERT_TRUE(db.open());
        expectStorageOptions(db, cfg.write_buffer_size, cfg.max_write_buffer_number, cfg.arena_block_size);
        db.close();
    }
    cfg.write_buffer_size = 4u * 1024 * 1024;
    cfg.max_write_buffer_number = 3;
    cfg.arena_block_size = 16u * 1024;
    {
        RocksDBWrapper db(cfg);
        ASSERT_TRUE(db.open());
        expectStorageOptions(db, 4u * 1024 * 1024, 3, 16u * 1024);
        db.close();
    }
    std::error_code ec;
    std::filesystem::remove_all(cfg.path, ec);
}
