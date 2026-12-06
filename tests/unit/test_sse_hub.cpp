#include "core/Metrics.h"
#include "server/SseHub.h"

#include <drogon/HttpResponse.h>
#include <trantor/net/AsyncStream.h>

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace voterpool;

namespace {

struct FakeStream : trantor::AsyncStream {
    std::atomic<int> sends{0};
    std::atomic<int> closes{0};
    std::atomic<bool> alive{true};

    bool send(const char*, size_t) override {
        sends.fetch_add(1);
        return alive.load();
    }
    void close() override {
        alive.store(false);
        closes.fetch_add(1);
    }
};

struct OwningStream : trantor::AsyncStream {
    std::shared_ptr<FakeStream> inner;
    explicit OwningStream(std::shared_ptr<FakeStream> f) : inner(std::move(f)) {}
    bool send(const char* data, size_t len) override { return inner->send(data, len); }
    void close() override { inner->close(); }
};

struct Handle {
    drogon::ResponseStreamPtr stream;
    std::shared_ptr<FakeStream> fake;
};

Handle makeStream() {
    auto fake = std::make_shared<FakeStream>();
    return {std::make_unique<drogon::ResponseStream>(std::make_unique<OwningStream>(fake)), fake};
}

std::int64_t sample(const std::string& prefix) {
    const std::string out = MetricsRegistry::instance().expose();
    const std::size_t pos = out.find("\n" + prefix + " ");
    if (pos == std::string::npos) return -1;
    return std::stoll(out.substr(pos + prefix.size() + 2));
}

class SseHubTest : public ::testing::Test {
protected:
    void SetUp() override { MetricsRegistry::instance().resetForTests(); }
};

}

TEST_F(SseHubTest, FailedEventWriteReleasesStream) {
    SseHub hub;
    Handle h = makeStream();
    hub.registerStreams({"org-a"}, "agent-1", std::move(h.stream));
    EXPECT_EQ(hub.connectionCount(), 1u);

    hub.deliver(SseEvent{"org-a", "proposal_created", "{}"});
    EXPECT_EQ(h.fake->sends.load(), 1);

    h.fake->alive = false;
    hub.deliver(SseEvent{"org-a", "vote_cast", "{}"});

    EXPECT_EQ(hub.connectionCount(), 0u) << "мёртвый поток освобождён при неудачной записи";
    EXPECT_EQ(h.fake->sends.load(), 3);
    EXPECT_EQ(h.fake->closes.load(), 1) << "ResponseStream закрыт ровно один раз";
    EXPECT_EQ(sample("voterpool_sse_connections"), 0);
    EXPECT_EQ(sample("voterpool_sse_write_failures_total{event_type=\"vote_cast\"}"), 1);
    EXPECT_EQ(sample("voterpool_sse_events_sent_total{event_type=\"proposal_created\"}"), 1);

    hub.deliver(SseEvent{"org-a", "vote_cast", "{}"});
    EXPECT_EQ(h.fake->sends.load(), 3) << "в мёртвый поток больше не пишут";
    EXPECT_EQ(sample("voterpool_sse_write_failures_total{event_type=\"vote_cast\"}"), 1);
}

TEST_F(SseHubTest, HeartbeatReleasesDeadKeepAliveStream) {
    SseHub hub;
    Handle h = makeStream();
    hub.registerKeepAlive(std::move(h.stream));
    hub.heartbeat();
    EXPECT_EQ(h.fake->sends.load(), 1);
    EXPECT_EQ(hub.connectionCount(), 1u);
    EXPECT_EQ(sample("voterpool_sse_connections"), 1);

    h.fake->alive = false;
    hub.heartbeat();

    EXPECT_EQ(hub.connectionCount(), 0u) << "keep-alive поток без событий освобождается heartbeat'ом";
    EXPECT_EQ(h.fake->closes.load(), 1);
    EXPECT_EQ(sample("voterpool_sse_connections"), 0)
        << "метрика уменьшается и для keep-alive потоков";
    EXPECT_EQ(sample("voterpool_sse_write_failures_total{event_type=\"keep-alive\"}"), 1);
}

