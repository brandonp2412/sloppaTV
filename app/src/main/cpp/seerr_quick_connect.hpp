#pragma once

#include "jellyfin_types.hpp"

#include <string>
#include <utility>
#include <vector>

struct SeerrQuickConnectRequest {
    std::string code;
    std::string secret;
    std::string csrfCookie;
    std::string csrfToken;
};

enum class SeerrQuickConnectStage {
    None,
    Initiate,
    AuthorizeJellyfin,
    AuthenticateSeerr,
};

struct SeerrQuickConnectResult {
    bool ok = false;
    SeerrQuickConnectStage failedStage = SeerrQuickConnectStage::None;
    std::string sessionCookie;
    std::string error;
};

template <typename Initiate, typename Authorize, typename Authenticate>
SeerrQuickConnectResult runSeerrQuickConnect(Initiate&& initiate, Authorize&& authorize, Authenticate&& authenticate) {
    auto initiated = std::forward<Initiate>(initiate)();
    if (!initiated.ok) {
        return {
            .ok = false,
            .failedStage = SeerrQuickConnectStage::Initiate,
            .sessionCookie = {},
            .error = std::move(initiated.error),
        };
    }

    auto authorized = std::forward<Authorize>(authorize)(initiated.value.code);
    if (!authorized.ok || !authorized.value) {
        return {
            .ok = false,
            .failedStage = SeerrQuickConnectStage::AuthorizeJellyfin,
            .sessionCookie = {},
            .error = std::move(authorized.error),
        };
    }

    auto authenticated = std::forward<Authenticate>(authenticate)(initiated.value);
    if (!authenticated.ok) {
        return {
            .ok = false,
            .failedStage = SeerrQuickConnectStage::AuthenticateSeerr,
            .sessionCookie = {},
            .error = std::move(authenticated.error),
        };
    }

    return {
        .ok = true,
        .failedStage = SeerrQuickConnectStage::None,
        .sessionCookie = std::move(authenticated.value),
        .error = {},
    };
}

// Seerr's Quick Connect code has to be authorized on the Jellyfin server that
// Seerr itself is linked to. When the active profile is on another server (a
// Remux server has no Quick Connect authorize endpoint), fall back to the other
// saved profiles so Seerr still connects. The active session always goes first.
inline std::vector<JellyfinSession> seerrQuickConnectAuthorizers(const JellyfinSession& current,
                                                                 const std::vector<JellyfinSession>& saved) {
    std::vector<JellyfinSession> out;
    out.push_back(current);
    for (const auto& session : saved) {
        if (!session.valid() || session.server == current.server) continue;
        bool duplicate = false;
        for (const auto& existing : out) {
            if (existing.server == session.server && existing.userId == session.userId) duplicate = true;
        }
        if (!duplicate) out.push_back(session);
    }
    return out;
}

template <typename Authorize>
ApiValueResult<bool> authorizeSeerrQuickConnectCode(const std::vector<JellyfinSession>& authorizers,
                                                    const std::string& code, Authorize&& authorize) {
    ApiValueResult<bool> first;
    first.ok = false;
    first.value = false;
    first.error = "No Jellyfin login to authorize Seerr";
    bool haveFirst = false;
    for (const auto& session : authorizers) {
        auto result = authorize(session, code);
        if (result.ok && result.value) return result;
        if (!haveFirst) {
            first = std::move(result);
            haveFirst = true;
        }
    }
    return first;
}
