#include "mcp/McpHandler.h"

#include "core/Metrics.h"
#include "mcp/JsonRpcError.h"
#include "mcp/RequestLog.h"
#include "mcp/tools/ToolDefs.h"
#include "mcp/tools/ToolHelpers.h"
#include "mcp/tools/ToolRegistry.h"
#include "server/AuthProvider.h"

#include <drogon/HttpResponse.h>
#include <simdjson.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>

namespace voterpool::mcp {
namespace {

constexpr const char* kMetaAuthKey = "io.voterpool/auth";
constexpr const char* kMetaClientInfoKey = "io.modelcontextprotocol/clientInfo";

class DispatchPool {
public:
    static DispatchPool& get() {
        static DispatchPool pool;
        return pool;
    }

    void ensureStarted(std::size_t threads) {
        std::call_once(started_, [this, threads] {
            // Согласованный порядок завершения для ЛЮБОГО встраивания
            // (сервер, тестовые бинари): хук зарегистрирован после
            // конструирования -> исполняется раньше статического деструктора,
            // поэтому cond_ уничтожается без живых ожидателей.
            std::atexit([] { DispatchPool::get().quit(); });
            std::size_t n = threads;
            if (n == 0)
                n = std::max<std::size_t>(4u, static_cast<std::size_t>(std::thread::hardware_concurrency()));
            for (std::size_t i = 0; i < n; ++i) {
                workers_.emplace_back([this] { run(); });
            }
        });
    }

    void post(std::function<void()> job) {
        {
            std::lock_guard lock(mutex_);
            if (stopping_) return;  // постинг после остановки игнорируется
            jobs_.push(std::move(job));
        }
        cv_.notify_one();
    }

    void requestStop() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_all();
    }

    // Полная остановка: дропает очередь и join'ит воркеров. Вызывается из
    // graceful-shutdown приложения И из atexit-хука (безопасно дважды).
    void quit() {
        bool expected = false;
        if (!quitting_.compare_exchange_strong(expected, true)) return;
        requestStop();
        for (auto& t : workers_) {
            if (t.joinable()) t.join();
        }
        workers_.clear();
    }

private:
    DispatchPool() = default;

    void run() {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [&] { return stopping_ || !jobs_.empty(); });
                if (stopping_ && jobs_.empty()) return;
                job = std::move(jobs_.front());
                jobs_.pop();
            }
            try {
                job();
            } catch (...) {
                // Ошибки инструментов уже перехвачены в dispatchTool; сбой
                // самого постинга не должен гасить поток пула.
            }
        }
    }

    std::once_flag started_;
    std::atomic<bool> quitting_{false};
    std::vector<std::thread> workers_;
    std::queue<std::function<void()>> jobs_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_ = false;
};

const AgentContext* agentFromRequest(const drogon::HttpRequestPtr& req) {
    if (req->attributes()->find("agent_context")) {
        return &(req->attributes()->get<AgentContext>("agent_context"));
    }
    return nullptr;
}

drogon::HttpResponsePtr jsonResponse(const Json::Value& bodyVal, drogon::HttpStatusCode status) {
    auto resp = drogon::HttpResponse::newHttpJsonResponse(bodyVal);
    resp->setStatusCode(status);
    return resp;
}

Json::Value errorBody(const Json::Value& id, int code, const std::string& message, const Json::Value& data) {
    Json::Value out;
    out["jsonrpc"] = "2.0";
    out["id"] = id.isNull() ? Json::Value(Json::nullValue) : id;
    Json::Value err;
    err["code"] = code;
    err["message"] = message;
    if (!data.isNull()) err["data"] = data;
    out["error"] = std::move(err);
    return out;
}

Json::Value resultBody(const Json::Value& id, const std::string& payloadJson) {
    Json::Value out;
    out["jsonrpc"] = "2.0";
    out["id"] = id.isNull() ? Json::Value(Json::nullValue) : id;
    Json::Value result;
    Json::Value content(Json::arrayValue);
    Json::Value item;
    item["type"] = "text";
    item["text"] = payloadJson;
    content.append(item);
    result["content"] = std::move(content);
    out["result"] = std::move(result);
    return out;
}

Json::Value structuredResultBody(const Json::Value& id, const Json::Value& payload) {
    Json::Value out;
    out["jsonrpc"] = "2.0";
    out["id"] = id.isNull() ? Json::Value(Json::nullValue) : id;
    out["result"] = payload;
    return out;
}

