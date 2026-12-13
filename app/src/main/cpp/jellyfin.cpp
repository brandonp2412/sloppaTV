#include "jellyfin.hpp"
#include "server_move_policy.hpp"
#include "audio_policy.hpp"
#include "home_resume_merge.hpp"
#include "home_screen.hpp"
#include "jellyfin_item_parser.hpp"
#include "json_boolean.hpp"
#include "jellyfin_media_segment_parser.hpp"
#include "jni_env.hpp"
#include "media_player_policy.hpp"
#include "playback_info.hpp"
#include "playback_profile.hpp"

#include <android/log.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <future>
#include <iomanip>
#include <sstream>

using nlohmann::json;

namespace {
constexpr const char* kTag = "sloppaTV/api";
constexpr const char* kClientName = "sloppaTV";
constexpr const char* kClientVersion = "0.1.0";
constexpr const char* kDeviceName = "Android TV";

std::string apiError(const HttpResponse& response) {
    if (!response.error.empty()) return response.error;
    std::string detail;
    try {
        if (!response.body.empty()) {
            const auto body = json::parse(response.body);
            detail = body.value("Message", body.value("message", std::string{}));
        }
    } catch (...) {
        detail.clear();
    }
    std::string result = "HTTP " + std::to_string(response.status);
    if (!detail.empty()) result += ": " + detail;
    return result;
}

void parseRemuxPrefetch(const json& data, RemuxPrefetchStatus& stats) {
    stats.currentCachedBytes = data.value("currentCachedBytes", uint64_t{0});
    stats.currentTotalBytes = data.value("currentTotalBytes", uint64_t{0});
    stats.nextCachedBytes = data.contains("nextCachedBytes") && data["nextCachedBytes"].is_number_unsigned()
                                ? data["nextCachedBytes"].get<uint64_t>()
                                : 0;
    stats.nextTotalBytes = data.contains("nextTotalBytes") && data["nextTotalBytes"].is_number_unsigned()
                               ? data["nextTotalBytes"].get<uint64_t>()
                               : 0;
    stats.downloadMiBps = data.value("downloadMibps", 0.0);
    stats.livePeers = data.value("livePeers", uint64_t{0});
    stats.startupRequiredBytes = data.value("startupRequiredBytes", uint64_t{0});
    stats.startupReadableBytes = data.value("startupReadableBytes", uint64_t{0});
    stats.startupReady = data.value("startupReady", false);
}

std::string addApiKey(std::string url, const std::string& token) {
    if (token.empty() || url.find("api_key=") != std::string::npos) return url;
    url += url.find('?') == std::string::npos ? "?" : "&";
    url += "api_key=" + token;
    return url;
}

std::string firstContainer(std::string container) {
    const auto comma = container.find(',');
    if (comma != std::string::npos) container.resize(comma);
    container.erase(
        std::remove_if(container.begin(), container.end(), [](unsigned char c) { return !std::isalnum(c); }),
        container.end());
    return container.empty() ? "mp4" : container;
}

bool isScopedVideoItem(const JellyfinItem& item) {
    return item.type == "Movie" || item.type == "Series" || item.type == "Episode";
}

bool isScopedVideoCollection(const JellyfinItem& item) {
    if (item.collectionType.empty()) return true;
    return item.collectionType == "movies" || item.collectionType == "tvshows" || item.collectionType == "mixed" ||
           item.collectionType == "boxsets";
}

void retainScopedVideoItems(std::vector<JellyfinItem>& items) {
    items.erase(
        std::remove_if(items.begin(), items.end(), [](const JellyfinItem& item) { return !isScopedVideoItem(item); }),
        items.end());
}
} // namespace

JellyfinClient::JellyfinClient(JavaVM* vm, jobject activity) : http_(vm, activity), vm_(vm) {
    if (!vm_ || !activity) return;
    ScopedJniEnv scoped(vm_);
    JNIEnv* env = scoped.get();
    if (!env) return;
    activity_ = env->NewGlobalRef(activity);
    if (env->ExceptionCheck() || !activity_) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (activity_) env->DeleteGlobalRef(activity_);
        activity_ = nullptr;
    }
}

JellyfinClient::~JellyfinClient() {
    if (!activity_) return;
    ScopedJniEnv scoped(vm_);
    JNIEnv* env = scoped.get();
    if (env) env->DeleteGlobalRef(activity_);
    activity_ = nullptr;
}

DeviceCodecSupport JellyfinClient::ensureDeviceCodecSupport() const {
    std::call_once(codecSupportOnce_, [this] {
        __android_log_print(ANDROID_LOG_INFO, kTag, "Device capability probe started");
        DeviceCodecSupport support = queryDeviceCodecSupport(vm_, activity_);
        {
            std::scoped_lock lock(codecSupportMutex_);
            codecSupport_ = support;
        }
        __android_log_print(ANDROID_LOG_INFO, kTag,
                            "Device capability probe complete h264=%d hevc=%d av1=%d maxAudio=%d", support.h264 ? 1 : 0,
                            support.hevc ? 1 : 0, support.av1 ? 1 : 0, support.maxAudioOutputChannels);
    });
    std::scoped_lock lock(codecSupportMutex_);
    return codecSupport_;
}

void JellyfinClient::warmDeviceCodecSupport() const {
    (void)ensureDeviceCodecSupport();
}

DeviceCodecSupport JellyfinClient::deviceCodecSupport() const {
    std::scoped_lock lock(codecSupportMutex_);
    return codecSupport_;
}

std::string JellyfinClient::normalizeServer(std::string value) const {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) value.erase(value.begin());
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.pop_back();
    while (!value.empty() && value.back() == '/') value.pop_back();
    if (!value.empty() && value.find("://") == std::string::npos) value = "https://" + value;
    return value;
}

std::string JellyfinClient::discoverServerBase(const std::string& value, const std::string& deviceId) const {
    const std::string normalized = normalizeServer(value);
    if (normalized.empty()) return {};

    std::vector<std::string> candidates{normalized};
    if (normalized.size() < 9 || normalized.substr(normalized.size() - 9) != "/jellyfin") {
        candidates.push_back(normalized + "/jellyfin");
    }

    for (const auto& candidate : candidates) {
        const auto response = http_.request("GET", candidate + "/System/Info/Public", headers(nullptr, deviceId));
        if (!response.ok() || response.body.empty()) continue;
        try {
            const auto data = json::parse(response.body);
            if (data.is_object() && data.contains("Version") && data.contains("Id")) {
                return candidate;
            }
        } catch (...) {
            // A root URL with a configured Jellyfin BaseUrl may redirect to the web UI.
            // Ignore non-JSON responses and try the conventional /jellyfin base path.
        }
    }
    return {};
}

std::string JellyfinClient::authorization(const JellyfinSession* session, const std::string& deviceId) const {
    std::ostringstream out;
    out << "MediaBrowser ";
    out << "Client=\"" << kClientName << "\",";
    out << "Version=\"" << kClientVersion << "\",";
    out << "DeviceId=\"" << deviceId << "\",";
    out << "Device=\"" << kDeviceName << "\"";
    if (session && !session->token.empty()) out << ",Token=\"" << session->token << "\"";
    return out.str();
}

std::map<std::string, std::string> JellyfinClient::headers(const JellyfinSession* session,
                                                           const std::string& deviceId) const {
    std::map<std::string, std::string> result{
        {"Accept", "application/json"},
        {"Content-Type", "application/json"},
        {"Authorization", authorization(session, deviceId)},
        {"User-Agent", "sloppaTV/0.1.0"},
    };
    if (session && !session->token.empty()) result["X-Emby-Token"] = session->token;
    return result;
}

std::string JellyfinClient::urlEncode(const std::string& value) const {
    std::ostringstream escaped;
    escaped << std::uppercase << std::hex;
    for (const unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            escaped << static_cast<char>(c);
        } else {
            escaped << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
        }
    }
    return escaped.str();
}

ApiValueResult<JellyfinSession> JellyfinClient::parseAuthenticationResult(const HttpResponse& response,
                                                                          const std::string& server,
                                                                          const std::string& deviceId,
                                                                          const std::string& fallbackUsername) const {
    ApiValueResult<JellyfinSession> result;
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }

    try {
        const auto data = json::parse(response.body);
        JellyfinSession session;
        session.server = server;
        session.username = fallbackUsername;
        session.deviceId = deviceId;
        session.token = data.value("AccessToken", std::string{});
        if (data.contains("User") && data["User"].is_object()) {
            session.userId = data["User"].value("Id", std::string{});
            session.username = data["User"].value("Name", session.username);
        }
        if (!session.valid()) {
            result.error = "Jellyfin login returned an incomplete session";
            return result;
        }
        result.value = std::move(session);
        result.ok = true;
    } catch (const std::exception& e) {
        result.error = std::string("Invalid login response: ") + e.what();
    }
    return result;
}

