#include "tests/common/Scenario.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace voterpool;
using namespace voterpool::testing;

namespace {

struct World {
    std::shared_ptr<Harness> h;
    AgentContext creator;
    AgentContext voter;
    AgentContext lateVoter;
    std::string orgId;
    std::string propId;

    static World make(const char* suffix) {
        World w;
        w.h = Harness::create();
        w.creator = w.h->registerAgent(std::string("lr-creator-") + suffix);
        w.voter = w.h->registerAgent(std::string("lr-voter-") + suffix);
        w.lateVoter = w.h->registerAgent(std::string("lr-late-") + suffix);
        Json::Value orgOut = createOrg(*w.h, w.creator, std::string("LR Org ") + suffix, "OPEN",
                                       orgConfigArgs("MAJORITY", 3600));
        EXPECT_FALSE(w.h->isError(orgOut)) << orgOut["message"].asString();
        w.orgId = orgOut["org_id"].asString();
        for (const auto* a : {&w.voter, &w.lateVoter}) {
            Json::Value joinArgs;
            joinArgs["org_id"] = w.orgId;
            EXPECT_FALSE(w.h->isError(w.h->call("join_organization", joinArgs, a)));
        }
        Json::Value pOut = createProposal(*w.h, w.creator, w.orgId, std::string("lr-") + suffix);
        EXPECT_FALSE(w.h->isError(pOut)) << pOut["message"].asString();
        w.propId = pOut["proposal_id"].asString();
        return w;
    }

    Json::Value waitClose(const AgentContext& who) const {
        Json::Value args;
        args["proposal_id"] = propId;
        return h->call("wait_proposal_close", args, &who);
    }
};

}

TEST(LockRegistryLifetime, QuiescentStateHasNoEntries) {
    World w = World::make("quiet");
    EXPECT_EQ(w.h->app->locks.size(), 0u);
    EXPECT_EQ(w.h->app->orgLocks.size(), 0u);

    Json::Value args;
    args["proposal_id"] = w.propId;
    args["timeout_sec"] = 1;
    Json::Value out = w.h->call("wait_proposal_close", args, &w.lateVoter);
    ASSERT_FALSE(w.h->isError(out)) << out["message"].asString();
    EXPECT_FALSE(out["closed"].asBool()) << "активное предложение не закрывается за таймаут";
    EXPECT_EQ(w.h->app->locks.size(), 0u) << "активное предложение не удерживает запись между вызовами";
}

TEST(LockRegistryLifetime, LateAccessToClosedProposalLeavesNoEntries) {
    World w = World::make("closed");
    ASSERT_FALSE(w.h->isError(vote(*w.h, w.creator, w.propId, "YES")));
    ASSERT_FALSE(w.h->isError(vote(*w.h, w.voter, w.propId, "YES")));
    ASSERT_EQ(w.h->app->proposals->get(w.orgId, w.propId)->status, ProposalStatus::PASSED);
    EXPECT_EQ(w.h->app->locks.size(), 0u) << "закрытие удаляет запись блокировки";

    for (int i = 0; i < 200; ++i) {
        Json::Value late = vote(*w.h, w.lateVoter, w.propId, "YES");
        ASSERT_TRUE(w.h->isError(late)) << "iter " << i;
        EXPECT_EQ(w.h->errorCode(late), -32003) << "iter " << i;
        EXPECT_EQ(w.h->app->locks.size(), 0u) << "iter " << i << ": поздний cast_vote не оставляет записи";

        Json::Value out = w.waitClose(w.lateVoter);
        ASSERT_FALSE(w.h->isError(out)) << "iter " << i;
        EXPECT_TRUE(out["closed"].asBool()) << "iter " << i;
        EXPECT_EQ(out["status"].asString(), "PASSED") << "iter " << i;
        EXPECT_EQ(w.h->app->locks.size(), 0u) << "iter " << i << ": wait_proposal_close не оставляет записи";

        Json::Value dup = vote(*w.h, w.creator, w.propId, "YES");
        ASSERT_TRUE(w.h->isError(dup)) << "iter " << i;
        EXPECT_EQ(w.h->errorCode(dup), -32003) << "iter " << i;
        EXPECT_EQ(w.h->app->locks.size(), 0u) << "iter " << i;
    }
}