Json::Value jsonFromValue(simdjson::ondemand::value v);

Json::Value jsonFromObject(simdjson::ondemand::object obj) {
    Json::Value out(Json::objectValue);
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        auto fr = *it;
        std::string key(fr.unescaped_key().value());
        out[std::move(key)] = jsonFromValue(fr.value().value());
    }
    return out;
}

Json::Value jsonFromArray(simdjson::ondemand::array arr) {
    Json::Value out(Json::arrayValue);
    for (auto it = arr.begin(); it != arr.end(); ++it) {
        auto ir = *it;
        out.append(jsonFromValue(ir.value()));
    }
    return out;
}

Json::Value jsonFromValue(simdjson::ondemand::value v) {
    using namespace simdjson;
    Json::Value out;
    ondemand::json_type t = v.type();
    switch (t) {
        case ondemand::json_type::object: {
            out = jsonFromObject(v.get_object());
            break;
        }
        case ondemand::json_type::array: {
            out = jsonFromArray(v.get_array());
            break;
        }
        case ondemand::json_type::string: {
            out = std::string(v.get_string().value());
            break;
        }
        case ondemand::json_type::number: {
            ondemand::number num = v.get_number();
            switch (num.get_number_type()) {
                case ondemand::number_type::unsigned_integer:
                    out = static_cast<Json::Int64>(num.get_uint64());
                    break;
                case ondemand::number_type::signed_integer:
                    out = static_cast<Json::Int64>(num.get_int64());
                    break;
                default:
                    out = num.get_double();
                    break;
            }
            break;
        }
        case ondemand::json_type::boolean: {
            out = static_cast<bool>(v.get_bool());
            break;
        }
        case ondemand::json_type::null: {
            out = Json::Value(Json::nullValue);
            break;
        }
        default:
            break;
    }
    return out;
}

ClientMeta extractClientMeta(const Json::Value& root) {
    ClientMeta meta;
    if (!root.isObject() || !root.isMember("params") || !root["params"].isObject()) return meta;
    const Json::Value& params = root["params"];
    if (!params.isMember("_meta") || !params["_meta"].isObject()) return meta;
    const Json::Value& m = params["_meta"];
    if (!m.isMember(kMetaClientInfoKey) || !m[kMetaClientInfoKey].isObject()) return meta;
    const Json::Value& info = m[kMetaClientInfoKey];
    if (info.isMember("name") && info["name"].isString()) meta.name = info["name"].asString();
    if (info.isMember("version") && info["version"].isString()) meta.version = info["version"].asString();
    meta.present = !meta.name.empty() || !meta.version.empty();
    return meta;
}

constexpr const char* kUnknownToolLabel = "_unknown";

std::string metricToolLabel(const std::string& name) {
    const auto& cat = catalog();
    const bool known = std::any_of(cat.begin(), cat.end(),
                                   [&](const ToolDef& d) { return name == d.name; });
    return known ? name : std::string(kUnknownToolLabel);
}

void recordRequestMetrics(const std::string& method, const std::string& name, bool ok,
                          RequestLogContext logCtx, const std::string& metricName = std::string()) {
    MetricsRegistry::instance().incCounter(
        "voterpool_mcp_requests_total",
        {{"method", method},
         {"name", metricName.empty() ? name : metricName},
         {"outcome", ok ? "ok" : "error"}});
    logCtx.method = method;
    logCtx.tool = name;
    logCtx.ok = ok;
    emitRequestLog(logCtx);
}

void recordErrorMetric(int code) {
    MetricsRegistry::instance().incCounter("voterpool_rpc_errors_total", {{"code", std::to_string(code)}});
}

drogon::HttpResponsePtr respondResult(const Json::Value& id, const std::string& payload) {
    return jsonResponse(resultBody(id, payload), drogon::k200OK);
}

drogon::HttpResponsePtr respondError(const Json::Value& id, const RpcError& err) {
    recordErrorMetric(err.code);
    auto status = err.code == kErrParse ? drogon::k400BadRequest
                  : err.code == -32050 ? drogon::k503ServiceUnavailable
                                       : drogon::k200OK;
    return jsonResponse(errorBody(id, err.code, err.message, err.data), status);
}

