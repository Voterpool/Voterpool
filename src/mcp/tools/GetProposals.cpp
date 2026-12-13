#include "mcp/tools/Pagination.h"
#include "mcp/tools/ToolHelpers.h"

namespace voterpool::mcp {

namespace {

std::vector<ProposalStatus> statusesForFilter(const std::string& filter) {
    if (filter == "ACTIVE") return {ProposalStatus::ACTIVE};
    if (filter == "COMPLETED") {
        return {ProposalStatus::PASSED, ProposalStatus::REJECTED, ProposalStatus::EXPIRED};
    }
    return {ProposalStatus::ACTIVE, ProposalStatus::PASSED, ProposalStatus::REJECTED,
            ProposalStatus::EXPIRED};
}

std::string proposalCursorTail(const Proposal& p) {
    return Keys::padTs(Keys::reverseTs(p.created_at)) + ":" + p.proposal_id;
}

}  // namespace

ToolDef defGetProposals() {
    return ToolDef{
        "get_proposals",
        "List proposals of an organization with aggregated vote counters (filter: ACTIVE | COMPLETED | ALL), "
        "newest first, with cursor pagination. Optional updated_since (unix seconds) returns only proposals "
        "created, voted or closed after it - use it for cheap incremental polling",
        [] {
            return schemaObject({{"org_id", schemaString(
                "UUID of your ACTIVE-membership organization")},
                                 {"filter", schemaEnumOf({"ACTIVE", "COMPLETED", "ALL"},
                                     "Case-sensitive. ACTIVE = still votable; COMPLETED = PASSED/REJECTED/EXPIRED; ALL = both. Available to every ACTIVE member")},
                                 {"updated_since", schemaInteger(
                                     "Unix seconds; returns only proposals updated after it - cheap incremental polling")},
                                 {"cursor", schemaString(
                                     "Opaque next_cursor from the previous page; pass it back unchanged to get the "
                                     "next page. Omit or pass an empty string for the first page; do not construct manually")},
                                 {"limit", schemaInteger("Page size in [1;100], default 50")}},
                                {"org_id"});
        },
        [](ToolContext& tc, const Json::Value& args) -> Result<Json::Value> {
            auto orgId = argUuid(args, "org_id");
            if (!orgId.ok()) return orgId.error();
            std::string filter = "ALL";
            if (args.isMember("filter")) {
                if (!args["filter"].isString()) return RpcError::invalidParams("filter must be a string");
                filter = args["filter"].asString();
                if (filter != "ACTIVE" && filter != "COMPLETED" && filter != "ALL")
                    return RpcError::invalidParams("filter must be ACTIVE, COMPLETED or ALL");
            }
            std::int64_t updatedSince = -1;
            if (args.isMember("updated_since")) {
                const Json::Value& us = args["updated_since"];
                if (us.isBool() || !us.isIntegral())
                    return RpcError::invalidParams("updated_since must be a non-negative integer");
                updatedSince = us.asInt64();
                if (updatedSince < 0)
                    return RpcError::invalidParams("updated_since must be a non-negative integer");
            }
            const Result<std::int64_t> pageLimit = parsePageLimit(args);
            if (!pageLimit.ok()) return pageLimit.error();
            const Result<std::string> cursorTail = parsePageCursor(args, CursorNamespace::GetProposals);
            if (!cursorTail.ok()) return cursorTail.error();

            auto orgOpt = tc.app.orgs->get(orgId.value());
            if (!orgOpt) return RpcError::notFound("Organization", orgId.value());
            auto member = requireActiveMember(tc.app, orgId.value(), tc.agent->agent_id);
            if (!member.ok()) return member.error();

            const auto admit = [&updatedSince](const Proposal& p) {
                return updatedSince < 0 || p.updated_at > updatedSince;
            };
            const std::vector<Proposal> page = tc.app.proposals->listByOrgAfter(
                orgId.value(), statusesForFilter(filter), cursorTail.value(), pageLimit.value(), admit);

            Json::Value items(Json::arrayValue);
            for (const auto& p : page) {
                Json::Value item;
                item["proposal_id"] = p.proposal_id;
                item["title"] = p.title;
                item["status"] = toString(p.status);
                item["created_at"] = static_cast<Json::Int64>(p.created_at);
                item["expires_at"] = static_cast<Json::Int64>(p.expires_at);
                item["updated_at"] = static_cast<Json::Int64>(p.updated_at);
                item["yes_power"] = p.yes_power;
                item["no_power"] = p.no_power;
                item["abstain_power"] = p.abstain_power;
                item["voters_count"] = static_cast<Json::Int64>(p.voters_count);
                item["total_voting_power_at_creation"] = p.total_voting_power_at_creation;
                item["eligible_voters_at_creation"] = static_cast<Json::Int64>(p.eligible_voters_at_creation);
                items.append(item);
            }

            return pageEnvelope(
                std::move(items), pageLimit.value(),
                page.empty() ? std::string()
                             : encodeCursor(CursorNamespace::GetProposals, proposalCursorTail(page.back())));
        }};
}

}  // namespace voterpool::mcp