TEST(LockRegistryLifetime, TimerClosedProposalLeavesNoEntriesOnLateAccess) {
    World w = World::make("timer");
    w.h->clock.advanceSeconds(7200);
    w.h->app->engine->closeExpired(w.h->clock.nowSec());
    ASSERT_EQ(w.h->app->proposals->get(w.orgId, w.propId)->status, ProposalStatus::REJECTED)
        << "MAJORITY без голосов по истечении — REJECTED";

    for (int i = 0; i < 100; ++i) {
        Json::Value late = vote(*w.h, w.lateVoter, w.propId, "YES");
        ASSERT_EQ(w.h->errorCode(late), -32003) << "iter " << i;
        Json::Value out = w.waitClose(w.voter);
        ASSERT_FALSE(w.h->isError(out)) << "iter " << i;
        EXPECT_TRUE(out["closed"].asBool()) << "iter " << i;
        EXPECT_EQ(w.h->app->locks.size(), 0u) << "iter " << i;
    }
    EXPECT_EQ(w.h->app->orgLocks.size(), 0u);
}

TEST(LockRegistryLifetime, DissolveLeavesNoEntries) {
    World w = World::make("dissolve");
    std::vector<std::string> pids = {w.propId};
    for (int i = 1; i < 5; ++i) {
        Json::Value p = createProposal(*w.h, w.creator, w.orgId, "dissolve-" + std::to_string(i));
        ASSERT_FALSE(w.h->isError(p));
        pids.push_back(p["proposal_id"].asString());
    }
    EXPECT_EQ(w.h->app->locks.size(), 0u);
    EXPECT_EQ(w.h->app->orgLocks.size(), 0u);

    Json::Value dissolveArgs;
    dissolveArgs["org_id"] = w.orgId;
    Json::Value dissolved = w.h->call("dissolve_organization", dissolveArgs, &w.creator);
    ASSERT_FALSE(w.h->isError(dissolved)) << dissolved["message"].asString();
    for (const auto& pid : pids) {
        ASSERT_EQ(w.h->app->proposals->get(w.orgId, pid)->status, ProposalStatus::EXPIRED);
    }
    EXPECT_EQ(w.h->app->locks.size(), 0u) << "барьерные блокировки роспуска удалены";
    EXPECT_EQ(w.h->app->orgLocks.size(), 0u) << "org-лок роспуска удалён";

    for (int round = 0; round < 50; ++round) {
        for (const auto& pid : pids) {
            Json::Value late = vote(*w.h, w.lateVoter, pid, "YES");
            ASSERT_TRUE(w.h->isError(late)) << "round " << round;
            EXPECT_EQ(w.h->errorCode(late), -32004) << "round " << round;
            Json::Value args;
            args["proposal_id"] = pid;
            Json::Value out = w.h->call("wait_proposal_close", args, &w.voter);
            ASSERT_FALSE(w.h->isError(out)) << "round " << round;
            EXPECT_TRUE(out["closed"].asBool()) << "round " << round;
            EXPECT_EQ(out["status"].asString(), "EXPIRED") << "round " << round;
        }
        EXPECT_EQ(w.h->app->locks.size(), 0u) << "round " << round;
        EXPECT_EQ(w.h->app->orgLocks.size(), 0u) << "round " << round;
    }
}

TEST(LockRegistryLifetime, EarlyRejectsLeaveNoEntries) {
    World w = World::make("rejects");
    AgentContext outsider = w.h->registerAgent("lr-outsider");
    ASSERT_FALSE(w.h->isError(vote(*w.h, w.creator, w.propId, "YES")));

    for (int i = 0; i < 100; ++i) {
        EXPECT_EQ(w.h->errorCode(vote(*w.h, outsider, w.propId, "YES")), -32002) << "iter " << i;
        EXPECT_EQ(w.h->errorCode(vote(*w.h, w.lateVoter, w.propId, "ABSTAIN")), -32005) << "iter " << i;
        EXPECT_EQ(w.h->errorCode(vote(*w.h, w.creator, w.propId, "NO")), -32003) << "iter " << i;
        EXPECT_EQ(w.h->app->locks.size(), 0u) << "iter " << i;
        EXPECT_EQ(w.h->app->orgLocks.size(), 0u) << "iter " << i;
    }
    EXPECT_EQ(w.h->app->proposals->get(w.orgId, w.propId)->status, ProposalStatus::ACTIVE);
}