Result<Json::Value> dispatchTool(AppContext& app, const AgentContext* agent, const std::string& name,
                                 const Json::Value& args) {
    for (const auto& def : catalog()) {
        if (name != def.name) continue;
        if (!agent && !def.anonymous) {
            return Result<Json::Value>(RpcError::unauthorized());
        }
        if (app.config.mcp.strict_arguments) {
            if (auto violation = validateStrictArgs(name, args)) {
                return Result<Json::Value>(std::move(*violation));
            }
        }
        ToolContext tc{app, agent};
        try {
            return def.handler(tc, args);
        } catch (const std::exception& e) {
            spdlog::error("Tool {} failed: {}", name, e.what());
            return RpcError::internal("Unexpected server error");
        }
    }
    return Result<Json::Value>(RpcError{kErrMethodNotFound, "Method not found", Json::Value()});
}

Result<Json::Value> dispatchToolForTestsImpl(AppContext& app, const AgentContext* agent,
                                             const std::string& name, const Json::Value& args) {
    return dispatchTool(app, agent, name, args);
}

Json::Value discoverResponse(AppContext& app) {
    Json::Value out;
    out["resultType"] = "complete";
    out["supportedVersions"] = Json::Value(Json::arrayValue);
    for (const auto& v : app.config.mcp.supported_versions) out["supportedVersions"].append(v);
    out["capabilities"]["tools"] = Json::Value(Json::objectValue);
    Json::Value ext;
    ext["endpoint"] = "/mcp/events";
    out["extensions"]["io.voterpool/domain-events"] = std::move(ext);
    out["_meta"]["io.modelcontextprotocol/serverInfo"]["name"] = "voterpool";
    out["_meta"]["io.modelcontextprotocol/serverInfo"]["version"] = "1.0.0";
    out["ttlMs"] = 3600000;
    out["cacheScope"] = "public";
    return out;
}

Json::Value initializeResponse(AppContext& app, const Json::Value& params) {
    std::string requested;
    if (params.isObject() && params.isMember("protocolVersion") &&
        params["protocolVersion"].isString())
        requested = params["protocolVersion"].asString();
    const auto& supported = app.config.mcp.supported_versions;
    std::string negotiated;
    const bool known =
        !requested.empty() &&
        std::find(supported.begin(), supported.end(), requested) != supported.end();
    if (known) {
        negotiated = requested;
    } else {
        std::string bestBelow;
        for (const auto& v : supported)
            if (!requested.empty() && v < requested &&
                (bestBelow.empty() || v > bestBelow))
                bestBelow = v;
        negotiated = !bestBelow.empty()
                         ? bestBelow
                         : *std::min_element(supported.begin(), supported.end());
    }

    Json::Value out;
    out["protocolVersion"] = negotiated;
    out["capabilities"]["tools"]["listChanged"] = false;
    out["serverInfo"]["name"] = "voterpool";
    out["serverInfo"]["version"] = "1.0.0";
    for (const auto& v : supported)
        out["_meta"]["io.voterpool/supportedVersions"].append(v);
    return out;
}

Json::Value toolsListResponse(AppContext& app) {
    Json::Value out;
    out["resultType"] = "complete";
    Json::Value tools(Json::arrayValue);
    for (const auto& def : catalog()) {
        Json::Value t;
        t["name"] = def.name;
        t["description"] = def.description;
        t["inputSchema"] = def.schema();
        tools.append(t);
    }
    out["tools"] = std::move(tools);
    out["ttlMs"] = static_cast<Json::Int64>(app.config.mcp.tools_list_cache_ttl_ms);
    out["cacheScope"] = "server";
    return out;
}

}  // namespace

MetaAuthStatus authenticateViaMeta(AppContext& app, const Json::Value& root, AgentContext& out) {
    if (!root.isObject() || !root.isMember("params") || !root["params"].isObject())
        return MetaAuthStatus::Absent;
    const Json::Value& meta = root["params"]["_meta"];
    if (!meta.isObject() || !meta.isMember(kMetaAuthKey)) return MetaAuthStatus::Absent;
    const Json::Value& auth = meta[kMetaAuthKey];
    if (!auth.isObject() || !auth.isMember("bearer") || !auth["bearer"].isString() ||
        auth["bearer"].asString().empty()) {
        return MetaAuthStatus::Invalid;
    }
    auto ctx = app.identity->resolveToken(auth["bearer"].asString());
    if (!ctx) return MetaAuthStatus::Invalid;
    out = *ctx;
    return MetaAuthStatus::Ok;
}

