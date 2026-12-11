#include "storage/BucketMerge.h"

#include <algorithm>
#include <utility>

namespace voterpool {

namespace {

bool hasPrefix(const rocksdb::Slice& key, const std::string& prefix) {
    return key.starts_with(rocksdb::Slice(prefix));
}

}  // namespace

BucketMergeScan::BucketMergeScan(RocksDBWrapper& db, const std::string& cf, std::vector<Range> ranges,
                                 std::string cursorTail) {
    slots_.reserve(ranges.size());
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        slots_.push_back(Slot{std::move(ranges[i].prefix), i});
    }
    std::sort(slots_.begin(), slots_.end(), [](const Slot& a, const Slot& b) { return a.prefix < b.prefix; });
    cursors_.reserve(slots_.size());
    heap_.reserve(slots_.size());

    std::unique_ptr<rocksdb::Iterator> probe;
    bool landed = false;
    for (std::size_t s = 0; s < slots_.size(); ++s) {
        const std::string seekKey = slots_[s].prefix + cursorTail;
        if (!landed || rocksdb::Slice(seekKey).compare(probe->key()) > 0) {
            if (!landed) probe = db.newIterator(cf);
            probe->Seek(seekKey);
            landed = true;
        }
        if (probe->Valid() && !cursorTail.empty() &&
            probe->key().compare(rocksdb::Slice(seekKey)) == 0) {
            probe->Next();
        }
        if (!probe->Valid()) break;
        if (!hasPrefix(probe->key(), slots_[s].prefix)) continue;
        auto cursor = std::make_unique<Cursor>();
        cursor->slot = s;
        cursor->it = std::move(probe);
        landed = false;
        atRangeHead(*cursor);
        push(*cursor);
        cursors_.push_back(std::move(cursor));
    }
    std::make_heap(heap_.begin(), heap_.end(), lowerTailFirst);
}

bool BucketMergeScan::atRangeHead(Cursor& cursor) const {
    if (!cursor.it->Valid()) return false;
    const std::string& prefix = slots_[cursor.slot].prefix;
    const rocksdb::Slice key = cursor.it->key();
    if (!hasPrefix(key, prefix)) return false;
    cursor.tail.assign(key.data() + prefix.size(), key.size() - prefix.size());
    return true;
}

bool BucketMergeScan::lowerTailFirst(const Cursor* a, const Cursor* b) {
    return b->tail < a->tail;
}

void BucketMergeScan::push(Cursor& cursor) {
    heap_.push_back(&cursor);
    std::push_heap(heap_.begin(), heap_.end(), lowerTailFirst);
}

bool BucketMergeScan::next(Entry& out) {
    if (heap_.empty()) return false;
    std::pop_heap(heap_.begin(), heap_.end(), lowerTailFirst);
    Cursor* cursor = heap_.back();
    heap_.pop_back();
    out.key = cursor->it->key().ToString();
    out.tail = cursor->tail;
    out.value = cursor->it->value().ToString();
    out.range = slots_[cursor->slot].index;
    cursor->it->Next();
    if (atRangeHead(*cursor)) push(*cursor);
    return true;
}

}  // namespace voterpool
