#pragma once

#include "subtitle_policy.hpp"
#include "remux_prefetch_status.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

struct JellyfinSession {
    std::string server;
    std::string username;
    std::string userId;
    std::string token;
    std::string deviceId;

    [[nodiscard]] bool valid() const { return !server.empty() && !userId.empty() && !token.empty(); }
};

struct JellyfinMediaSegment {
    std::string type;
    int64_t startTicks = 0;
    int64_t endTicks = 0;
};

struct JellyfinSubtitleStream {
    int index = -1;
    std::string codec;
    std::string language;
    std::string title;
    bool forced = false;
    bool isDefault = false;
    bool isExternal = false;
    bool discoveredByPlayer = false;
    std::string deliveryUrl{};
};

struct JellyfinPerson {
    std::string id;
    std::string name;
    std::string imageTag;
    std::string role;
};

struct JellyfinAudioStream {
    int index = -1;
    int channels = 0;
    std::string codec;
    std::string language;
    std::string title;
    bool isDefault = false;
};

struct JellyfinTrickplayInfo {
    std::string mediaSourceId;
    int width = 0;
    int height = 0;
    int tileWidth = 0;
    int tileHeight = 0;
    int thumbnailCount = 0;
    int intervalMs = 0;

    [[nodiscard]] bool valid() const {
        return !mediaSourceId.empty() && width > 0 && height > 0 && tileWidth > 0 && tileHeight > 0 &&
               thumbnailCount > 0 && intervalMs > 0;
    }
};

inline constexpr const char* kNoFollowingEpisodeError = "No following episode was returned for this series";

struct JellyfinItem {
    std::string id;
    std::string name;
    std::string type;
    std::string collectionType;
    std::string seriesId;
    std::string seriesName;
    std::string seriesPrimaryImageTag;
    std::string seasonName;
    std::string overview;
    std::string container;
    std::string mediaSourceId;
    std::string tmdbId;
    std::string tmdbCollectionId;
    std::string videoCodec;
    std::string videoProfile;
    std::string videoRangeType;
    std::string imageTag;
    std::string thumbTag;
    std::string logoTag;
    std::string logoItemId;
    std::string backdropTag;
    std::string backdropItemId;
    std::string officialRating;
    std::vector<std::string> genres;
    std::vector<std::string> cast;
    std::vector<JellyfinPerson> people;
    std::vector<JellyfinAudioStream> audios;
    std::vector<JellyfinSubtitleStream> subtitles;
    JellyfinTrickplayInfo trickplay;
    int productionYear = 0;
    float communityRating = -1.0f;
    int videoWidth = 0;
    int videoHeight = 0;
    int videoBitDepth = 0;
    int videoLevel = 0;
    float videoFrameRate = 0.0f;
    int indexNumber = -1;
    int parentIndexNumber = -1;
    int64_t positionTicks = 0;
    int64_t runtimeTicks = 0;
    bool favorite = false;
    bool played = false;
    std::string lastPlayedDate; // ISO-8601 UserData.LastPlayedDate, for identifying stale episode resumes.
    bool canDelete = false;

    // Synthetic external media fields used by optional request-manager integrations.
    // Empty externalSource means this is an ordinary Jellyfin item.
    std::string externalSource;
    std::string externalMediaType;
    std::string externalPosterUrl;
    std::string externalBackdropUrl;
    std::string externalJellyfinId;
    std::string externalStatus;
    std::string externalProgressLabel;
    std::string externalProgressEta;
    int externalProgressPercent = -1;
    int externalRequestId = 0;
    int externalMediaStatus = 0;
    bool externalRequested = false;
    bool externalAvailable = false;
};

// Segment providers sometimes label a series' opening scene as a recap, but
// the very first episode has nothing before it to recap.
inline bool isBogusRecap(const JellyfinItem& item, const JellyfinMediaSegment& segment) {
    return segment.type == "Recap" && item.type == "Episode" && item.parentIndexNumber == 1 && item.indexNumber == 1;
}

struct JellyfinHomeRow {
    std::string title;
    std::vector<JellyfinItem> items;
};

struct JellyfinHomeData {
    std::vector<JellyfinHomeRow> rows;
    std::vector<JellyfinItem> views;
    std::string warning;
    std::vector<JellyfinItem> recentPlayback; // Reconcile persisted resumes with fresh server activity.
};

struct JellyfinServerInfo {
    std::string name;
    std::string version;
    std::string productName;
    std::string operatingSystem;
    bool isRemux = false;
};

struct QuickConnectRequest {
    std::string server;
    std::string secret;
    std::string code;
};

enum class PlaybackMethod {
    DirectPlay,
    DirectStream,
    Transcode,
};

inline const char* playbackMethodName(PlaybackMethod method) {
    switch (method) {
    case PlaybackMethod::DirectPlay:
        return "DirectPlay";
    case PlaybackMethod::DirectStream:
        return "DirectStream";
    case PlaybackMethod::Transcode:
        return "Transcode";
    }
    return "DirectPlay";
}

struct PlaybackTarget {
    std::string url;
    std::string fallbackTranscodeUrl;
    std::string playSessionId;
    std::string mediaSourceId;
    std::string alternativeMediaSourceId;
    std::string sourceFingerprint;
    int64_t sourceRuntimeTicks = 0;
    bool transcoding = false;
    PlaybackMethod playMethod = PlaybackMethod::DirectPlay;
    int audioStreamIndex = -1;
    int audioOrdinal = -1;
    std::vector<JellyfinAudioStream> audioTracks;
    std::vector<JellyfinSubtitleStream> subtitleTracks;
    int subtitleStreamIndex = kSubtitleOffIndex;
    std::string subtitleUrl;
    int64_t startTicks = 0;
};

struct PendingRemuxPlayback {
    std::string sourceId;
    RemuxPrefetchStatus prefetch;
    int retryAfterSeconds = 10;
};

struct ApiResult {
    bool ok = false;
    std::string error;
};

template <typename T> struct ApiValueResult : ApiResult {
    T value{};
    std::optional<PendingRemuxPlayback> pendingRemuxPlayback = std::nullopt;
};