ApiValueResult<JellyfinSession> JellyfinClient::login(std::string server, const std::string& username,
                                                      const std::string& password, const std::string& deviceId) const {
    ApiValueResult<JellyfinSession> result;
    server = normalizeServer(std::move(server));
    std::string normalizedUsername = username;
    while (!normalizedUsername.empty() && std::isspace(static_cast<unsigned char>(normalizedUsername.front()))) {
        normalizedUsername.erase(normalizedUsername.begin());
    }
    while (!normalizedUsername.empty() && std::isspace(static_cast<unsigned char>(normalizedUsername.back()))) {
        normalizedUsername.pop_back();
    }
    if (server.empty() || normalizedUsername.empty()) {
        result.error = "Server and username are required";
        return result;
    }

    const std::string discoveredServer = discoverServerBase(server, deviceId);
    if (discoveredServer.empty()) {
        result.error = "Could not find a Jellyfin server at that address";
        return result;
    }
    server = discoveredServer;

    json body = {
        {"Username", normalizedUsername},
        {"Pw", password},
    };
    const HttpResponse response =
        http_.request("POST", server + "/Users/AuthenticateByName", headers(nullptr, deviceId), body.dump());
    return parseAuthenticationResult(response, server, deviceId, normalizedUsername);
}

ApiValueResult<QuickConnectRequest> JellyfinClient::initiateQuickConnect(std::string server,
                                                                         const std::string& deviceId) const {
    ApiValueResult<QuickConnectRequest> result;
    server = normalizeServer(std::move(server));
    if (server.empty()) {
        result.error = "Server is required";
        return result;
    }

    const std::string discoveredServer = discoverServerBase(server, deviceId);
    if (discoveredServer.empty()) {
        result.error = "Could not find a Jellyfin server at that address";
        return result;
    }
    server = discoveredServer;

    const auto enabled = http_.request("GET", server + "/QuickConnect/Enabled", headers(nullptr, deviceId));
    if (!enabled.ok()) {
        result.error = apiError(enabled);
        return result;
    }
    const auto quickConnectEnabled = parseJsonBoolean(enabled.body);
    if (!quickConnectEnabled.has_value()) {
        result.error = "Invalid Quick Connect enabled response";
        return result;
    }
    if (!*quickConnectEnabled) {
        result.error = "Quick Connect is disabled on this Jellyfin server";
        return result;
    }

    const auto response = http_.request("POST", server + "/QuickConnect/Initiate", headers(nullptr, deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }

    try {
        const auto data = json::parse(response.body);
        QuickConnectRequest request;
        request.server = server;
        request.secret = data.value("Secret", std::string{});
        request.code = data.value("Code", std::string{});
        if (request.secret.empty() || request.code.empty()) {
            result.error = "Quick Connect returned an incomplete request";
            return result;
        }
        result.value = std::move(request);
        result.ok = true;
    } catch (const std::exception& e) {
        result.error = std::string("Invalid Quick Connect response: ") + e.what();
    }
    return result;
}

ApiValueResult<bool> JellyfinClient::pollQuickConnect(const QuickConnectRequest& request,
                                                      const std::string& deviceId) const {
    ApiValueResult<bool> result;
    if (request.server.empty() || request.secret.empty()) {
        result.error = "Quick Connect request is incomplete";
        return result;
    }
    const auto response =
        http_.request("GET", request.server + "/QuickConnect/Connect?secret=" + urlEncode(request.secret),
                      headers(nullptr, deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    try {
        const auto data = json::parse(response.body);
        result.value = jsonBooleanValue(data, "Authenticated", false);
        result.ok = true;
    } catch (const std::exception& e) {
        result.error = std::string("Invalid Quick Connect state response: ") + e.what();
    }
    return result;
}

ApiValueResult<bool> JellyfinClient::authorizeQuickConnectCode(const JellyfinSession& session,
                                                               const std::string& code) const {
    ApiValueResult<bool> result;
    if (!session.valid() || code.empty()) {
        result.error = "Quick Connect authorization is incomplete";
        return result;
    }
    const auto response = http_.request("POST", session.server + "/QuickConnect/Authorize?code=" + urlEncode(code),
                                        headers(&session, session.deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    const auto authorized = parseJsonBoolean(response.body);
    if (!authorized.has_value()) {
        result.error = "Invalid Quick Connect authorization response";
        return result;
    }
    result.value = *authorized;
    result.ok = result.value;
    if (!result.ok) result.error = "Jellyfin rejected the Seerr Quick Connect code";
    return result;
}

ApiValueResult<JellyfinSession> JellyfinClient::completeQuickConnect(const QuickConnectRequest& request,
                                                                     const std::string& deviceId) const {
    if (request.server.empty() || request.secret.empty()) {
        ApiValueResult<JellyfinSession> result;
        result.error = "Quick Connect request is incomplete";
        return result;
    }
    const json body = {{"Secret", request.secret}};
    const auto response = http_.request("POST", request.server + "/Users/AuthenticateWithQuickConnect",
                                        headers(nullptr, deviceId), body.dump());
    return parseAuthenticationResult(response, request.server, deviceId, "");
}

ApiValueResult<std::vector<JellyfinItem>> JellyfinClient::parseItemList(const HttpResponse& response) const {
    ApiValueResult<std::vector<JellyfinItem>> result;
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    try {
        const auto data = json::parse(response.body);
        const auto& items = data.contains("Items") ? data["Items"] : data;
        if (!items.is_array()) {
            result.error = "Jellyfin item response did not contain an Items array";
            return result;
        }
        result.value = parseJellyfinItems(items);
        result.ok = true;
    } catch (const std::exception& e) {
        result.error = std::string("Unable to parse Jellyfin items: ") + e.what();
    }
    return result;
}

ApiValueResult<std::string> JellyfinClient::findMovedServer(const JellyfinSession& session,
                                                            const std::string& address) const {
    ApiValueResult<std::string> result;
    const auto serverId = [&](const std::string& base) {
        const auto response = http_.request("GET", base + "/System/Info/Public", headers(nullptr, session.deviceId));
        if (!response.ok()) return std::string{};
        const auto data = json::parse(response.body, nullptr, false);
        if (!data.is_object() || !data.contains("Id") || !data["Id"].is_string()) return std::string{};
        return data["Id"].get<std::string>();
    };

    const std::string next = discoverServerBase(address, session.deviceId);
    const std::string nextId = next.empty() ? std::string{} : serverId(next);
    const std::string previousId = serverId(session.server);
    result.error = serverMoveRejection(session.server, previousId, next, nextId);
    if (!result.error.empty()) return result;

    const auto me = http_.request("GET", next + "/Users/Me", headers(&session, session.deviceId));
    if (!me.ok()) {
        result.error = "THAT SERVER DID NOT ACCEPT THIS LOGIN: " + apiError(me);
        return result;
    }
    const auto user = json::parse(me.body, nullptr, false);
    if (!user.is_object() || !user.contains("Id") || !user["Id"].is_string() ||
        !sameUserId(user["Id"].get<std::string>(), session.userId)) {
        result.error = "THAT LOGIN BELONGS TO A DIFFERENT USER THERE";
        return result;
    }
    result.value = next;
    result.ok = true;
    return result;
}

ApiValueResult<JellyfinServerInfo> JellyfinClient::getServerInfo(const JellyfinSession& session) const {
    ApiValueResult<JellyfinServerInfo> result;
    if (session.server.empty()) {
        result.error = "Server info request is incomplete";
        return result;
    }
    const auto response =
        http_.request("GET", session.server + "/System/Info/Public", headers(nullptr, session.deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    try {
        const auto data = json::parse(response.body);
        result.value.name = data.value("ServerName", std::string{});
        result.value.version = data.value("Version", std::string{});
        result.value.productName = data.value("ProductName", std::string{});
        result.value.operatingSystem = data.value("OperatingSystem", std::string{});
        result.value.isRemux = data.contains("RemuxVersion") && data["RemuxVersion"].is_string();
        result.ok = true;
    } catch (const std::exception& e) {
        result.error = std::string("Unable to parse server info: ") + e.what();
    }
    return result;
}

ApiValueResult<JellyfinHomeData> JellyfinClient::loadHomeCore(const JellyfinSession& session) const {
    ApiValueResult<JellyfinHomeData> result;
    if (!session.valid()) {
        result.error = "Not logged in";
        return result;
    }

    const std::string common = "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                               "&EnableTotalRecordCount=false";
    auto addWarning = [&](const std::string& warning) {
        if (!result.value.warning.empty()) result.value.warning += " | ";
        result.value.warning += warning;
    };

    auto viewsFuture = std::async(std::launch::async, [this, &session] { return loadViews(session); });
    auto resumeFuture = std::async(std::launch::async, [this, &session, &common] {
        auto resume = parseItemList(
            http_.request("GET",
                          session.server + "/Users/" + session.userId +
                              "/Items/Resume?Limit=30&MediaTypes=Video&ExcludeItemTypes=AudioBook" + common,
                          headers(&session, session.deviceId)));
        // The Resume index may exclude short sessions even though the item's
        // UserData has a playable position. Import other unfinished episodes
        // even if Resume already contains a different, resumable episode.
        auto fallback = parseItemList(http_.request(
            "GET",
            session.server + "/Users/" + session.userId + "/Items?Recursive=true&IncludeItemTypes=Movie,Episode" +
                "&SortBy=DatePlayed&SortOrder=Descending&Limit=100&EnableUserData=true" + common,
            headers(&session, session.deviceId)));
        if (!fallback.ok) return std::pair{std::move(resume), std::vector<JellyfinItem>{}};
        if (!resume.ok) {
            resume.value.clear();
            resume.error.clear();
            resume.ok = true;
        }
        mergeHomeResumeCandidates(resume.value, fallback.value);
        // Preserve completed episodes as evidence for reconciling local stop snapshots.
        return std::pair{std::move(resume), std::move(fallback.value)};
    });

    auto nextUpFuture = std::async(std::launch::async, [this, &session, &common] {
        return parseItemList(http_.request("GET",
                                           session.server + "/Shows/NextUp?UserId=" + session.userId +
                                               "&Limit=30&EnableResumable=false&EnableUserData=true" + common,
                                           headers(&session, session.deviceId)));
    });

    auto views = viewsFuture.get();
    if (!views.ok) {
        result.error = "Libraries: " + views.error;
        return result;
    }
    result.value.views = std::move(views.value);
    if (!result.value.views.empty()) {
        result.value.rows.push_back({"My Media", result.value.views});
    }

    auto [resume, recentPlayback] = resumeFuture.get();
    result.value.recentPlayback = std::move(recentPlayback);
    if (resume.ok) {
        if (!resume.value.empty()) result.value.rows.push_back({"Continue Watching", std::move(resume.value)});
    } else {
        addWarning("Continue Watching unavailable");
    }

    auto nextUp = nextUpFuture.get();
    if (nextUp.ok) {
        if (!nextUp.value.empty()) result.value.rows.push_back({"Next Up", std::move(nextUp.value)});
    } else {
        addWarning("Next Up unavailable");
    }

    result.ok = true;
    return result;
}

ApiValueResult<JellyfinHomeData> JellyfinClient::loadHomeSecondary(const JellyfinSession& session,
                                                                   const std::vector<JellyfinItem>& views) const {
    ApiValueResult<JellyfinHomeData> result;
    if (!session.valid()) {
        result.error = "Not logged in";
        return result;
    }
    result.value.views = views;

    const std::string common = "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                               "&EnableTotalRecordCount=false";
    auto addWarning = [&](const std::string& warning) {
        if (!result.value.warning.empty()) result.value.warning += " | ";
        result.value.warning += warning;
    };

    std::vector<JellyfinItem> latestViews;
    std::vector<std::future<ApiValueResult<std::vector<JellyfinItem>>>> latestFutures;
    latestViews.reserve(views.size());
    latestFutures.reserve(views.size());
    for (const auto& view : views) {
        if (view.id.empty()) continue;
        latestViews.push_back(view);
        latestFutures.push_back(std::async(std::launch::async, [this, &session, &common, view] {
            const std::string url = session.server + "/Users/" + session.userId + "/Items/Latest" +
                                    "?ParentId=" + urlEncode(view.id) + "&Limit=24&GroupItems=true" + common;
            auto latest = parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
            if (latest.ok) retainScopedVideoItems(latest.value);
            return latest;
        }));
    }

    auto recommendedFuture = std::async(std::launch::async, [this, &session, &common] {
        return parseItemList(http_.request("GET",
                                           session.server + "/Users/" + session.userId +
                                               "/Items?Recursive=true&IncludeItemTypes=Movie,Series"
                                               "&Limit=30&SortBy=Random&EnableTotalRecordCount=false" +
                                               common,
                                           headers(&session, session.deviceId)));
    });
    auto favoritesFuture = std::async(std::launch::async, [this, &session, &common] {
        return parseItemList(
            http_.request("GET",
                          session.server + "/Users/" + session.userId +
                              "/Items?Recursive=true&Filters=IsFavorite"
                              "&IncludeItemTypes=Movie,Series,Episode&Limit=30&SortBy=SortName&SortOrder=Ascending" +
                              common,
                          headers(&session, session.deviceId)));
    });

    for (size_t index = 0; index < latestFutures.size(); ++index) {
        auto latest = latestFutures[index].get();
        const auto& view = latestViews[index];
        if (!latest.ok) {
            addWarning("Recently added " + view.name + " unavailable");
            continue;
        }
        if (!latest.value.empty()) {
            result.value.rows.push_back({"Latest " + view.name, std::move(latest.value)});
        }
    }

    auto recommended = recommendedFuture.get();
    if (recommended.ok) {
        if (!recommended.value.empty()) result.value.rows.push_back({"Recommended", std::move(recommended.value)});
    }
    // Recommendations are optional discovery content. Some Jellyfin-compatible
    // servers (including Remux) do not implement randomly sorted item queries;
    // don't turn that missing endpoint into a login-time error banner.

    auto favorites = favoritesFuture.get();
    if (favorites.ok) {
        if (!favorites.value.empty()) result.value.rows.push_back({"Favorites", std::move(favorites.value)});
    } else {
        addWarning("Favorites unavailable");
    }

    result.ok = true;
    return result;
}

ApiValueResult<std::vector<JellyfinItem>> JellyfinClient::loadViews(const JellyfinSession& session) const {
    if (!session.valid()) {
        ApiValueResult<std::vector<JellyfinItem>> result;
        result.error = "Not logged in";
        return result;
    }
    auto result = parseItemList(
        http_.request("GET", session.server + "/Users/" + session.userId + "/Views?IncludeExternalContent=false",
                      headers(&session, session.deviceId)));
    if (result.ok) {
        result.value.erase(std::remove_if(result.value.begin(), result.value.end(),
                                          [](const JellyfinItem& item) { return !isScopedVideoCollection(item); }),
                           result.value.end());
    }
    return result;
}

ApiValueResult<std::vector<JellyfinItem>> JellyfinClient::browseLibrary(const JellyfinSession& session,
                                                                        const std::string& parentId, int startIndex,
                                                                        int limit) const {
    if (!session.valid() || parentId.empty()) {
        ApiValueResult<std::vector<JellyfinItem>> result;
        result.error = "Library browse request is incomplete";
        return result;
    }
    const std::string url =
        session.server + "/Users/" + session.userId + "/Items" + "?ParentId=" + urlEncode(parentId) +
        "&Recursive=false&SortBy=SortName&SortOrder=Ascending" +
        "&IncludeItemTypes=Movie,Series,Episode,Season,Folder,BoxSet" +
        "&StartIndex=" + std::to_string(std::max(0, startIndex)) + "&Limit=" + std::to_string(std::max(1, limit)) +
        "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
        "&EnableTotalRecordCount=false";
    return parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
}

ApiValueResult<std::vector<JellyfinItem>> JellyfinClient::browseVideoFilter(const JellyfinSession& session,
                                                                            const JellyfinItem& library, int startIndex,
                                                                            int limit, bool favorites,
                                                                            const std::string& genre,
                                                                            const std::string& nameStartsWith) const {
    if (!session.valid() || library.id.empty()) {
        ApiValueResult<std::vector<JellyfinItem>> result;
        result.error = "Filtered browse request is incomplete";
        return result;
    }
    std::string includeTypes = "Movie,Series";
    if (library.collectionType == "movies")
        includeTypes = "Movie";
    else if (library.collectionType == "tvshows")
        includeTypes = "Series";
    else if (library.collectionType == "boxsets")
        includeTypes = "BoxSet";

    std::string url = session.server + "/Users/" + session.userId + "/Items" + "?ParentId=" + urlEncode(library.id) +
                      "&Recursive=true&SortBy=SortName&SortOrder=Ascending" + "&IncludeItemTypes=" + includeTypes +
                      "&StartIndex=" + std::to_string(std::max(0, startIndex)) +
                      "&Limit=" + std::to_string(std::max(1, limit)) +
                      "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                      "&EnableTotalRecordCount=false";
    if (favorites) url += "&Filters=IsFavorite";
    if (!genre.empty()) url += "&Genres=" + urlEncode(genre);
    if (!nameStartsWith.empty()) url += "&NameStartsWith=" + urlEncode(nameStartsWith);
    return parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
}

ApiValueResult<std::vector<JellyfinItem>> JellyfinClient::listGenres(const JellyfinSession& session,
                                                                     const JellyfinItem& library, int limit) const {
    if (!session.valid() || library.id.empty()) {
        ApiValueResult<std::vector<JellyfinItem>> result;
        result.error = "Genre request is incomplete";
        return result;
    }
    std::string includeTypes = "Movie,Series";
    if (library.collectionType == "movies")
        includeTypes = "Movie";
    else if (library.collectionType == "tvshows")
        includeTypes = "Series";
    const std::string url = session.server + "/Genres" + "?UserId=" + urlEncode(session.userId) +
                            "&ParentId=" + urlEncode(library.id) + "&Recursive=true&IncludeItemTypes=" + includeTypes +
                            "&SortBy=SortName&SortOrder=Ascending" + "&Limit=" + std::to_string(std::max(1, limit)) +
                            "&EnableTotalRecordCount=false";
    return parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
}

ApiValueResult<std::vector<JellyfinItem>> JellyfinClient::browseCollections(const JellyfinSession& session,
                                                                            int startIndex, int limit) const {
    if (!session.valid()) {
        ApiValueResult<std::vector<JellyfinItem>> result;
        result.error = "Collections request requires login";
        return result;
    }
    const std::string url = session.server + "/Users/" + session.userId + "/Items" +
                            "?Recursive=true&IncludeItemTypes=BoxSet&SortBy=SortName&SortOrder=Ascending" +
                            "&StartIndex=" + std::to_string(std::max(0, startIndex)) +
                            "&Limit=" + std::to_string(std::max(1, limit)) +
                            "&Fields=ProviderIds"
                            "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                            "&EnableTotalRecordCount=false";
    return parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
}

ApiValueResult<std::vector<JellyfinItem>>
JellyfinClient::browseCollectionMembersFallback(const JellyfinSession& session, const JellyfinItem& collection) const {
    ApiValueResult<std::vector<JellyfinItem>> result;
    if (!session.valid() || collection.type != "BoxSet" || collection.tmdbId.empty()) {
        result.ok = true;
        return result;
    }

    const std::string url = session.server + "/Users/" + session.userId + "/Items" +
                            "?Recursive=true&IncludeItemTypes=Movie&SortBy=SortName&SortOrder=Ascending"
                            "&Fields=ProviderIds"
                            "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                            "&EnableTotalRecordCount=false&Limit=5000";
    auto allMovies = parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
    if (!allMovies.ok) return allMovies;

    result.value.reserve(allMovies.value.size());
    for (auto& movie : allMovies.value) {
        if (movie.tmdbCollectionId == collection.tmdbId) result.value.push_back(std::move(movie));
    }
    result.ok = true;
    return result;
}

ApiValueResult<std::vector<JellyfinItem>> JellyfinClient::search(const JellyfinSession& session,
                                                                 const std::string& query) const {
    if (query.empty()) {
        ApiValueResult<std::vector<JellyfinItem>> result;
        result.ok = true;
        return result;
    }
    const std::string url = session.server + "/Items?UserId=" + session.userId +
                            "&Recursive=true&SearchTerm=" + urlEncode(query) +
                            "&IncludeItemTypes=Movie,Series,Episode&Limit=60"
                            "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                            "&EnableTotalRecordCount=false";
    return parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
}

ApiValueResult<JellyfinItem> JellyfinClient::getItem(const JellyfinSession& session, const std::string& itemId) const {
    ApiValueResult<JellyfinItem> result;
    const auto response = http_.request("GET",
                                        session.server + "/Users/" + session.userId + "/Items/" + itemId +
                                            "?Fields=MediaSources,MediaStreams,Overview,Genres,People,ProductionYear,"
                                            "CommunityRating,OfficialRating,CanDelete,Trickplay",
                                        headers(&session, session.deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    try {
        result.value = parseJellyfinItem(json::parse(response.body));
        result.ok = !result.value.id.empty();
        if (!result.ok) result.error = "Jellyfin returned an empty item";
    } catch (const std::exception& e) {
        result.error = std::string("Unable to parse item: ") + e.what();
    }
    return result;
}

ApiValueResult<std::vector<JellyfinItem>> JellyfinClient::getSimilar(const JellyfinSession& session,
                                                                     const std::string& itemId, int limit) const {
    if (!session.valid() || itemId.empty()) {
        ApiValueResult<std::vector<JellyfinItem>> result;
        result.error = "Similar-items request is incomplete";
        return result;
    }
    const std::string url = session.server + "/Items/" + urlEncode(itemId) + "/Similar" +
                            "?UserId=" + urlEncode(session.userId) +
                            "&Limit=" + std::to_string(std::clamp(limit, 1, 60)) +
                            "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                            "&EnableTotalRecordCount=false";
    auto result = parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
    if (result.ok) retainScopedVideoItems(result.value);
    return result;
}

ApiValueResult<std::vector<JellyfinItem>>
JellyfinClient::getItemsForPerson(const JellyfinSession& session, const std::string& personId, int limit) const {
    if (!session.valid() || personId.empty()) {
        ApiValueResult<std::vector<JellyfinItem>> result;
        result.error = "Person-items request is incomplete";
        return result;
    }
    const std::string url = session.server + "/Users/" + session.userId + "/Items" +
                            "?Recursive=true&PersonIds=" + urlEncode(personId) + "&IncludeItemTypes=Movie,Series" +
                            "&SortBy=ProductionYear,SortName&SortOrder=Descending" +
                            "&Limit=" + std::to_string(std::clamp(limit, 1, 300)) +
                            "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                            "&EnableTotalRecordCount=false";
    auto result = parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
    if (result.ok) retainScopedVideoItems(result.value);
    return result;
}

ApiValueResult<std::vector<JellyfinItem>>
JellyfinClient::getSeriesEpisodes(const JellyfinSession& session, const std::string& seriesId, int limit) const {
    if (!session.valid() || seriesId.empty()) {
        ApiValueResult<std::vector<JellyfinItem>> result;
        result.error = "Series queue request is incomplete";
        return result;
    }
    const std::string url = session.server + "/Shows/" + urlEncode(seriesId) + "/Episodes" +
                            "?UserId=" + urlEncode(session.userId) +
                            "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                            "&EnableUserData=true&EnableTotalRecordCount=false" +
                            "&Limit=" + std::to_string(std::clamp(limit, 1, 1000));
    auto result = parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
    if (result.ok) retainScopedVideoItems(result.value);
    return result;
}

ApiValueResult<std::vector<JellyfinItem>> JellyfinClient::getSeasons(const JellyfinSession& session,
                                                                     const std::string& seriesId) const {
    if (!session.valid() || seriesId.empty()) {
        ApiValueResult<std::vector<JellyfinItem>> result;
        result.error = "Season request is incomplete";
        return result;
    }
    const std::string url = session.server + "/Shows/" + urlEncode(seriesId) + "/Seasons" +
                            "?UserId=" + urlEncode(session.userId) +
                            "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                            "&EnableTotalRecordCount=false";
    return parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
}

ApiValueResult<std::vector<JellyfinItem>> JellyfinClient::getEpisodes(const JellyfinSession& session,
                                                                      const std::string& seriesId,
                                                                      const std::string& seasonId) const {
    if (!session.valid() || seriesId.empty() || seasonId.empty()) {
        ApiValueResult<std::vector<JellyfinItem>> result;
        result.error = "Episode request is incomplete";
        return result;
    }
    const std::string url = session.server + "/Shows/" + urlEncode(seriesId) + "/Episodes" +
                            "?UserId=" + urlEncode(session.userId) + "&SeasonId=" + urlEncode(seasonId) +
                            "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                            "&EnableTotalRecordCount=false";
    return parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
}

ApiValueResult<std::vector<JellyfinMediaSegment>> JellyfinClient::getMediaSegments(const JellyfinSession& session,
                                                                                   const std::string& itemId) const {
    ApiValueResult<std::vector<JellyfinMediaSegment>> result;
    if (!session.valid() || itemId.empty()) {
        result.error = "Media-segment request is incomplete";
        return result;
    }
    const auto response = http_.request("GET", session.server + "/MediaSegments/" + urlEncode(itemId),
                                        headers(&session, session.deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    return parseJellyfinMediaSegments(response.body);
}

ApiValueResult<JellyfinItem> JellyfinClient::getNextUpForSeries(const JellyfinSession& session,
                                                                const std::string& seriesId) const {
    ApiValueResult<JellyfinItem> result;
    const std::string url = session.server + "/Shows/NextUp?UserId=" + session.userId +
                            "&SeriesId=" + urlEncode(seriesId) +
                            "&Limit=1&EnableResumable=true"
                            "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb";
    auto items = parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
    if (!items.ok) {
        __android_log_print(ANDROID_LOG_WARN, kTag, "NextUp selection failed series=%s reason=%s", seriesId.c_str(),
                            items.error.c_str());
        result.error = items.error;
        return result;
    }
    if (items.value.empty()) {
        __android_log_print(ANDROID_LOG_WARN, kTag, "NextUp selection empty series=%s", seriesId.c_str());
        result.error = "No next episode was returned for this series";
        return result;
    }
    result.value = std::move(items.value.front());
    __android_log_print(ANDROID_LOG_INFO, kTag, "NextUp selected series=%s episode=%s title=%s S%dE%d",
                        seriesId.c_str(), result.value.id.c_str(), result.value.name.c_str(),
                        result.value.parentIndexNumber, result.value.indexNumber);
    result.ok = true;
    return result;
}

ApiValueResult<JellyfinItem> JellyfinClient::getFollowingEpisodeForSeries(const JellyfinSession& session,
                                                                          const std::string& seriesId,
                                                                          const std::string& currentItemId) const {
    ApiValueResult<JellyfinItem> result;
    if (!session.valid() || seriesId.empty()) {
        result.error = "Following-episode request is incomplete";
        return result;
    }
    const std::string url = session.server + "/Shows/" + urlEncode(seriesId) + "/Episodes" +
                            "?UserId=" + urlEncode(session.userId) + "&AdjacentTo=" + urlEncode(currentItemId) +
                            "&ImageTypeLimit=1&EnableImageTypes=Primary,Backdrop,Thumb"
                            "&EnableUserData=true&EnableTotalRecordCount=false";
    auto items = parseItemList(http_.request("GET", url, headers(&session, session.deviceId)));
    if (!items.ok) {
        result.error = items.error;
        return result;
    }
    const auto current = std::find_if(items.value.begin(), items.value.end(),
                                      [&](const JellyfinItem& item) { return item.id == currentItemId; });
    if (current == items.value.end() || std::next(current) == items.value.end()) {
        result.error = kNoFollowingEpisodeError;
        return result;
    }
    result.value = std::move(*std::next(current));
    result.ok = true;
    return result;
}

ApiResult JellyfinClient::setFavorite(const JellyfinSession& session, const JellyfinItem& item, bool favorite) const {
    ApiResult result;
    if (!session.valid() || item.id.empty()) {
        result.error = "Favorite request is incomplete";
        return result;
    }
    const std::string url =
        session.server + "/UserFavoriteItems/" + urlEncode(item.id) + "?UserId=" + urlEncode(session.userId);
    const auto response = http_.request(favorite ? "POST" : "DELETE", url, headers(&session, session.deviceId));
    result.ok = response.ok();
    if (!result.ok) result.error = apiError(response);
    return result;
}

ApiResult JellyfinClient::setPlayed(const JellyfinSession& session, const JellyfinItem& item, bool played) const {
    ApiResult result;
    if (!session.valid() || item.id.empty()) {
        result.error = "Played-state request is incomplete";
        return result;
    }
    const std::string url =
        session.server + "/UserPlayedItems/" + urlEncode(item.id) + "?UserId=" + urlEncode(session.userId);
    const auto response = http_.request(played ? "POST" : "DELETE", url, headers(&session, session.deviceId));
    result.ok = response.ok();
    if (!result.ok) result.error = apiError(response);
    return result;
}

ApiResult JellyfinClient::refreshMetadata(const JellyfinSession& session, const JellyfinItem& item) const {
    ApiResult result;
    if (!session.valid() || item.id.empty()) {
        result.error = "Metadata refresh request is incomplete";
        return result;
    }
    const std::string url = session.server + "/Items/" + urlEncode(item.id) + "/Refresh" +
                            "?metadataRefreshMode=FullRefresh&imageRefreshMode=FullRefresh"
                            "&replaceAllMetadata=true&replaceAllImages=false&regenerateTrickplay=false";
    const auto response = http_.request("POST", url, headers(&session, session.deviceId));
    result.ok = response.ok();
    if (!result.ok) result.error = apiError(response);
    return result;
}

ApiResult JellyfinClient::deleteItem(const JellyfinSession& session, const JellyfinItem& item) const {
    ApiResult result;
    if (!session.valid() || item.id.empty()) {
        result.error = "Delete request is incomplete";
        return result;
    }
    const auto response =
        http_.request("DELETE", session.server + "/Items/" + urlEncode(item.id), headers(&session, session.deviceId));
    result.ok = response.ok();
    if (!result.ok) result.error = apiError(response);
    return result;
}

bool JellyfinClient::isStaticStreamAvailable(const JellyfinSession& session, const JellyfinItem& item) const {
    if (!session.valid() || item.id.empty() || item.container.empty()) return false;
    const std::string mediaSourceId = item.mediaSourceId.empty() ? item.id : item.mediaSourceId;
    const std::string container = firstContainer(item.container);
    if (container.empty()) return false;
    const std::string url = session.server + "/Videos/" + urlEncode(item.id) + "/stream." + urlEncode(container) +
                            "?Static=true&MediaSourceId=" + urlEncode(mediaSourceId) +
                            "&api_key=" + urlEncode(session.token);
    const auto response = http_.request("HEAD", url, headers(&session, session.deviceId));
    if (!response.ok()) {
        __android_log_print(ANDROID_LOG_WARN, kTag, "Static source probe failed for %s: HTTP %d", item.id.c_str(),
                            response.status);
    }
    return response.ok();
}

ApiResult JellyfinClient::prewarmRemuxEpisode(const JellyfinSession& session, const JellyfinItem& item,
                                              int maxAudioChannels) const {
    if (!session.valid() || item.id.empty()) return {.ok = false, .error = "Invalid episode prewarm request"};

    // PlaybackInfo makes Remux resolve and probe the chosen media source. A
    // transcoding URL must never be fetched speculatively: it can start ffmpeg.
    // Home rows can contain only summary fields, so use the full codec/source
    // information before asking Remux to resolve the playback path.
    const auto detail = getItem(session, item.id);
    if (!detail.ok)
        return {.ok = false, .error = detail.error.empty() ? "Episode prewarm detail lookup failed" : detail.error};
    JellyfinItem candidate = detail.value;
    if (!item.mediaSourceId.empty()) candidate.mediaSourceId = item.mediaSourceId;
    if (item.positionTicks > 0) candidate.positionTicks = item.positionTicks;
    const auto resolved = resolvePlayback(session, candidate, 120000000, maxAudioChannels);
    if (!resolved.ok) return {.ok = false, .error = resolved.error};
    if (resolved.value.playMethod != PlaybackMethod::DirectPlay)
        return {.ok = true, .error = {}}; // Metadata/source probe warmed; avoid speculative transcoding.

    auto requestHeaders = headers(&session, session.deviceId);
    requestHeaders["Range"] = "bytes=0-65535";
    const auto response = http_.request("GET", resolved.value.url, requestHeaders);
    if (response.status != 206 || response.body.empty() || response.body.size() > 65536)
        return {.ok = false, .error = "Remux did not return a bounded partial stream: " + apiError(response)};
    return {.ok = true, .error = {}};
}

ApiValueResult<RemuxPrefetchStatus> JellyfinClient::remuxPrefetchStatus(const JellyfinSession& session,
                                                                        const std::string& sourceId) const {
    ApiValueResult<RemuxPrefetchStatus> result;
    if (!session.valid() || sourceId.empty()) return result;
    const auto response = http_.request("GET", session.server + "/Remux/Prefetch/" + urlEncode(sourceId),
                                        headers(&session, session.deviceId));
    if (!response.ok() || response.body.empty()) return result;
    try {
        const auto data = json::parse(response.body);
        if (!data.is_object()) return result;
        parseRemuxPrefetch(data, result.value);
        result.ok = result.value.currentTotalBytes > 0;
    } catch (const json::exception&) {
        return result;
    }
    return result;
}

ApiValueResult<RemuxStartupProbeStatus> JellyfinClient::remuxStartupProbeStatus(const JellyfinSession& session,
                                                                                const std::string& itemId) const {
    ApiValueResult<RemuxStartupProbeStatus> result;
    if (!session.valid() || itemId.empty()) return result;
    const auto response = http_.request("GET", session.server + "/Remux/Startup/" + urlEncode(itemId),
                                        headers(&session, session.deviceId));
    if (!response.ok() || response.body.empty()) return result;
    try {
        const auto data = json::parse(response.body);
        if (!data.is_object()) return result;
        result.value.active = data.value("Active", false);
        if (data.contains("SourceId") && data["SourceId"].is_string())
            result.value.sourceId = data["SourceId"].get<std::string>();
        result.value.candidateIndex = data.value("CandidateIndex", 0);
        result.value.candidateCount = data.value("CandidateCount", 0);
        result.value.elapsedSeconds = data.value("ElapsedSeconds", 0);
        result.value.probeElapsedSeconds = data.value("ProbeElapsedSeconds", 0);
        result.value.probeBudgetSeconds = data.value("ProbeBudgetSeconds", 0);
        if (const auto it = data.find("Prefetch"); it != data.end() && it->is_object()) {
            parseRemuxPrefetch(*it, result.value.prefetch);
            result.value.hasPrefetch = result.value.prefetch.currentTotalBytes > 0;
        }
        result.ok = true;
    } catch (const json::exception&) {
        return result;
    }
    return result;
}

ApiValueResult<PlaybackTarget> JellyfinClient::resolvePlayback(const JellyfinSession& session, const JellyfinItem& item,
                                                               int maxStreamingBitrate, int maxAudioChannels,
                                                               PlaybackOverrides overrides, int audioStreamIndex,
                                                               int subtitleStreamIndex) const {
    ApiValueResult<PlaybackTarget> result;
    const DeviceCodecSupport codecSupport = ensureDeviceCodecSupport();
    const int requestedAudioChannels = std::clamp(maxAudioChannels, 2, 8);
    const int effectiveChannels = effectiveAudioChannels(requestedAudioChannels, codecSupport.maxAudioOutputChannels);
    const JellyfinAudioStream* selectedAudio = nullptr;
    if (!item.audios.empty()) {
        if (audioStreamIndex >= 0) {
            const auto selected =
                std::find_if(item.audios.begin(), item.audios.end(),
                             [&](const JellyfinAudioStream& audio) { return audio.index == audioStreamIndex; });
            if (selected != item.audios.end()) selectedAudio = &*selected;
        }
        if (!selectedAudio) {
            // Capability guess only; the server and parsePlaybackInfoOffer make
            // the real choice. Mirror its fallback language before the flag.
            auto preferred = std::find_if(item.audios.begin(), item.audios.end(), [](const JellyfinAudioStream& audio) {
                return audioLanguageKnown(audio.language) &&
                       audioLanguageEquals(audio.language, kFallbackAudioLanguage);
            });
            if (preferred == item.audios.end()) {
                preferred = std::find_if(item.audios.begin(), item.audios.end(),
                                         [](const JellyfinAudioStream& audio) { return audio.isDefault; });
            }
            selectedAudio = preferred == item.audios.end() ? &item.audios.front() : &*preferred;
        }
    }
    const auto selectedSubtitle =
        std::find_if(item.subtitles.begin(), item.subtitles.end(),
                     [&](const JellyfinSubtitleStream& subtitle) { return subtitle.index == subtitleStreamIndex; });

    const PlaybackDeviceCapabilityInput deviceInput{
        .videoCodecs = codecSupport.jellyfinVideoCodecs(),
        .audioCodecs = codecSupport.jellyfinAudioCodecs(effectiveChannels),
        .transcodeAudioCodecs = codecSupport.jellyfinTranscodingAudioCodecs(effectiveChannels),
        .h264High10 = codecSupport.h264High10,
        .hevcMain10 = codecSupport.hevcMain10,
        .av1Main10 = codecSupport.av1Main10,
        .maxH264Width = codecSupport.maxH264Width,
        .maxH264Height = codecSupport.maxH264Height,
        .maxHevcWidth = codecSupport.maxHevcWidth,
        .maxHevcHeight = codecSupport.maxHevcHeight,
        .maxAv1Width = codecSupport.maxAv1Width,
        .maxAv1Height = codecSupport.maxAv1Height,
        .displayHdr10 = codecSupport.displayHdr10,
        .displayHdr10Plus = codecSupport.displayHdr10Plus,
        .displayDolbyVision = codecSupport.displayDolbyVision,
        .displayHlg = codecSupport.displayHlg,
        .maxAudioOutputChannels = codecSupport.maxAudioOutputChannels,
    };
    const PlaybackVideoCapabilityInput videoInput{
        .codec = item.videoCodec,
        .profile = item.videoProfile,
        .rangeType = item.videoRangeType,
        .bitDepth = item.videoBitDepth,
        .level = item.videoLevel,
        .width = item.videoWidth,
        .height = item.videoHeight,
    };
    const PlaybackAudioCapabilityInput audioInput{
        .selected = selectedAudio != nullptr,
        .codec = selectedAudio ? selectedAudio->codec : std::string{},
        .channels = selectedAudio ? selectedAudio->channels : 0,
    };
    const PlaybackSubtitleCapabilityInput subtitleInput{
        .selected = subtitleStreamIndex >= 0,
        .codec = selectedSubtitle != item.subtitles.end() ? selectedSubtitle->codec : std::string{},
    };
    const PlaybackProfilePlan plan =
        makePlaybackProfilePlan(deviceInput, videoInput, audioInput, subtitleInput, requestedAudioChannels, overrides);
    maxAudioChannels = plan.maxAudioChannels;
    if (maxAudioChannels != requestedAudioChannels) {
        __android_log_print(ANDROID_LOG_INFO, kTag, "Audio output route limits requested %d channels to %d",
                            requestedAudioChannels, maxAudioChannels);
    }
    __android_log_print(ANDROID_LOG_INFO, kTag,
                        "Playback capability check: codec=%s profile=%s level=%d range=%s overrides(avc=%d hevc=%d "
                        "hdr=%d forceTranscode=%d forceServerStream=%d)",
                        item.videoCodec.c_str(), item.videoProfile.c_str(), item.videoLevel,
                        item.videoRangeType.c_str(), overrides.maxAvcLevel, overrides.maxHevcLevel,
                        static_cast<int>(overrides.hdrMode), overrides.forceTranscode, overrides.forceServerStream);
    for (const auto& rejection : plan.videoRejections) {
        __android_log_print(ANDROID_LOG_INFO, kTag, "Not advertising direct %s for this item: %s",
                            rejection.codec.c_str(), rejection.reason.c_str());
    }

    if (selectedAudio) {
        __android_log_print(ANDROID_LOG_INFO, kTag, "Audio capability check: codec=%s channels=%d max=%d streamCopy=%d",
                            selectedAudio->codec.c_str(), selectedAudio->channels, maxAudioChannels,
                            plan.allowAudioStreamCopy);
    }

    const std::string requestBody = buildPlaybackInfoRequestBody(
        session, item, plan, overrides, maxStreamingBitrate, maxAudioChannels, audioStreamIndex, subtitleStreamIndex);
    __android_log_print(ANDROID_LOG_INFO, kTag,
                        "PlaybackInfo request item=%s title=%s series=%s S%dE%d preferredSource=%s "
                        "resumeTicks=%lld audio=%d subtitle=%d",
                        item.id.c_str(), item.name.c_str(), item.seriesId.c_str(), item.parentIndexNumber,
                        item.indexNumber, item.mediaSourceId.empty() ? "(auto)" : item.mediaSourceId.c_str(),
                        static_cast<long long>(item.positionTicks), audioStreamIndex, subtitleStreamIndex);
    const auto playbackInfoStartedAt = std::chrono::steady_clock::now();

    std::string url = session.server + "/Items/" + item.id + "/PlaybackInfo?UserId=" + session.userId +
                      "&StartTimeTicks=" + std::to_string(item.positionTicks) +
                      "&AudioStreamIndex=" + std::to_string(audioStreamIndex);
    if (subtitleStreamIndex != kSubtitleServerDefaultIndex) {
        url += "&SubtitleStreamIndex=" + std::to_string(subtitleStreamIndex);
    }
    url += "&IsPlayback=true&AutoOpenLiveStream=true&MaxStreamingBitrate=" +
           std::to_string(std::max(1000000, maxStreamingBitrate));

    const auto response = http_.request("POST", url, headers(&session, session.deviceId), requestBody);
    const auto playbackInfoElapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - playbackInfoStartedAt)
            .count();
    if (!response.ok()) {
        result.error = apiError(response);
        if (response.status == 503) {
            const auto body = json::parse(response.body, nullptr, false);
            if (body.is_object() && body.value("ErrorCode", std::string{}) == "P2P_SOURCE_BUFFERING") {
                PendingRemuxPlayback pending;
                pending.sourceId = body.value("SourceId", std::string{});
                pending.retryAfterSeconds = std::clamp(body.value("RetryAfterSeconds", 10), 2, 20);
                const auto bytes = [&body](const char* key) -> std::uint64_t {
                    const auto it = body.find(key);
                    return it != body.end() && it->is_number_unsigned() ? it->get<std::uint64_t>() : 0;
                };
                pending.prefetch.currentCachedBytes = bytes("CurrentCachedBytes");
                pending.prefetch.currentTotalBytes = bytes("CurrentTotalBytes");
                pending.prefetch.startupRequiredBytes = bytes("StartupRequiredBytes");
                pending.prefetch.startupReadableBytes = bytes("StartupReadableBytes");
                pending.prefetch.livePeers = bytes("LivePeers");
                pending.prefetch.downloadMiBps = body.value("DownloadMiBps", 0.0);
                result.pendingRemuxPlayback = std::move(pending);
                result.error = "Remux is downloading the initial playback range";
            }
        }
        __android_log_print(ANDROID_LOG_WARN, kTag,
                            "PlaybackInfo HTTP failed item=%s S%dE%d status=%d elapsedMs=%lld reason=%s",
                            item.id.c_str(), item.parentIndexNumber, item.indexNumber, response.status,
                            static_cast<long long>(playbackInfoElapsedMs), result.error.c_str());
        return result;
    }

    // Carry a language across sources only for a track the user (or a saved
    // series preference) explicitly chose. Never derive it from the item's
    // default-flagged or first track: that let a French dub flagged as the
    // container default override the server's original-language choice.
    const bool explicitAudio = selectedAudio && audioStreamIndex >= 0 && selectedAudio->index == audioStreamIndex;
    const std::string desiredAudioLanguage = explicitAudio ? selectedAudio->language : std::string{};
    auto offerResult = parsePlaybackInfoOffer(response.body, audioStreamIndex, subtitleStreamIndex, overrides,
                                              item.mediaSourceId, desiredAudioLanguage);
    if (!offerResult.ok) {
        result.error = std::move(offerResult.error);
        __android_log_print(ANDROID_LOG_WARN, kTag, "PlaybackInfo invalid item=%s S%dE%d elapsedMs=%lld reason=%s",
                            item.id.c_str(), item.parentIndexNumber, item.indexNumber,
                            static_cast<long long>(playbackInfoElapsedMs), result.error.c_str());
        return result;
    }
    auto& offer = offerResult.value;
    __android_log_print(ANDROID_LOG_INFO, kTag,
                        "PlaybackInfo selected item=%s S%dE%d elapsedMs=%lld sources=%d direct=%d "
                        "selected=%s alternate=%s container=%s serverDefaultAudio=%d audio=%d audioLanguage=%s",
                        item.id.c_str(), item.parentIndexNumber, item.indexNumber,
                        static_cast<long long>(playbackInfoElapsedMs), offer.sourceCount, offer.directPlaySourceCount,
                        offer.mediaSourceId.c_str(),
                        offer.alternativeMediaSourceId.empty() ? "(none)" : offer.alternativeMediaSourceId.c_str(),
                        offer.container.c_str(), offer.serverDefaultAudioStreamIndex, offer.audioStreamIndex,
                        offer.audioOrdinal >= 0 && offer.audioOrdinal < static_cast<int>(offer.audioTracks.size())
                            ? offer.audioTracks[static_cast<size_t>(offer.audioOrdinal)].language.c_str()
                            : "");
    PlaybackTarget target;
    target.playSessionId = std::move(offer.playSessionId);
    target.mediaSourceId = std::move(offer.mediaSourceId);
    target.alternativeMediaSourceId = std::move(offer.alternativeMediaSourceId);
    target.sourceFingerprint = std::move(offer.sourceFingerprint);
    target.sourceRuntimeTicks = offer.sourceRuntimeTicks;
    target.audioStreamIndex = offer.audioStreamIndex;
    target.audioOrdinal = offer.audioOrdinal;
    target.audioTracks = std::move(offer.audioTracks);
    target.subtitleTracks = std::move(offer.subtitleTracks);
    target.subtitleStreamIndex = offer.subtitleStreamIndex;
    target.startTicks = item.positionTicks;
    if (!offer.subtitleDeliveryUrl.empty()) {
        if (offer.subtitleDeliveryUrl.rfind("http://", 0) != 0 && offer.subtitleDeliveryUrl.rfind("https://", 0) != 0) {
            if (offer.subtitleDeliveryUrl.front() != '/')
                offer.subtitleDeliveryUrl.insert(offer.subtitleDeliveryUrl.begin(), '/');
            offer.subtitleDeliveryUrl = session.server + offer.subtitleDeliveryUrl;
        }
        target.subtitleUrl = std::move(offer.subtitleDeliveryUrl);
    }

    const PlaybackServerRoute route = choosePlaybackServerRoute(
        {
            .supportsDirectPlay = offer.supportsDirectPlay,
            .supportsDirectStream = offer.supportsDirectStream,
            .supportsTranscoding = offer.supportsTranscoding,
            .transcodingUrl = offer.transcodingUrl,
        },
        overrides);
    const std::string container = firstContainer(offer.container.empty() ? item.container : offer.container);
    if (!offer.transcodingUrl.empty()) {
        target.fallbackTranscodeUrl =
            offer.transcodingUrl.rfind("http://", 0) == 0 || offer.transcodingUrl.rfind("https://", 0) == 0
                ? std::move(offer.transcodingUrl)
                : session.server + offer.transcodingUrl;
        target.fallbackTranscodeUrl = addApiKey(std::move(target.fallbackTranscodeUrl), urlEncode(session.token));
    }

    if (route == PlaybackServerRoute::DirectPlay) {
        target.url = session.server + "/Videos/" + item.id + "/stream." + container +
                     "?Static=true&MediaSourceId=" + urlEncode(target.mediaSourceId);
        if (!target.playSessionId.empty()) target.url += "&PlaySessionId=" + urlEncode(target.playSessionId);
        if (!session.deviceId.empty()) target.url += "&DeviceId=" + urlEncode(session.deviceId);
        target.url += "&api_key=" + urlEncode(session.token);
        target.playMethod = PlaybackMethod::DirectPlay;
    } else if (route == PlaybackServerRoute::DirectStream || route == PlaybackServerRoute::Transcode) {
        target.url = target.fallbackTranscodeUrl;
        target.fallbackTranscodeUrl.clear();
        target.transcoding = true;
        target.playMethod =
            route == PlaybackServerRoute::DirectStream ? PlaybackMethod::DirectStream : PlaybackMethod::Transcode;
    } else {
        result.error = "No direct-play, direct-stream or transcode path was offered by Jellyfin";
        return result;
    }

    __android_log_print(
        ANDROID_LOG_INFO, kTag,
        "Playback target: item=%s S%dE%d source=%s method=%s audio=%d subtitle=%d%s externalSubtitle=%d",
        item.id.c_str(), item.parentIndexNumber, item.indexNumber, target.mediaSourceId.c_str(),
        playbackMethodName(target.playMethod), target.audioStreamIndex, target.subtitleStreamIndex,
        subtitleStreamIndex == kSubtitleServerDefaultIndex ? " (server default)" : "", !target.subtitleUrl.empty());
    result.value = std::move(target);
    result.ok = true;
    return result;
}

ApiResult JellyfinClient::stopTranscoding(const JellyfinSession& session, const PlaybackTarget& target) const {
    ApiResult result;
    if (!session.valid() || session.deviceId.empty() || target.playSessionId.empty()) {
        result.error = "Transcode session identity is incomplete";
        return result;
    }
    const std::string url = session.server + "/Videos/ActiveEncodings?DeviceId=" + urlEncode(session.deviceId) +
                            "&PlaySessionId=" + urlEncode(target.playSessionId);
    const auto response = http_.request("DELETE", url, headers(&session, session.deviceId));
    result.ok = response.ok();
    if (!result.ok) result.error = apiError(response);
    return result;
}

ApiResult JellyfinClient::reportPlaybackStart(const JellyfinSession& session, const JellyfinItem& item,
                                              const PlaybackTarget& target, int64_t positionTicks) const {
#ifdef SLOPPATV_BENCHMARK
    (void)session;
    (void)item;
    (void)target;
    (void)positionTicks;
    ApiResult result;
    result.ok = true;
    return result;
#else
    ApiResult result;
    json body = {{"ItemId", item.id},
                 {"MediaSourceId", target.mediaSourceId},
                 {"PlaySessionId", target.playSessionId},
                 {"PositionTicks", positionTicks},
                 {"CanSeek", true},
                 {"IsPaused", false},
                 {"IsMuted", false},
                 {"VolumeLevel", 100},
                 {"AudioStreamIndex", target.audioStreamIndex},
                 {"SubtitleStreamIndex", target.subtitleStreamIndex},
                 {"PlayMethod", playbackMethodName(target.playMethod)}};
    const auto response =
        http_.request("POST", session.server + "/Sessions/Playing", headers(&session, session.deviceId), body.dump());
    result.ok = response.ok();
    if (!result.ok) result.error = apiError(response);
    return result;
#endif
}

ApiResult JellyfinClient::reportPlaybackProgress(const JellyfinSession& session, const JellyfinItem& item,
                                                 const PlaybackTarget& target, int64_t positionTicks,
                                                 bool paused) const {
#ifdef SLOPPATV_BENCHMARK
    (void)session;
    (void)item;
    (void)target;
    (void)positionTicks;
    (void)paused;
    ApiResult result;
    result.ok = true;
    return result;
#else
    ApiResult result;
    json body = {{"ItemId", item.id},
                 {"MediaSourceId", target.mediaSourceId},
                 {"PlaySessionId", target.playSessionId},
                 {"PositionTicks", positionTicks},
                 {"CanSeek", true},
                 {"IsPaused", paused},
                 {"IsMuted", false},
                 {"VolumeLevel", 100},
                 {"AudioStreamIndex", target.audioStreamIndex},
                 {"SubtitleStreamIndex", target.subtitleStreamIndex},
                 {"PlayMethod", playbackMethodName(target.playMethod)}};
    const auto response = http_.request("POST", session.server + "/Sessions/Playing/Progress",
                                        headers(&session, session.deviceId), body.dump());
    result.ok = response.ok();
    if (!result.ok) result.error = apiError(response);
    return result;
#endif
}

ApiResult JellyfinClient::reportPlaybackStopped(const JellyfinSession& session, const JellyfinItem& item,
                                                const PlaybackTarget& target, int64_t positionTicks) const {
#ifdef SLOPPATV_BENCHMARK
    (void)session;
    (void)item;
    (void)target;
    (void)positionTicks;
    ApiResult result;
    result.ok = true;
    return result;
#else
    ApiResult result;
    json body = {{"ItemId", item.id},
                 {"MediaSourceId", target.mediaSourceId},
                 {"PlaySessionId", target.playSessionId},
                 {"PositionTicks", positionTicks},
                 {"Failed", false}};
    const auto response = http_.request("POST", session.server + "/Sessions/Playing/Stopped",
                                        headers(&session, session.deviceId), body.dump());
    result.ok = response.ok();
    if (!result.ok) result.error = apiError(response);
    return result;
#endif
}

ApiResult JellyfinClient::reportExternalPlaybackStopped(const JellyfinSession& session, const JellyfinItem& item,
                                                        std::optional<int64_t> positionTicks) const {
    ApiResult result;
    json body = {{"ItemId", item.id}, {"MediaSourceId", item.mediaSourceId}, {"Failed", false}};
    if (positionTicks) body["PositionTicks"] = *positionTicks;
    const auto response = http_.request("POST", session.server + "/Sessions/Playing/Stopped",
                                        headers(&session, session.deviceId), body.dump());
    result.ok = response.ok();
    if (!result.ok) result.error = apiError(response);
    return result;
}

std::string JellyfinClient::imageUrl(const JellyfinSession& session, const std::string& itemId,
                                     const std::string& imageTag, int width, int height) const {
    if (itemId.empty()) return {};
    std::string url = session.server + "/Items/" + itemId + "/Images/Primary?maxWidth=" + std::to_string(width) +
                      "&maxHeight=" + std::to_string(height) + "&quality=92";
    if (!imageTag.empty()) url += "&tag=" + urlEncode(imageTag);
    url += "&api_key=" + urlEncode(session.token);
    return url;
}

ApiValueResult<std::string> JellyfinClient::downloadPrimaryImage(const JellyfinSession& session,
                                                                 const std::string& itemId, const std::string& imageTag,
                                                                 int width, int height) const {
    ApiValueResult<std::string> result;
    if (!session.valid() || itemId.empty()) {
        result.error = "Image request is incomplete";
        return result;
    }
    const std::string url = imageUrl(session, itemId, imageTag, width, height);
    const auto response = http_.request("GET", url, headers(&session, session.deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    if (response.body.empty()) {
        result.error = "Jellyfin returned an empty image";
        return result;
    }
    result.value = response.body;
    result.ok = true;
    return result;
}

ApiValueResult<std::string> JellyfinClient::downloadUserImage(const JellyfinSession& session, int width,
                                                              int height) const {
    ApiValueResult<std::string> result;
    if (!session.valid()) {
        result.error = "User image request is incomplete";
        return result;
    }
    const std::string url = session.server + "/Users/" + urlEncode(session.userId) +
                            "/Images/Primary?maxWidth=" + std::to_string(width) +
                            "&maxHeight=" + std::to_string(height) + "&quality=88&api_key=" + urlEncode(session.token);
    const auto response = http_.request("GET", url, headers(&session, session.deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    if (response.body.empty()) {
        result.error = "Jellyfin returned an empty user image";
        return result;
    }
    result.value = response.body;
    result.ok = true;
    return result;
}

ApiValueResult<std::string> JellyfinClient::downloadBackdropImage(const JellyfinSession& session,
                                                                  const std::string& artworkItemId,
                                                                  const std::string& artworkTag, int width,
                                                                  int height) const {
    ApiValueResult<std::string> result;
    if (!session.valid() || artworkItemId.empty() || artworkTag.empty()) {
        result.error = "Backdrop request is incomplete";
        return result;
    }
    std::string url = session.server + "/Items/" + artworkItemId +
                      "/Images/Backdrop/0?maxWidth=" + std::to_string(width) + "&maxHeight=" + std::to_string(height) +
                      "&quality=82" + "&tag=" + urlEncode(artworkTag) + "&api_key=" + urlEncode(session.token);
    const auto response = http_.request("GET", url, headers(&session, session.deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    if (response.body.empty()) {
        result.error = "Jellyfin returned an empty backdrop";
        return result;
    }
    result.value = response.body;
    result.ok = true;
    return result;
}

ApiValueResult<std::string> JellyfinClient::downloadLogoImage(const JellyfinSession& session,
                                                              const std::string& artworkItemId,
                                                              const std::string& artworkTag, int width,
                                                              int height) const {
    ApiValueResult<std::string> result;
    if (!session.valid() || artworkItemId.empty() || artworkTag.empty()) {
        result.error = "Logo request is incomplete";
        return result;
    }
    const std::string url = session.server + "/Items/" + artworkItemId +
                            "/Images/Logo?maxWidth=" + std::to_string(width) + "&maxHeight=" + std::to_string(height) +
                            "&quality=90" + "&tag=" + urlEncode(artworkTag) + "&api_key=" + urlEncode(session.token);
    const auto response = http_.request("GET", url, headers(&session, session.deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    if (response.body.empty()) {
        result.error = "Jellyfin returned an empty logo";
        return result;
    }
    result.value = response.body;
    result.ok = true;
    return result;
}

ApiValueResult<std::string> JellyfinClient::downloadHomeImage(const JellyfinSession& session,
                                                              const std::string& sourceItemId,
                                                              const ArtworkReference& artwork, int width,
                                                              int height) const {
    ApiValueResult<std::string> result;
    if (!session.valid() || sourceItemId.empty()) {
        result.error = "Home image request is incomplete";
        return result;
    }

    std::string url;
    const ArtworkKind kind = artwork.kind;
    if (kind == ArtworkKind::Primary) {
        url = session.server + "/Items/" + artwork.itemId + "/Images/Primary?maxWidth=" + std::to_string(width) +
              "&maxHeight=" + std::to_string(height) + "&quality=92&tag=" + urlEncode(artwork.tag);
    } else if (kind == ArtworkKind::Thumb) {
        url = session.server + "/Items/" + artwork.itemId + "/Images/Thumb?maxWidth=" + std::to_string(width) +
              "&maxHeight=" + std::to_string(height) + "&quality=92&tag=" + urlEncode(artwork.tag);
    } else if (kind == ArtworkKind::Backdrop) {
        url = session.server + "/Items/" + artwork.itemId + "/Images/Backdrop/0?maxWidth=" + std::to_string(width) +
              "&maxHeight=" + std::to_string(height) + "&quality=92&tag=" + urlEncode(artwork.tag);
    } else {
        result.error = "Item has no artwork";
        return result;
    }
    url += "&api_key=" + urlEncode(session.token);

    const auto response = http_.request("GET", url, headers(&session, session.deviceId));
    if (!response.ok()) {
        __android_log_print(ANDROID_LOG_WARN, kTag, "Home image HTTP %d artworkItem=%s kind=%d tag=%s sourceItem=%s",
                            response.status, artwork.itemId.c_str(), static_cast<int>(kind), artwork.tag.c_str(),
                            sourceItemId.c_str());
        result.error = apiError(response);
        return result;
    }
    if (response.body.empty()) {
        result.error = "Jellyfin returned an empty home image";
        return result;
    }
    result.value = response.body;
    result.ok = true;
    return result;
}

ApiValueResult<std::string> JellyfinClient::downloadTrickplayTile(const JellyfinSession& session,
                                                                  const JellyfinItem& item, int tileIndex) const {
    ApiValueResult<std::string> result;
    if (!session.valid() || item.id.empty() || !item.trickplay.valid() || tileIndex < 0) {
        result.error = "Trickplay request is incomplete";
        return result;
    }
    const std::string url = session.server + "/Videos/" + urlEncode(item.id) + "/Trickplay/" +
                            std::to_string(item.trickplay.width) + "/" + std::to_string(tileIndex) +
                            ".jpg?MediaSourceId=" + urlEncode(item.trickplay.mediaSourceId) +
                            "&api_key=" + urlEncode(session.token);
    const auto response = http_.request("GET", url, headers(&session, session.deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    if (response.body.empty()) {
        result.error = "Jellyfin returned an empty trickplay tile";
        return result;
    }
    result.value = response.body;
    result.ok = true;
    return result;
}

std::string JellyfinClient::staticVideoUrl(const JellyfinSession& session, const JellyfinItem& item) const {
    if (!session.valid() || item.id.empty() || item.mediaSourceId.empty()) return {};
    const std::string container = firstContainer(item.container);
    if (container.empty()) return {};
    return session.server + "/Videos/" + urlEncode(item.id) + "/stream." + urlEncode(container) +
           "?Static=true&MediaSourceId=" + urlEncode(item.mediaSourceId) + "&api_key=" + urlEncode(session.token);
}

std::string JellyfinClient::subtitleAudioProfileUrl(const JellyfinSession& session, const JellyfinItem& item,
                                                    const std::string& sourceId) const {
    if (!session.valid() || item.id.empty() || sourceId.empty()) return {};
    // Static delivery returns the original release. Omitting the extension lets
    // the decoder identify its container without guessing from an HLS URL.
    return session.server + "/Videos/" + urlEncode(item.id) +
           "/stream?Static=true&MediaSourceId=" + urlEncode(sourceId) + "&api_key=" + urlEncode(session.token);
}

std::string JellyfinClient::subtitleSrtUrl(const JellyfinSession& session, const JellyfinItem& item,
                                           int subtitleIndex) const {
    if (!session.valid() || item.id.empty() || item.mediaSourceId.empty() || subtitleIndex < 0) return {};
    return session.server + "/Videos/" + urlEncode(item.id) + "/" + urlEncode(item.mediaSourceId) + "/Subtitles/" +
           std::to_string(subtitleIndex) + "/Stream.srt?api_key=" + urlEncode(session.token);
}

std::string JellyfinClient::subtitleTextUrl(const JellyfinSession& session, const JellyfinItem& item, int subtitleIndex,
                                            const std::string& codec) const {
    const std::string format = subtitleTextFormat(codec);
    if (!session.valid() || item.id.empty() || item.mediaSourceId.empty() || subtitleIndex < 0 || format.empty())
        return {};
    return session.server + "/Videos/" + urlEncode(item.id) + "/" + urlEncode(item.mediaSourceId) + "/Subtitles/" +
           std::to_string(subtitleIndex) + "/Stream." + format + "?api_key=" + urlEncode(session.token);
}

ApiValueResult<std::string> JellyfinClient::downloadSubtitleSrt(const JellyfinSession& session,
                                                                const JellyfinItem& item, int subtitleIndex) const {
    return downloadSubtitleUrl(session, subtitleSrtUrl(session, item, subtitleIndex));
}

ApiValueResult<std::string> JellyfinClient::downloadSubtitleText(const JellyfinSession& session,
                                                                 const JellyfinItem& item, int subtitleIndex,
                                                                 const std::string& codec) const {
    return downloadSubtitleUrl(session, subtitleTextUrl(session, item, subtitleIndex, codec));
}

ApiValueResult<std::string> JellyfinClient::downloadSubtitleUrl(const JellyfinSession& session,
                                                                const std::string& url) const {
    ApiValueResult<std::string> result;
    if (!session.valid() || url.empty()) {
        result.error = "Subtitle request is incomplete";
        return result;
    }
    std::string requestUrl = url;
    if (requestUrl.front() == '/') {
        std::string server = session.server;
        while (!server.empty() && server.back() == '/') server.pop_back();
        requestUrl = server + requestUrl;
    }
    const auto response = http_.request("GET", requestUrl, headers(&session, session.deviceId));
    if (!response.ok()) {
        result.error = apiError(response);
        return result;
    }
    if (response.body.empty()) {
        result.error = "Jellyfin returned an empty subtitle";
        return result;
    }
    result.value = response.body;
    result.ok = true;
    return result;
}