TEST_F(SseHubTest, LiveStreamKeepsReceivingWhileOthersAreReleased) {
    SseHub hub;
    Handle a = makeStream();
    Handle b = makeStream();
    hub.registerStreams({"org-a", "org-b"}, "agent-a", std::move(a.stream));
    hub.registerStreams({"org-a"}, "agent-b", std::move(b.stream));

    hub.deliver(SseEvent{"org-a", "proposal_created", "{}"});
    b.fake->alive = false;
    hub.deliver(SseEvent{"org-a", "vote_cast", "{}"});
    hub.deliver(SseEvent{"org-b", "proposal_closed", "{}"});
    hub.deliver(SseEvent{"org-a", "vote_cast", "{}"});

    EXPECT_EQ(a.fake->sends.load(), 4) << "выживший поток получил все четыре события";
    EXPECT_EQ(a.fake->closes.load(), 0);
    EXPECT_EQ(b.fake->sends.load(), 3) << "после неудачи в b не пишут";
    EXPECT_EQ(b.fake->closes.load(), 1);
    EXPECT_EQ(hub.connectionCount(), 1u);
    EXPECT_EQ(sample("voterpool_sse_write_failures_total{event_type=\"vote_cast\"}"), 1)
        << "подписка b удалена из всех организаций";
    EXPECT_EQ(sample("voterpool_sse_events_sent_total{event_type=\"vote_cast\"}"), 2);
}

TEST_F(SseHubTest, ReconnectsDoNotAccumulateStreams) {
    SseHub hub;
    for (int i = 0; i < 100; ++i) {
        Handle dead = makeStream();
        hub.registerKeepAlive(std::move(dead.stream));
        dead.fake->alive = false;
    }
    Handle live = makeStream();
    hub.registerKeepAlive(std::move(live.stream));

    hub.heartbeat();
    EXPECT_EQ(hub.connectionCount(), 1u) << "удерживается только живой поток";
    EXPECT_EQ(sample("voterpool_sse_connections"), 1);
    EXPECT_EQ(live.fake->sends.load(), 1);
}

TEST_F(SseHubTest, EventRecordingIsOffByDefault) {
    SseHub hub;
    hub.deliver(SseEvent{"org-a", "proposal_created", "{}"});
    EXPECT_TRUE(hub.eventsForTests().empty()) << "в обычном режиме копии событий не удерживаются";

    hub.setRecordingForTests(true);
    hub.deliver(SseEvent{"org-a", "vote_cast", "{}"});
    ASSERT_EQ(hub.eventsForTests().size(), 1u);
    EXPECT_EQ(hub.eventsForTests()[0].event_type, "vote_cast");

    hub.setRecordingForTests(false);
    hub.deliver(SseEvent{"org-a", "proposal_closed", "{}"});
    EXPECT_EQ(hub.eventsForTests().size(), 1u) << "после выключения запись не ведётся";
}

TEST_F(SseHubTest, ConcurrentTrafficIsSafeAndEndsConsistent) {
    SseHub hub;
    constexpr int kThreads = 4;
    constexpr int kIterations = 200;
    std::atomic<int> liveStreams{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kIterations; ++i) {
                Handle h = makeStream();
                hub.registerStreams({"org-a"}, "agent", std::move(h.stream));
                if (i % 2 == 0) {
                    h.fake->alive = false;
                } else {
                    liveStreams.fetch_add(1);
                }
                hub.deliver(SseEvent{"org-a", "proposal_created", "{\"n\":" + std::to_string(i) + "}"});
                hub.heartbeat();
                (void)hub.connectionCount();
            }
        });
    }
    for (auto& t : threads) t.join();
    hub.heartbeat();
    EXPECT_EQ(hub.connectionCount(), static_cast<size_t>(liveStreams.load()));
    EXPECT_EQ(sample("voterpool_sse_connections"), liveStreams.load());
}