Result<Json::Value> dispatchToolForTests(AppContext& app, const AgentContext* agent,
                                         const std::string& name, const Json::Value& args) {
    return dispatchToolForTestsImpl(app, agent, name, args);
}

void shutdownDispatchPool() { DispatchPool::get().quit(); }

void handleMcpPost(AppContext& app, const drogon::HttpRequestPtr& req,
                   std::function<void(const drogon::HttpResponsePtr&)>& callback) {
    auto t0 = std::chrono::steady_clock::now();
    const std::string requestId = nextRequestId();
    std::string body(req->getBody());
    const AgentContext* agent = agentFromRequest(req);
    ClientMeta clientMeta;

    auto makeLogCtx = [&](bool ok, int errorCode) {
        RequestLogContext c;
        c.requestId = requestId;
        c.agentId = agent ? agent->agent_id : std::string();
        c.ok = ok;
        c.errorCode = errorCode;
        c.t0 = t0;
        c.client = clientMeta;
        return c;
    };

    Json::Value root;
    try {
        // Диагностика подключения: транспортные атрибуты каждого POST /mcp.
        spdlog::info("POST /mcp enter ua=\"{}\" accept=\"{}\" bytes={}",
                     req->getHeader("User-Agent").empty() ? "-" : req->getHeader("User-Agent"),
                     req->getHeader("Accept").empty() ? "-" : req->getHeader("Accept"), body.size());
        simdjson::padded_string padded(body);
        simdjson::ondemand::parser parser;
        auto doc = parser.iterate(padded);
        simdjson::ondemand::json_type t = doc.type();
        if (t == simdjson::ondemand::json_type::object) {
            root = jsonFromObject(doc.get_object());
        }
    } catch (const simdjson::simdjson_error&) {
        recordRequestMetrics("tools/call", "_parse", false, makeLogCtx(false, kErrParse));
        recordErrorMetric(kErrParse);
        callback(jsonResponse(errorBody(Json::Value(Json::nullValue), kErrParse, "Parse error", Json::Value()),
                              drogon::k400BadRequest));
        return;
    }

    const ClientMeta extracted = extractClientMeta(root);
    clientMeta = extracted;
    MetricsRegistry::instance().incCounter(
        "voterpool_mcp_client_meta_total",
        {{"present", clientMeta.present ? "true" : "false"}});

    Json::Value id = (root.isObject() && root.isMember("id")) ? root["id"] : Json::Value(Json::nullValue);

    if (!root.isObject() || !root.isMember("jsonrpc") || !root["jsonrpc"].isString() ||
        root["jsonrpc"].asString() != "2.0" || !root.isMember("method") || !root["method"].isString()) {
        recordErrorMetric(kErrInvalidRequest);
        recordRequestMetrics("tools/call", "_request", false, makeLogCtx(false, kErrInvalidRequest));
        callback(jsonResponse(errorBody(id, kErrInvalidRequest, "Invalid Request", Json::Value()), drogon::k200OK));
        return;
    }
    const std::string method = root.isObject() && root.isMember("method") && root["method"].isString()
                                   ? root["method"].asString()
                                   : std::string();

    if (root.isObject() && !root.isMember("id")) {
        recordRequestMetrics("notifications", "_notification", true, makeLogCtx(true, 0));
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setStatusCode(drogon::k202Accepted);
        callback(resp);
        return;
    }

    std::optional<AgentContext> metaCtx;
    if (!agent) {
        AgentContext resolved;
        const MetaAuthStatus st = authenticateViaMeta(app, root, resolved);
        if (st == MetaAuthStatus::Invalid) {
            recordErrorMetric(kErrUnauthorized);
            recordRequestMetrics("tools/call", "_auth", false, makeLogCtx(false, kErrUnauthorized));
            callback(jsonResponse(errorBody(id, kErrUnauthorized, "Unauthorized", Json::Value()), drogon::k200OK));
            return;
        }
        if (st == MetaAuthStatus::Ok) {
            metaCtx = std::move(resolved);
            agent = &*metaCtx;
        }
    }

    if (method == "server/discover") {
        recordRequestMetrics(method, "server/discover", true, makeLogCtx(true, 0));
        callback(jsonResponse(structuredResultBody(id, discoverResponse(app)), drogon::k200OK));
        MetricsRegistry::instance().observe(
            "voterpool_http_request_duration_seconds",
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        return;
    }
    if (method == "initialize") {
        const Json::Value& params =
            root.isMember("params") ? root["params"] : Json::Value(Json::objectValue);
        recordRequestMetrics("initialize", "initialize", true, makeLogCtx(true, 0));
        callback(jsonResponse(structuredResultBody(id, initializeResponse(app, params)), drogon::k200OK));
        MetricsRegistry::instance().observe(
            "voterpool_http_request_duration_seconds",
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        return;
    }
    if (method == "tools/list") {
        recordRequestMetrics(method, "tools/list", true, makeLogCtx(true, 0));
        callback(jsonResponse(structuredResultBody(id, toolsListResponse(app)), drogon::k200OK));
        MetricsRegistry::instance().observe(
            "voterpool_http_request_duration_seconds",
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
        return;
    }

    const std::string headerName = req->getHeader("Mcp-Name");

    if (method == "tools/call" || std::any_of(catalog().begin(), catalog().end(),
                                              [&](const ToolDef& d) { return method == d.name; })) {
        const bool modeA = method == "tools/call";
        const Json::Value& params = root.get("params", Json::Value(Json::objectValue));
        const std::string toolName =
            modeA ? (params.isMember("name") && params["name"].isString()
                         ? params["name"].asString()
                         : std::string())
                  : method;
        if (!modeA && (!root.isMember("params") || !root["params"].isObject())) {
            recordErrorMetric(kErrInvalidRequest);
            recordRequestMetrics("direct", toolName, false, makeLogCtx(false, kErrInvalidRequest));
            callback(jsonResponse(errorBody(id, kErrInvalidRequest, "Invalid Request", Json::Value()), drogon::k200OK));
            return;
        }
        if (toolName.empty()) {
            recordErrorMetric(kErrInvalidRequest);
            recordRequestMetrics(method, "_request", false, makeLogCtx(false, kErrInvalidRequest));
            callback(jsonResponse(errorBody(id, kErrInvalidRequest, "Invalid Request", Json::Value()), drogon::k200OK));
            return;
        }
        if (!headerName.empty() && headerName != toolName) {
            recordErrorMetric(kErrInvalidRequest);
            recordRequestMetrics(modeA ? method : "direct", toolName, false,
                                 makeLogCtx(false, kErrInvalidRequest));
            callback(jsonResponse(errorBody(id, kErrInvalidRequest, "Invalid Request", Json::Value()), drogon::k200OK));
            return;
        }
        Json::Value args = Json::Value(Json::objectValue);
        if (modeA) {
            if (params.isObject() && params.isMember("arguments") && params["arguments"].isObject())
                args = params["arguments"];
        } else if (params.isObject()) {
            args = params;
        }
        const std::string requestIdCopy = requestId;
        const std::string agentIdCopy = agent ? agent->agent_id : std::string();
        const ClientMeta metaCopy = clientMeta;
        const std::optional<AgentContext> ctxCopy =
            agent ? std::optional<AgentContext>(*agent) : std::nullopt;
        const std::string toolLabel = metricToolLabel(toolName);
        DispatchPool::get().ensureStarted(
            app.config.mcp.worker_pool_size > 0
                ? static_cast<std::size_t>(app.config.mcp.worker_pool_size)
                : 0);
        DispatchPool::get().post([=, &app]() {
            auto t1 = std::chrono::steady_clock::now();
            const AgentContext* ag = ctxCopy ? &*ctxCopy : nullptr;
            auto result = dispatchTool(app, ag, toolName, args);
            {
                RequestLogContext c;
                c.requestId = requestIdCopy;
                c.agentId = agentIdCopy;
                c.t0 = t1;
                c.client = metaCopy;
                recordRequestMetrics(modeA ? "tools/call" : "direct", toolName, result.ok(), c, toolLabel);
            }
            if (!result.ok()) {
                callback(respondError(id, result.error()));
            } else {
                callback(respondResult(id, Codec::dump(result.value())));
            }
            MetricsRegistry::instance().observe(
                "voterpool_http_request_duration_seconds",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count());
        });
        return;
    }

    recordErrorMetric(kErrMethodNotFound);
    recordRequestMetrics("direct", method, false, makeLogCtx(false, kErrMethodNotFound), kUnknownToolLabel);
    callback(jsonResponse(errorBody(id, kErrMethodNotFound, "Method not found", Json::Value()), drogon::k200OK));

    MetricsRegistry::instance().observe(
        "voterpool_http_request_duration_seconds",
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
}

}  // namespace voterpool::mcp
