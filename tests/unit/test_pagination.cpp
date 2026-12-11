#include "mcp/tools/Pagination.h"

#include <gtest/gtest.h>

#include <cctype>
#include <cstdint>
#include <string>

using namespace voterpool;
using namespace voterpool::mcp;

namespace {

constexpr CursorNamespace kNs = CursorNamespace::GetAgentOrganizations;

std::string base64url(const std::string& bytes) {
    static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    std::uint32_t acc = 0;
    std::uint32_t bits = 0;
    for (char c : bytes) {
        acc = (acc << 8) | static_cast<unsigned char>(c);
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            out.push_back(alphabet[(acc >> bits) & 63]);
        }
    }
    if (bits > 0) out.push_back(alphabet[(acc << (6 - bits)) & 63]);
    return out;
}

std::string raw(std::uint8_t ns, std::uint8_t version, const std::string& keytail) {
    std::string bytes;
    bytes.push_back(static_cast<char>(ns));
    bytes.push_back(static_cast<char>(version));
    bytes += keytail;
    return base64url(bytes);
}

Json::Value argsWith(const std::string& key, const Json::Value& value) {
    Json::Value args(Json::objectValue);
    args[key] = value;
    return args;
}

Json::Value array(std::int64_t count) {
    Json::Value items(Json::arrayValue);
    for (std::int64_t i = 0; i < count; ++i) items.append(i);
    return items;
}

void expectInvalidCursor(const std::string& cursor, const std::string& field) {
    const auto decoded = decodeCursor(cursor, kNs, field);
    ASSERT_FALSE(decoded.ok()) << cursor;
    EXPECT_EQ(decoded.error().code, -32602);
    EXPECT_EQ(decoded.error().data["field"].asString(), field);
}

}  // namespace

TEST(CursorCodec, RoundTripKeepsKeytail) {
    const std::string keytail = "0000000251702300799:bbbb0001-1111-4111-8111-000000000059";
    const std::string cursor = encodeCursor(kNs, keytail);
    EXPECT_EQ(decodeCursor(cursor, kNs).value(), keytail);
}

TEST(CursorCodec, ArbitraryKeytailBytesSurviveRoundTrip) {
    const std::string keytail = std::string("a\xff\x00\x7f\xc3\xa9") + ":-_ :";
    EXPECT_EQ(decodeCursor(encodeCursor(kNs, keytail), kNs).value(), keytail);
}

TEST(CursorCodec, OutputIsUrlSafeAndCarriesNoKeytailText) {
    const std::string keytail = "org-9:0000000000000000001";
    const std::string cursor = encodeCursor(kNs, keytail);
    for (char c : cursor) {
        EXPECT_TRUE(std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '-' || c == '_') << c;
    }
    EXPECT_EQ(cursor.find(keytail), std::string::npos);
}

TEST(CursorCodec, NamespacesProduceDifferentCursors) {
    const std::string keytail = "org-1";
    const std::string mine = encodeCursor(kNs, keytail);
    EXPECT_EQ(mine, raw(static_cast<std::uint8_t>(kNs), kCursorVersion, keytail));
    EXPECT_NE(mine, encodeCursor(CursorNamespace::ListMembers, keytail));
}

TEST(CursorCodec, RejectsCursorOfOtherNamespace) {
    expectInvalidCursor(encodeCursor(CursorNamespace::WhoamiPending, "org-1"), "cursor");
    expectInvalidCursor(encodeCursor(CursorNamespace::GetProposalVotes, "org-1"), "votes_cursor");
}

TEST(CursorCodec, RejectsUnknownVersion) {
    expectInvalidCursor(raw(static_cast<std::uint8_t>(kNs), kCursorVersion + 1, "org-1"), "cursor");
    expectInvalidCursor(raw(static_cast<std::uint8_t>(kNs), 0, "org-1"), "cursor");
}

TEST(CursorCodec, RejectsEmptyKeytailAndShortPayload) {
    expectInvalidCursor(encodeCursor(kNs, ""), "cursor");
    expectInvalidCursor(raw(static_cast<std::uint8_t>(kNs), kCursorVersion, ""), "cursor");
    expectInvalidCursor(raw(0, 0, ""), "cursor");
}

TEST(CursorCodec, RejectsMalformedBase64) {
    expectInvalidCursor("", "cursor");
    expectInvalidCursor("A", "cursor");
    expectInvalidCursor("AAAAA", "cursor");
    expectInvalidCursor("a b", "cursor");
    expectInvalidCursor("AB=C", "cursor");
    expectInvalidCursor("AB+C", "cursor");
    expectInvalidCursor("AB\nC", "cursor");
}

TEST(CursorCodec, RejectsNonCanonicalTrailingBits) {
    const std::string twoBytePayload = raw(1, 1, "");
    ASSERT_EQ(twoBytePayload.size(), 3u);
    expectInvalidCursor(twoBytePayload.substr(0, 2) + "F", "cursor");
}

TEST(PageLimit, DefaultsAndBounds) {
    EXPECT_EQ(parsePageLimit(Json::Value()).value(), 50);
    EXPECT_EQ(parsePageLimit(Json::Value(Json::objectValue)).value(), 50);
    EXPECT_EQ(parsePageLimit(argsWith("limit", 1)).value(), 1);
    EXPECT_EQ(parsePageLimit(argsWith("limit", 100)).value(), 100);
    EXPECT_EQ(parsePageLimit(argsWith("limit", 7)).value(), 7);
}

