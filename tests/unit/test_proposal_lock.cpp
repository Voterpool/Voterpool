#include "consensus/ProposalLock.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using voterpool::KeyedMutexRegistry;
using voterpool::ProposalLockRegistry;

TEST(ProposalLockRegistry, ForgetWhileGuardAliveKeepsMutexAlive) {
    ProposalLockRegistry registry;
    auto guard = registry.acquire("p1");
    registry.forget("p1");

    std::atomic<bool> reacquired{false};
    std::thread t([&] {
        auto g2 = registry.acquire("p1");
        reacquired.store(true);
    });
    t.join();
    EXPECT_TRUE(reacquired.load()) << "повторный acquire после forget не блокируется (новый мьютекс)";
}

TEST(ProposalLockRegistry, SameIdSerializesAcrossThreads) {
    ProposalLockRegistry registry;
    auto guard = registry.acquire("p2");

    std::atomic<bool> entered{false};
    std::thread t([&] {
        auto g = registry.acquire("p2");
        entered.store(true);
    });

    for (int i = 0; i < 100 && !entered.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_FALSE(entered.load()) << "второй поток обязан ждать внутри критической секции";

    guard = ProposalLockRegistry::Guard();
    t.join();
    EXPECT_TRUE(entered.load());
}

TEST(ProposalLockRegistry, DifferentIdsDoNotBlockEachOther) {
    ProposalLockRegistry registry;
    auto g1 = registry.acquire("a");
    std::atomic<bool> entered{false};
    std::thread t([&] {
        auto g2 = registry.acquire("b");
        entered.store(true);
    });
    t.join();
    EXPECT_TRUE(entered.load());
}

TEST(ProposalLockRegistry, MoveTransfersOwnershipWithoutDoubleUnlock) {
    ProposalLockRegistry registry;
    auto source = registry.acquire("p3");
    ProposalLockRegistry::Guard moved(std::move(source));

    std::thread t([&] {
        auto blocker = registry.acquire("p3");
    });
    for (int i = 0; i < 50; ++i) {
        if (t.joinable() && i > 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    moved = ProposalLockRegistry::Guard();
    t.join();
}

TEST(ProposalLockRegistry, ConcurrentAcquireAndForgetIsSafe) {
    ProposalLockRegistry registry;
    constexpr int kIterations = 200;
    std::vector<std::thread> threads;
    threads.emplace_back([&] {
        for (int i = 0; i < kIterations; ++i) {
            auto g = registry.acquire("hot");
            registry.forget("hot");
        }
    });
    threads.emplace_back([&] {
        for (int i = 0; i < kIterations; ++i) {
            auto g = registry.acquire("hot");
        }
    });
    for (auto& t : threads) t.join();
}

TEST(KeyedMutexRegistry, TwoInstancesWithSameKeysAreIndependent) {
    KeyedMutexRegistry proposals;
    KeyedMutexRegistry orgs;

    auto proposalGuard = proposals.acquire("shared-id");
    std::atomic<bool> entered{false};
    std::thread t([&] {
        auto orgGuard = orgs.acquire("shared-id");
        entered.store(true);
    });
    t.join();
    EXPECT_TRUE(entered.load())
        << "одинаковый ключ в разных реестрах (proposal/org) не блокирует друг друга";
}

TEST(KeyedMutexRegistry, SameKeyStillSerializesWithinOneInstance) {
    KeyedMutexRegistry orgs;
    auto guard = orgs.acquire("org-1");
    std::atomic<bool> entered{false};
    std::thread t([&] {
        auto g2 = orgs.acquire("org-1");
        entered.store(true);
    });
    for (int i = 0; i < 100 && !entered.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_FALSE(entered.load()) << "внутри одного реестра тот же ключ сериализуется";
    guard = KeyedMutexRegistry::Guard();
    t.join();
    EXPECT_TRUE(entered.load());
}

TEST(KeyedMutexRegistry, ReleasedEntriesDoNotOutliveLastHolder) {
    ProposalLockRegistry registry;
    for (int i = 0; i < 500; ++i) {
        auto guard = registry.acquire("proposal-" + std::to_string(i));
        EXPECT_EQ(registry.size(), 1u);
    }
    EXPECT_EQ(registry.size(), 0u) << "освобождённые записи обязаны удаляться";
}

TEST(KeyedMutexRegistry, WaitingThreadKeepsEntryUntilItReleases) {
    ProposalLockRegistry registry;
    auto first = registry.acquire("p");
    std::atomic<bool> entered{false};
    std::atomic<bool> releaseSecond{false};
    std::thread second([&] {
        auto guard = registry.acquire("p");
        entered.store(true);
        while (!releaseSecond.load()) std::this_thread::yield();
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_FALSE(entered.load());
    EXPECT_EQ(registry.size(), 1u);

    first = ProposalLockRegistry::Guard();
    for (int i = 0; i < 500 && !entered.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_TRUE(entered.load());
    EXPECT_EQ(registry.size(), 1u) << "пока второй держатель жив, запись остаётся";

    releaseSecond.store(true);
    second.join();
    EXPECT_EQ(registry.size(), 0u) << "последний держатель удаляет запись";
}

TEST(KeyedMutexRegistry, ForgetWhileHeldThenReacquireLeavesNoEntries) {
    ProposalLockRegistry registry;
    auto first = registry.acquire("p");
    registry.forget("p");
    EXPECT_EQ(registry.size(), 0u);

    std::atomic<bool> reacquired{false};
    std::atomic<bool> releaseSecond{false};
    std::thread t([&] {
        auto second = registry.acquire("p");
        reacquired.store(true);
        while (!releaseSecond.load()) std::this_thread::yield();
    });
    for (int i = 0; i < 500 && !reacquired.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    first = ProposalLockRegistry::Guard();
    for (int i = 0; i < 500 && !reacquired.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(reacquired.load()) << "повторный acquire после forget не блокируется";
    EXPECT_EQ(registry.size(), 1u) << "новая запись не затрагивается старым держателем";
    releaseSecond.store(true);
    t.join();
    EXPECT_EQ(registry.size(), 0u);
}

TEST(KeyedMutexRegistry, MoveAssignmentReleasesPreviousEntry) {
    ProposalLockRegistry registry;
    auto guard = registry.acquire("a");
    guard = registry.acquire("b");
    EXPECT_EQ(registry.size(), 1u) << "запись «a» освобождена при move-присваивании";
    guard = ProposalLockRegistry::Guard();
    EXPECT_EQ(registry.size(), 0u);
}

TEST(KeyedMutexRegistry, ConcurrentTrafficNeverLeavesOrphans) {
    ProposalLockRegistry registry;
    constexpr int kThreads = 8;
    constexpr int kIterations = 2000;
    std::atomic<int> maxObserved{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            const std::string own = "thread-" + std::to_string(t);
            for (int i = 0; i < kIterations; ++i) {
                {
                    auto hot = registry.acquire("hot");
                    auto mine = registry.acquire(own);
                }
                if (i % 250 == 0) registry.forget("hot");
                const int observed = static_cast<int>(registry.size());
                int prev = maxObserved.load();
                while (observed > prev && !maxObserved.compare_exchange_weak(prev, observed)) {
                }
            }
        });
    }
    for (auto& t : threads) t.join();
    EXPECT_LE(maxObserved.load(), kThreads * 2);
    EXPECT_EQ(registry.size(), 0u) << "после остановки всех потоков реестр пуст";
}
