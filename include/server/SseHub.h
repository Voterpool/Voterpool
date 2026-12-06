#pragma once

#include "domain/Vote.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace drogon {
class HttpResponse;
using HttpResponsePtr = std::shared_ptr<HttpResponse>;
class ResponseStream;
using ResponseStreamPtr = std::unique_ptr<ResponseStream>;
}  // namespace drogon

namespace voterpool {

class SseHub {
public:
    struct StreamSlot {
        std::shared_ptr<drogon::ResponseStream> stream;
    };
    using StreamHolder = std::shared_ptr<StreamSlot>;

    void registerStreams(const std::vector<std::string>& orgIds, const std::string& agentId,
                         drogon::ResponseStreamPtr stream);

    void registerKeepAlive(drogon::ResponseStreamPtr stream);

    void deliver(const SseEvent& event);
    void setRecordingForTests(bool enabled) { recording_.store(enabled, std::memory_order_relaxed); }
    // Тестовый доступ к истории доставки (прецедент dispatchToolForTests).
    std::vector<SseEvent> eventsForTests() const;
    void heartbeat();
    void shutdownAll();
    size_t connectionCount();

private:
    struct Subscriber {
        StreamHolder holder;
        std::string agentId;
        uint64_t id;
    };

    // Диагностика: тип и возраст потока в логах heartbeat/закрытия.
    struct Conn {
        StreamHolder holder;
        const char* kind;  // "events" | "keepalive"
        std::chrono::steady_clock::time_point opened;
    };

    bool sendFrame(const StreamHolder& holder, const std::string& eventType, const std::string& payloadJson);
    bool sendRaw(const StreamHolder& holder, const std::string& raw);

    void retire(const StreamHolder& holder);
    void pruneLocked();
    size_t connectionCountLocked() const { return allConnections_.size(); }
    static bool slotAlive(const StreamHolder& holder) { return holder && holder->stream; }

    std::mutex mutex_;
    mutable std::mutex recordMutex_;
    std::atomic<bool> recording_{false};
    std::vector<SseEvent> recordedForTests_;
    std::unordered_map<std::string, std::vector<Subscriber>> byOrg_;
    std::vector<std::pair<uint64_t, Conn>> allConnections_;
    uint64_t nextId_ = 1;
};

}  // namespace voterpool
