#pragma once

#include <string>
#include <string_view>

// Servers write the same user id with or without dashes, in either case.
inline bool sameUserId(std::string_view left, std::string_view right) {
    const auto canonical = [](std::string_view id) {
        std::string out;
        for (const char c : id)
            if (c != '-') out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
        return out;
    };
    return !left.empty() && canonical(left) == canonical(right);
}

// Rules for pointing a saved login at a new address. The token is only offered to the new
// address once these pass, so a typo cannot hand it to an unrelated server.
// An empty previousId means the old address no longer answers. Returns an empty string to allow.
inline std::string serverMoveRejection(std::string_view previousServer, std::string_view previousId,
                                       std::string_view nextServer, std::string_view nextId) {
    if (nextServer.empty() || nextId.empty()) return "NO JELLYFIN SERVER AT THAT ADDRESS";
    if (!previousId.empty() && previousId != nextId) return "THAT IS A DIFFERENT SERVER";
    if (previousId.empty() && previousServer.starts_with("https://") && !nextServer.starts_with("https://"))
        return "USE AN HTTPS ADDRESS";
    return {};
}
