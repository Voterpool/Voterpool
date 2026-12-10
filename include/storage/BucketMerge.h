#pragma once

#include "storage/RocksDBWrapper.h"

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace voterpool {

std::string prefixEnd(const std::string& prefix);

class BucketMergeScan {
public:
    struct Range {
        std::string prefix;
        std::string upperBound;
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
    struct Cursor {
        std::size_t index = 0;
        std::size_t prefixSize = 0;
        std::string tail;
        std::unique_ptr<BoundedIterator> owner;
        rocksdb::Iterator* it = nullptr;
    };

    static bool lowerTailFirst(const Cursor* a, const Cursor* b);
    static bool position(Cursor& cursor);
    void push(Cursor& cursor);

    std::vector<std::unique_ptr<Cursor>> cursors_;
    std::vector<Cursor*> heap_;
};

}  // namespace voterpool