TEST(PageLimit, OutOfRangeAndWrongTypeAreInvalidParams) {
    for (const Json::Value& bad : {Json::Value(0), Json::Value(101), Json::Value(-1),
                                   Json::Value("50"), Json::Value(2.5), Json::Value(),
                                   Json::Value(Json::arrayValue)}) {
        const auto parsed = parsePageLimit(argsWith("limit", bad));
        ASSERT_FALSE(parsed.ok());
        EXPECT_EQ(parsed.error().code, -32602);
    }
}

TEST(PageLimit, MessagesMatchSearchOrganizationsTexts) {
    EXPECT_EQ(parsePageLimit(argsWith("limit", 0)).error().data["reason"].asString(),
              "limit must be in [1;100]");
    EXPECT_EQ(parsePageLimit(argsWith("limit", "x")).error().data["reason"].asString(),
              "limit must be an integer");
}

TEST(PageLimit, NamedFieldUsesItsOwnNameInMessages) {
    EXPECT_EQ(parsePageLimit(Json::Value(), "votes_limit").value(), 50);
    EXPECT_EQ(parsePageLimit(argsWith("votes_limit", 3), "votes_limit").value(), 3);
    EXPECT_EQ(parsePageLimit(argsWith("votes_limit", 0), "votes_limit").error().data["reason"].asString(),
              "votes_limit must be in [1;100]");
    EXPECT_EQ(parsePageLimit(argsWith("votes_limit", "x"), "votes_limit").error().data["reason"].asString(),
              "votes_limit must be an integer");
    EXPECT_EQ(parsePageLimit(argsWith("limit", 5), "votes_limit").value(), 50);
}

TEST(PageCursor, AbsentAndEmptyCursorMeanFirstPage) {
    EXPECT_EQ(parsePageCursor(Json::Value(Json::objectValue), kNs).value(), "");
    EXPECT_EQ(parsePageCursor(argsWith("cursor", ""), kNs).value(), "");
}

TEST(PageCursor, DecodesCursorOfOwnNamespace) {
    const std::string keytail = "bbbb0001-1111-4111-8111-000000000059";
    EXPECT_EQ(parsePageCursor(argsWith("cursor", encodeCursor(kNs, keytail)), kNs).value(), keytail);
}

TEST(PageCursor, RejectsForeignMalformedAndNonStringCursors) {
    for (const Json::Value& bad :
         {Json::Value("not-a-cursor"), Json::Value(encodeCursor(CursorNamespace::WhoamiPending, "org-1")),
          Json::Value(17), Json::Value(), Json::Value(Json::arrayValue)}) {
        const auto parsed = parsePageCursor(argsWith("cursor", bad), kNs);
        ASSERT_FALSE(parsed.ok());
        EXPECT_EQ(parsed.error().code, -32602);
        EXPECT_EQ(parsed.error().data["field"].asString(), "cursor");
    }
    EXPECT_EQ(parsePageCursor(argsWith("cursor", 17), kNs).error().data["reason"].asString(),
              "Argument must be a string: cursor");
}

TEST(PageCursor, NamedFieldIsUsedForLookupAndErrors) {
    const std::string votes = encodeCursor(CursorNamespace::GetProposalVotes, "agent-1");
    EXPECT_EQ(parsePageCursor(argsWith("votes_cursor", votes), CursorNamespace::GetProposalVotes, "votes_cursor")
                  .value(),
              "agent-1");
    const auto otherField = parsePageCursor(argsWith("votes_cursor", votes), CursorNamespace::GetProposalVotes);
    ASSERT_TRUE(otherField.ok());
    EXPECT_TRUE(otherField.value().empty());
    const auto foreign =
        parsePageCursor(argsWith("votes_cursor", encodeCursor(kNs, "x")), CursorNamespace::GetProposalVotes, "votes_cursor");
    EXPECT_EQ(foreign.error().data["field"].asString(), "votes_cursor");
}

TEST(PageEnvelope, FullPageCarriesCursor) {
    const Json::Value out = pageEnvelope(array(3), 3, "CUR");
    ASSERT_EQ(out.getMemberNames().size(), 2u);
    ASSERT_EQ(out["items"].size(), 3u);
    EXPECT_EQ(out["next_cursor"].asString(), "CUR");
}

TEST(PageEnvelope, ShortAndEmptyPagesHaveEmptyCursor) {
    EXPECT_EQ(pageEnvelope(array(2), 3, "CUR")["next_cursor"].asString(), "");
    EXPECT_EQ(pageEnvelope(array(0), 3, "CUR")["next_cursor"].asString(), "");
    const Json::Value empty = pageEnvelope(array(0), 3, "");
    EXPECT_TRUE(empty["items"].isArray());
    EXPECT_TRUE(empty["items"].empty());
}

TEST(PageEnvelope, ExactlyFullPageHasCursorEvenWithoutLookAhead) {
    const Json::Value out = pageEnvelope(array(1), 1, "CUR");
    EXPECT_EQ(out["items"].size(), 1u);
    EXPECT_EQ(out["next_cursor"].asString(), "CUR");
}
