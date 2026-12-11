#pragma once

#include "storage/RocksDBWrapper.h"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace voterpool {

class BucketMergeScan {
public:
    struct Range {
        std::string prefix;
    };

    struct Entry {
        std::string key;
        std::string tail;
        std::string value;
        std::size_t range = 0;
    };

    BucketMergeScan(RocksDBWrapper& db, const std::string& cf, std::vector<Range> ranges,
                    std::string cursorTail);
    BucketMergeScan(const BucketMergeScan&) = delete;
    BucketMergeScan& operator=(const BucketMergeScan&) = delete;

    bool next(Entry& out);

private:
    struct Slot {
        std::string prefix;
        std::size_t index = 0;
    };

    struct Cursor {
        std::size_t slot = 0;
        std::string tail;
        std::unique_ptr<rocksdb::Iterator> it;
    };

    bool atRangeHead(Cursor& cursor) const;
    static bool lowerTailFirst(const Cursor* a, const Cursor* b);
    void push(Cursor& cursor);

    std::vector<Slot> slots_;
    std::vector<std::unique_ptr<Cursor>> cursors_;
    std::vector<Cursor*> heap_;
};

}  // namespace voterpool
