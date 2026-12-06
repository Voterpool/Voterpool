#include "tests/common/HttpUtil.h"
#include "tests/e2e/E2eEnv.h"

#include <gtest/gtest.h>

#include <string>

using namespace voterpool::testing;

namespace {

Json::Value parseJson(const std::string& body) {
    Json::Value out;
    if (body.empty()) return out;
    Json::CharReaderBuilder b;
    std::string errs;
    std::istringstream iss(body);
    Json::parseFromStream(b, iss, &out, &errs);
    return out;
}

Json::Value post(const Json::Value& body) {
    return parseJson(HttpUtil::postJson(E2eEnv::instance().host(), E2eEnv::instance().port(), "/mcp", body).body);
}

std::string scrape() {
    return HttpUtil::get(E2eEnv::instance().host(), E2eEnv::instance().port(), "/metrics").body;
}

std::size_t countSeries(const std::string& metrics, const std::string& family) {
    std::size_t count = 0;
    std::size_t pos = 0;
    while ((pos = metrics.find("\n" + family, pos)) != std::string::npos) {
        const char next = pos + 1 + family.size() < metrics.size() ? metrics[pos + 1 + family.size()] : '\0';
        if (next == '{' || next == ' ') ++count;
        pos += family.size();
    }
    return count;
}

std::int64_t sample(const std::string& metrics, const std::string& linePrefix) {
    const std::size_t pos = metrics.find("\n" + linePrefix + " ");
    if (pos == std::string::npos) return -1;
    return std::stoll(metrics.substr(pos + linePrefix.size() + 2));
}

}

TEST(E2eMetrics, UnknownToolNamesAndMethodsDoNotCreateSeries) {
    const std::size_t before = countSeries(scrape(), "voterpool_mcp_requests_total");

    Json::Value body;
    body["jsonrpc"] = "2.0";
    body["method"] = "tools/call";
    body["params"]["arguments"] = Json::Value(Json::objectValue);
    for (int i = 0; i < 25; ++i) {
        body["id"] = i + 1;
        body["params"]["name"] = "bogus_tool_" + std::to_string(i);
        Json::Value resp = post(body);
        ASSERT_EQ(resp["error"]["code"].asInt(), -32601) << "iter " << i;
    }
    for (int i = 0; i < 25; ++i) {
        Json::Value unknown;
        unknown["jsonrpc"] = "2.0";
        unknown["id"] = 100 + i;
        unknown["method"] = "bogus/method_" + std::to_string(i);
        unknown["params"] = Json::Value(Json::objectValue);
        Json::Value resp = post(unknown);
        ASSERT_EQ(resp["error"]["code"].asInt(), -32601) << "iter " << i;
    }

    const std::string after = scrape();
    for (int i = 0; i < 25; ++i) {
        EXPECT_EQ(after.find("bogus_tool_" + std::to_string(i)), std::string::npos);
        EXPECT_EQ(after.find("bogus/method_" + std::to_string(i)), std::string::npos);
    }
    EXPECT_LE(countSeries(after, "voterpool_mcp_requests_total"), before + 2)
        << "число серий не зависит от числа различных неизвестных имён";
    EXPECT_EQ(sample(after, "voterpool_mcp_requests_total{method=\"tools/call\",name=\"_unknown\",outcome=\"error\"}"), 25);
    EXPECT_EQ(sample(after, "voterpool_mcp_requests_total{method=\"direct\",name=\"_unknown\",outcome=\"error\"}"), 25);
}

TEST(E2eMetrics, MemoryGaugesPresentInScrape) {
    const std::string out = scrape();
    for (const char* family : {"voterpool_process_resident_memory_bytes", "voterpool_lock_registry_entries"}) {
        const std::string name(family);
        const auto help = out.find("# HELP " + name + " ");
        const auto type = out.find("# TYPE " + name + " gauge\n");
        ASSERT_NE(help, std::string::npos) << "missing HELP for " << name;
        ASSERT_NE(type, std::string::npos) << "missing TYPE for " << name;
        EXPECT_LT(help, type) << "HELP must precede TYPE for " << name;
        EXPECT_EQ(out.find(name + "{"), std::string::npos) << name << " must be label-free";
        EXPECT_GE(sample(out, name), 0) << name << " value must be non-negative";
    }
    EXPECT_GT(sample(out, "voterpool_process_resident_memory_bytes"), 0);
    EXPECT_EQ(sample(out, "voterpool_lock_registry_entries"), 0) << "в покое реестры блокировок пусты";
}
