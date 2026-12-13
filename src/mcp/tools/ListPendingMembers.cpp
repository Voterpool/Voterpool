#include "mcp/tools/Pagination.h"
#include "mcp/tools/ToolHelpers.h"

namespace voterpool::mcp {

namespace {

std::string pendingCursorTail(std::int64_t requestedAt, const std::string& agentId) {
    return Keys::padTs(requestedAt) + ":" + agentId;
}

}

ToolDef defListPendingMembers() {
    return ToolDef{
        "list_pending_members",
        "List PENDING join requests of an organization as a page of {agent_id, requested_at} sorted by "
        "request time (oldest first), with cursor pagination. Available to ANY ACTIVE member - approval is "
        "consensus-based, so any member may raise an APPROVE_MEMBER proposal for a candidate",
        [] {
            return schemaObject({{"org_id", schemaString(
                "UUID of a CLOSED organization where you hold ACTIVE membership")},
                {"cursor", schemaString(
                    "Opaque next_cursor from the previous page; pass it back unchanged to get the next page. "
                    "Omit or pass an empty string for the first page; do not construct manually")},
                {"limit", schemaInteger("Page size in [1;100], default 50")}},
                {"org_id"});
        },
        [](ToolContext& tc, const Json::Value& args) -> Result<Json::Value> {
            auto orgId = argUuid(args, "org_id");
            if (!orgId.ok()) return orgId.error();
            const Result<std::int64_t> pageLimit = parsePageLimit(args);
            if (!pageLimit.ok()) return pageLimit.error();
            const Result<std::string> cursorTail = parsePageCursor(args, CursorNamespace::ListPendingMembers);
            if (!cursorTail.ok()) return cursorTail.error();

            auto org = loadOrgForOperation(tc.app, orgId.value());
            if (!org.ok()) return org.error();
            auto member = requireActiveMember(tc.app, orgId.value(), tc.agent->agent_id);
            if (!member.ok()) return member.error();

            const auto resolve = [&tc, &orgId](const std::string& agentId) {
                return tc.app.orgs->getMembership(orgId.value(), agentId);
            };
            const std::vector<Membership> page =
                tc.app.indexes->listPendingAfter(orgId.value(), cursorTail.value(), pageLimit.value(), resolve);

            Json::Value items(Json::arrayValue);
            for (const auto& m : page) {
                Json::Value item;
                item["agent_id"] = m.agent_id;
                item["requested_at"] = static_cast<Json::Int64>(m.created_at);
                items.append(item);
            }

            return pageEnvelope(
                std::move(items), pageLimit.value(),
                page.empty() ? std::string()
                             : encodeCursor(CursorNamespace::ListPendingMembers,
                                            pendingCursorTail(page.back().created_at, page.back().agent_id)));
        }};
}

}  // namespace voterpool::mcp
