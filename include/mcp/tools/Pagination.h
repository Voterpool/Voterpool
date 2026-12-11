#pragma once

#include "core/Result.h"

#include <cstdint>
#include <string>

namespace voterpool::mcp {

inline constexpr std::int64_t kMinPageLimit = 1;
inline constexpr std::int64_t kDefaultPageLimit = 50;
inline constexpr std::int64_t kMaxPageLimit = 100;

inline constexpr std::uint8_t kCursorVersion = 1;

enum class CursorNamespace : std::uint8_t {
    GetAgentOrganizations = 1,
    WhoamiMemberships = 2,
    WhoamiPending = 3,
    GetProposals = 4,
    ListPendingMembers = 5,
    ListMembers = 6,
    GetProposalVotes = 7,
};

Result<std::int64_t> parsePageLimit(const Json::Value& args, const std::string& fieldName = "limit");
Result<std::string> parsePageCursor(const Json::Value& args, CursorNamespace ns,
                                    const std::string& fieldName = "cursor");
std::string encodeCursor(CursorNamespace ns, const std::string& keytail);
Result<std::string> decodeCursor(const std::string& raw, CursorNamespace ns,
                                 const std::string& fieldName = "cursor");
Json::Value pageEnvelope(Json::Value items, std::int64_t limit, const std::string& lastItemCursor);

}  // namespace voterpool::mcp
