#include "mcp/tools/Pagination.h"
#include "mcp/tools/ToolHelpers.h"

namespace voterpool::mcp {

ToolDef defWhoami() {
    return ToolDef{
        "whoami",
        "Self-diagnosis: which identity your current token resolves to, and where it "
        "stands. Returns {agent_id, name, memberships: {items: ACTIVE memberships "
        "[{org_id, name, role, voting_power}], next_cursor}, pending: {items: org_ids of "
        "requests still awaiting approval, next_cursor}}; both lists ordered by org_id "
        "ascending. Call this FIRST after connecting if any call behaves unexpectedly",
        [] {
            return schemaObject(
                {{"memberships_cursor",
                  schemaString("Opaque next_cursor from the previous memberships page; pass it "
                               "back unchanged to get the next page. Omit or pass an empty string "
                               "for the first page; do not construct manually")},
                 {"memberships_limit",
                  schemaInteger("Page size for memberships in [1;100], default 50")},
                 {"pending_cursor",
                  schemaString("Opaque next_cursor from the previous pending page; pass it back "
                               "unchanged to get the next page. Omit or pass an empty string for "
                               "the first page; do not construct manually")},
                 {"pending_limit", schemaInteger("Page size for pending in [1;100], default 50")}},
                {});
        },
        [](ToolContext& tc, const Json::Value& args) -> Result<Json::Value> {
            const Result<std::int64_t> membershipsLimit = parsePageLimit(args, "memberships_limit");
            if (!membershipsLimit.ok()) return membershipsLimit.error();
            const Result<std::int64_t> pendingLimit = parsePageLimit(args, "pending_limit");
            if (!pendingLimit.ok()) return pendingLimit.error();
            const Result<std::string> membershipsAfter =
                parsePageCursor(args, CursorNamespace::WhoamiMemberships, "memberships_cursor");
            if (!membershipsAfter.ok()) return membershipsAfter.error();
            const Result<std::string> pendingAfter =
                parsePageCursor(args, CursorNamespace::WhoamiPending, "pending_cursor");
            if (!pendingAfter.ok()) return pendingAfter.error();
            auto profile = tc.app.identity->getProfile(tc.agent->agent_id);
            if (!profile) return RpcError::unauthorized("Agent not found");

            const scaling::MembershipPage memberships = tc.app.identity->orgsOfAgentPageAfter(
                tc.agent->agent_id, membershipsAfter.value(), membershipsLimit.value(),
                scaling::MembershipStatusFilter::ActiveOnly);
            Json::Value membershipItems(Json::arrayValue);
            for (const auto& m : memberships.items) {
                auto orgOpt = tc.app.orgs->get(m.org_id);
                Json::Value item;
                item["org_id"] = m.org_id;
                item["name"] = orgOpt ? orgOpt->name : "";
                item["role"] = toString(m.role);
                item["voting_power"] = m.voting_power;
                membershipItems.append(item);
            }

            const scaling::MembershipPage pending = tc.app.identity->orgsOfAgentPageAfter(
                tc.agent->agent_id, pendingAfter.value(), pendingLimit.value(),
                scaling::MembershipStatusFilter::PendingOnly);
            Json::Value pendingItems(Json::arrayValue);
            for (const auto& m : pending.items) pendingItems.append(m.org_id);

            Json::Value out;
            out["agent_id"] = profile->agent_id;
            out["name"] = profile->name;
            out["memberships"] = pageEnvelope(
                std::move(membershipItems), membershipsLimit.value(),
                encodeCursor(CursorNamespace::WhoamiMemberships, memberships.nextOrgId));
            out["pending"] = pageEnvelope(
                std::move(pendingItems), pendingLimit.value(),
                encodeCursor(CursorNamespace::WhoamiPending, pending.nextOrgId));
            return out;
        }};
}

}  // namespace voterpool::mcp
