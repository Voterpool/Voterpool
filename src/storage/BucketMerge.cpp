#include "storage/BucketMerge.h"

namespace voterpool {

std::string prefixEnd(const std::string& prefix) {
    std::string end = prefix;
    while (!end.empty() && static_cast<unsigned char>(end.back()) == 0xFF) end.pop_back();
    if (end.empty()) return end;
    end.back() = static_cast<char>(static_cast<unsigned char>(end.back()) + 1);
    return end;
}

BucketMergeScan::BucketMergeScan(RocksDBWrapper& db, const std::string& cf, std::vector<Range> ranges,
                                 std::string cursorTail)
    : cursors_(ranges.size()) {
    heap_.reserve(ranges.size());
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        auto cursor = std::make_unique<Cursor>();
        cursor->index = i;
        cursor->prefixSize = ranges[i].prefix.size();
        cursor->owner = db.newBoundedIterator(cf, ranges[i].upperBound);
        cursor->it = &cursor->owner->iter();
        const std::string seekKey = ranges[i].prefix + cursorTail;
        cursor->it->Seek(seekKey);
        if (cursor->it->Valid() && !cursorTail.empty() &&
            cursor->it->key().compare(rocksdb::Slice(seekKey)) == 0) {
            cursor->it->Next();
        }
        if (position(*cursor)) heap_.push_back(cursor.get());
        cursors_[i] = std::move(cursor);
    }
    std::make_heap(heap_.begin(), heap_.end(), lowerTailFirst);
}

bool BucketMergeScan::lowerTailFirst(const Cursor* a, const Cursor* b) {
    return b->tail < a->tail;
}

bool BucketMergeScan::position(Cursor& cursor) {
    if (!cursor.it->Valid()) return false;
    const rocksdb::Slice key = cursor.it->key();
    if (key.size() < cursor.prefixSize) return false;
    cursor.tail.assign(key.data() + cursor.prefixSize, key.size() - cursor.prefixSize);
    return true;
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
    out.range = cursor->index;
    cursor->it->Next();
    if (position(*cursor)) push(*cursor);
    return true;
}

}  // namespace voterpool
