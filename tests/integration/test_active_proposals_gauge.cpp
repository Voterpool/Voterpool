#include "core/Metrics.h"
#include "tests/common/Scenario.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

using namespace voterpool;
using namespace voterpool::testing;

namespace {

std::int64_t exposedGauge(const std::string& name) {
    const std::string out = MetricsRegistry::instance().expose();
    const std::size_t pos = out.find("\n" + name + " ");
    if (pos == std::string::npos) return -1;
    return std::stoll(out.substr(pos + name.size() + 2));
}

std::int64_t activeCount(const Harness& h) { return h.app->proposals->countActiveGauge(); }

std::string newProposal(Harness& h, const AgentContext& author, const std::string& orgId, const std::string& title) {
    Json::Value p = createProposal(h, author, orgId, title);
    EXPECT_FALSE(h.isError(p)) << p["message"].asString();
    return p["proposal_id"].asString();
}

}

TEST(ActiveProposalsGauge, TracksCreateEarlyCloseTimerCloseAndDissolve) {
    auto h = Harness::create();
    AgentContext creator = h->registerAgent("gauge-creator");
    AgentContext a = h->registerAgent("gauge-a");
    AgentContext b = h->registerAgent("gauge-b");
    Json::Value orgOut = createOrg(*h, creator, "Gauge Org", "OPEN", orgConfigArgs("MAJORITY", 600));
    std::string orgId = orgOut["org_id"].asString();
    for (const auto* m : {&a, &b}) {
        Json::Value joinArgs;
        joinArgs["org_id"] = orgId;
        ASSERT_FALSE(h->isError(h->call("join_organization", joinArgs, m)));
    }
    ASSERT_EQ(activeCount(*h), 0);

    std::vector<std::string> pids;
    for (int i = 0; i < 3; ++i) pids.push_back(newProposal(*h, creator, orgId, "gauge-" + std::to_string(i)));
    EXPECT_EQ(activeCount(*h), 3);
    EXPECT_EQ(exposedGauge("voterpool_proposals_active"), 3);

    ASSERT_FALSE(h->isError(vote(*h, creator, pids[0], "YES")));
    ASSERT_FALSE(h->isError(vote(*h, a, pids[0], "YES")));
    EXPECT_EQ(h->app->proposals->get(orgId, pids[0])->status, ProposalStatus::PASSED);
    EXPECT_EQ(activeCount(*h), 2) << "досрочное закрытие";
    EXPECT_EQ(exposedGauge("voterpool_proposals_active"), 2);

    EXPECT_EQ(h->errorCode(vote(*h, b, pids[0], "YES")), -32003);
    EXPECT_EQ(activeCount(*h), 2) << "голос по закрытому предложению счётчик не меняет";

    h->clock.advanceSeconds(700);
    h->app->engine->closeExpired(h->clock.nowSec());
    EXPECT_EQ(activeCount(*h), 0) << "таймерное закрытие";
    EXPECT_EQ(exposedGauge("voterpool_proposals_active"), 0);

    newProposal(*h, creator, orgId, "gauge-d1");
    newProposal(*h, creator, orgId, "gauge-d2");
    EXPECT_EQ(activeCount(*h), 2);
    Json::Value dissolveArgs;
    dissolveArgs["org_id"] = orgId;
    ASSERT_FALSE(h->isError(h->call("dissolve_organization", dissolveArgs, &creator)));
    EXPECT_EQ(activeCount(*h), 0) << "роспуск закрывает активные предложения";
    EXPECT_EQ(exposedGauge("voterpool_proposals_active"), 0);
}

TEST(ActiveProposalsGauge, FailedCommitDoesNotChangeCounter) {
    auto h = Harness::create();
    AgentContext creator = h->registerAgent("gauge-fail-creator");
    Json::Value orgOut = createOrg(*h, creator, "Gauge Fail Org", "OPEN", orgConfigArgs("MAJORITY", 600));
    std::string orgId = orgOut["org_id"].asString();
    ASSERT_EQ(activeCount(*h), 0);

    h->app->db->beforeCommitHook = [] { return false; };
    Json::Value failed = createProposal(*h, creator, orgId, "fails");
    EXPECT_TRUE(h->isError(failed));
    EXPECT_EQ(activeCount(*h), 0) << "неуспешный коммит не меняет счётчик";
    EXPECT_EQ(exposedGauge("voterpool_proposals_active"), 0);

    h->app->db->beforeCommitHook = nullptr;
    newProposal(*h, creator, orgId, "succeeds");
    EXPECT_EQ(activeCount(*h), 1);
    EXPECT_EQ(exposedGauge("voterpool_proposals_active"), 1);
}

TEST(ActiveProposalsGauge, StartupRecountRecoversCounter) {
    AppConfig overrides;
    overrides.storage.path = voterpool::testing::tempDbDir();
    std::string orgId;
    {
        auto h = Harness::create(overrides);
        AgentContext creator = h->registerAgent("gauge-recount-creator");
        orgId = createOrg(*h, creator, "Gauge Recount Org", "OPEN", orgConfigArgs("MAJORITY", 600))["org_id"].asString();
        for (int i = 0; i < 3; ++i) newProposal(*h, creator, orgId, "recount-" + std::to_string(i));
        ASSERT_EQ(activeCount(*h), 3);

        h->app->proposals->adjustActiveCount(-100);
        ASSERT_EQ(activeCount(*h), -97) << "имитация потери счётчика после коммита";
        h->app->db->close();

        MockClock clock(1700000000);
        AppContext reopened;
        reopened.config = h->cfg;
        reopened.init(&clock);
        EXPECT_EQ(reopened.proposals->countActiveGauge(), 3) << "старт пересчитывает активные предложения";
        EXPECT_EQ(reopened.proposals->listByOrg(orgId).size(), 3u);
    }
    std::error_code ec;
    std::filesystem::remove_all(overrides.storage.path, ec);
}
