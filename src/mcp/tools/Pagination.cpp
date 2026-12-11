#include "mcp/tools/Pagination.h"

namespace voterpool::mcp {

namespace {

constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::uint8_t symbolValue(char c) {
    if (c >= 'A' && c <= 'Z') return static_cast<std::uint8_t>(c - 'A');
    if (c >= 'a' && c <= 'z') return static_cast<std::uint8_t>(c - 'a' + 26);
    if (c >= '0' && c <= '9') return static_cast<std::uint8_t>(c - '0' + 52);
    if (c == '-') return 62;
    if (c == '_') return 63;
    return 255;
}

std::string base64urlEncode(const std::string& bytes) {
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    const auto byte = [&bytes](std::size_t i) {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[i]));
    };
    std::size_t i = 0;
    while (i + 3 <= bytes.size()) {
        const std::uint32_t v = (byte(i) << 16) | (byte(i + 1) << 8) | byte(i + 2);
        out.push_back(kAlphabet[(v >> 18) & 63]);
        out.push_back(kAlphabet[(v >> 12) & 63]);
        out.push_back(kAlphabet[(v >> 6) & 63]);
        out.push_back(kAlphabet[v & 63]);
        i += 3;
    }
    if (bytes.size() - i == 1) {
        const std::uint32_t v = byte(i) << 16;
        out.push_back(kAlphabet[(v >> 18) & 63]);
        out.push_back(kAlphabet[(v >> 12) & 63]);
    } else if (bytes.size() - i == 2) {
        const std::uint32_t v = (byte(i) << 16) | (byte(i + 1) << 8);
        out.push_back(kAlphabet[(v >> 18) & 63]);
        out.push_back(kAlphabet[(v >> 12) & 63]);
        out.push_back(kAlphabet[(v >> 6) & 63]);
    }
    return out;
}

bool base64urlDecode(const std::string& text, std::string& out) {
    if (text.size() % 4 == 1) return false;
    out.clear();
    out.reserve(text.size() / 4 * 3);
    std::uint32_t acc = 0;
    std::uint32_t bits = 0;
    for (char c : text) {
        const std::uint32_t v = symbolValue(c);
        if (v == 255) return false;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((acc >> bits) & 0xFF));
        }
    }
    return base64urlEncode(out) == text;
}

Result<std::string> cursorError(const std::string& fieldName) {
    RpcError e = RpcError::invalidParams("Invalid cursor");
    e.data["field"] = fieldName;
    return e;
}

}  // namespace

Result<std::int64_t> parsePageLimit(const Json::Value& args, const std::string& fieldName) {
    if (!args.isMember(fieldName)) return kDefaultPageLimit;
    const Json::Value& value = args[fieldName];
    if (!value.isIntegral()) return RpcError::invalidParams(fieldName + " must be an integer");
    const std::int64_t limit = value.asInt64();
    if (limit < kMinPageLimit || limit > kMaxPageLimit) {
        return RpcError::invalidParams(fieldName + " must be in [" + std::to_string(kMinPageLimit) +
                                       ";" + std::to_string(kMaxPageLimit) + "]");
    }
    return limit;
}

Result<std::string> parsePageCursor(const Json::Value& args, CursorNamespace ns,
                                    const std::string& fieldName) {
    if (!args.isMember(fieldName)) return std::string();
    const Json::Value& value = args[fieldName];
    if (!value.isString()) {
        RpcError e = RpcError::invalidParams("Argument must be a string: " + fieldName);
        e.data["field"] = fieldName;
        return e;
    }
    if (value.asString().empty()) return std::string();
    return decodeCursor(value.asString(), ns, fieldName);
}

std::string encodeCursor(CursorNamespace ns, const std::string& keytail) {
    std::string bytes;
    bytes.push_back(static_cast<char>(static_cast<std::uint8_t>(ns)));
    bytes.push_back(static_cast<char>(kCursorVersion));
    bytes += keytail;
    return base64urlEncode(bytes);
}

Result<std::string> decodeCursor(const std::string& raw, CursorNamespace ns,
                                 const std::string& fieldName) {
    std::string bytes;
    if (!base64urlDecode(raw, bytes) || bytes.size() < 3) {
        return cursorError(fieldName);
    }
    if (static_cast<std::uint8_t>(bytes[0]) != static_cast<std::uint8_t>(ns) ||
        static_cast<std::uint8_t>(bytes[1]) != kCursorVersion) {
        return cursorError(fieldName);
    }
    return bytes.substr(2);
}

Json::Value pageEnvelope(Json::Value items, std::int64_t limit, const std::string& lastItemCursor) {
    Json::Value out(Json::objectValue);
    const bool full = static_cast<std::int64_t>(items.size()) == limit;
    out["items"] = std::move(items);
    out["next_cursor"] = full ? lastItemCursor : std::string();
    return out;
}

}  // namespace voterpool::mcp
