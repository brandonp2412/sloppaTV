#pragma once

#include "jellyfin_types.hpp"
#include "seerr_media.hpp"

#include <charconv>
#include <optional>
#include <string>
#include <vector>

struct SeerrDeleteRequest {
    std::string itemId;
    int requestId = 0;
};

inline bool isSeerrItem(const JellyfinItem& item) {
    return item.externalSource == "seerr";
}

inline JellyfinItem jellyfinItemFromSeerrMedia(const SeerrMediaItem& media) {
    JellyfinItem item;
    item.id = media.id;
    item.name = media.name;
    item.type = media.television() ? "Series" : "Movie";
    item.overview = media.overview;
    item.tmdbId = media.tmdbId > 0 ? std::to_string(media.tmdbId) : std::string{};
    item.productionYear = media.productionYear;
    item.externalSource = "seerr";
    item.externalMediaType = media.mediaType;
    item.externalPosterUrl = media.posterUrl;
    item.externalBackdropUrl = media.backdropUrl;
    item.externalJellyfinId = media.jellyfinId;
    item.externalStatus = media.status;
    item.externalProgressLabel = media.progressLabel;
    item.externalProgressEta = media.progressEta;
    item.externalProgressPercent = media.progressPercent;
    item.externalRequestId = media.requestId;
    item.externalMediaStatus = media.mediaStatus;
    item.externalRequested = media.requested;
    item.externalAvailable = media.available;
    return item;
}

inline std::optional<SeerrDeleteRequest> seerrDeleteRequestFromJellyfinItem(const JellyfinItem& item) {
    if (!isSeerrItem(item) || item.externalRequestId <= 0) return std::nullopt;
    return SeerrDeleteRequest{
        .itemId = item.id,
        .requestId = item.externalRequestId,
    };
}

inline std::optional<SeerrMediaItem> seerrMediaFromJellyfinItem(const JellyfinItem& item) {
    if (!isSeerrItem(item) || item.tmdbId.empty()) return std::nullopt;
    int tmdbId = 0;
    const char* begin = item.tmdbId.data();
    const char* end = begin + item.tmdbId.size();
    const auto [parsedEnd, error] = std::from_chars(begin, end, tmdbId);
    if (error != std::errc{} || parsedEnd != end || tmdbId <= 0) return std::nullopt;
    SeerrMediaItem media;
    media.id = item.id;
    media.name = item.name;
    media.mediaType = item.externalMediaType;
    media.tmdbId = tmdbId;
    media.overview = item.overview;
    media.posterUrl = item.externalPosterUrl;
    media.backdropUrl = item.externalBackdropUrl;
    media.jellyfinId = item.externalJellyfinId;
    media.status = item.externalStatus;
    media.progressLabel = item.externalProgressLabel;
    media.progressEta = item.externalProgressEta;
    media.productionYear = item.productionYear;
    media.progressPercent = item.externalProgressPercent;
    media.requestId = item.externalRequestId;
    media.mediaStatus = item.externalMediaStatus;
    media.requested = item.externalRequested;
    media.available = item.externalAvailable;
    if (!media.valid()) return std::nullopt;
    return media;
}

// A library or Remux title that Seerr can request directly: a movie or series
// with a numeric TMDB id. Pending Seerr requests for the same title carry their
// status across, so asking again shows progress instead of a duplicate request.
inline std::optional<SeerrMediaItem> seerrRequestMediaFromLibraryItem(const JellyfinItem& item,
                                                                      const std::vector<SeerrMediaItem>& pending = {}) {
    if (isSeerrItem(item)) return seerrMediaFromJellyfinItem(item);
    const char* mediaType = item.type == "Movie" ? "movie" : (item.type == "Series" ? "tv" : nullptr);
    if (!mediaType || item.tmdbId.empty()) return std::nullopt;
    int tmdbId = 0;
    const char* begin = item.tmdbId.data();
    const char* end = begin + item.tmdbId.size();
    const auto [parsedEnd, error] = std::from_chars(begin, end, tmdbId);
    if (error != std::errc{} || parsedEnd != end || tmdbId <= 0) return std::nullopt;
    SeerrMediaItem media;
    media.mediaType = mediaType;
    media.tmdbId = tmdbId;
    media.id = seerrMediaId(media.mediaType, tmdbId);
    media.name = item.name;
    media.overview = item.overview;
    media.productionYear = item.productionYear;
    for (const auto& existing : pending) {
        if (existing.id != media.id) continue;
        media.requested = existing.requested;
        media.requestId = existing.requestId;
        media.mediaStatus = existing.mediaStatus;
        media.status = existing.status;
        media.progressLabel = existing.progressLabel;
        media.progressEta = existing.progressEta;
        media.progressPercent = existing.progressPercent;
        break;
    }
    return media;
}

// The title Seerr search should use when a direct request is not possible
// (an episode, or a title without a TMDB id).
inline std::string seerrSearchQueryForItem(const JellyfinItem& item) {
    if (item.type == "Episode" && !item.seriesName.empty()) return item.seriesName;
    return item.name;
}
