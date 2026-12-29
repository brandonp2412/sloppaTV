#pragma once

#include "app_settings.hpp"
#include "jellyfin_types.hpp"

#include <algorithm>
#include <chrono>
#include <string>
#include <utility>
#include <vector>

class PlaybackSessionState {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    static constexpr auto kMediaSegmentsRetryDelay = std::chrono::seconds(5);

    void reset() {
        begin(VideoZoomMode::Fit);
        clearActive();
        homeRefreshRequested_ = false;
        lastPlaybackSummary_.clear();
    }

    void begin(VideoZoomMode zoomMode) {
        mediaSegments_.clear();
        mediaSegmentsRequested_ = false;
        mediaSegmentsRetryAfter_ = {};
        fallbackAttempted_ = false;
        preparingSince_ = {};
        zoomMode_ = zoomMode;
    }

    [[nodiscard]] bool mediaSegmentsRequested() const { return mediaSegmentsRequested_; }

    bool beginMediaSegmentsRequest(TimePoint now = Clock::now()) {
        if (mediaSegmentsRequested_ || (mediaSegmentsRetryAfter_ != TimePoint{} && now < mediaSegmentsRetryAfter_)) {
            return false;
        }
        mediaSegmentsRequested_ = true;
        mediaSegmentsRetryAfter_ = {};
        return true;
    }

    void mediaSegmentsRequestFailed(TimePoint now = Clock::now()) {
        mediaSegmentsRequested_ = false;
        mediaSegmentsRetryAfter_ = now + kMediaSegmentsRetryDelay;
    }

    void resetMediaSegments() {
        mediaSegmentsRequested_ = false;
        mediaSegmentsRetryAfter_ = {};
        mediaSegments_.clear();
    }

    void setMediaSegments(std::vector<JellyfinMediaSegment> segments) {
        mediaSegments_ = std::move(segments);
        mediaSegmentsRetryAfter_ = {};
    }

    [[nodiscard]] const std::vector<JellyfinMediaSegment>& mediaSegments() const { return mediaSegments_; }

    [[nodiscard]] const JellyfinMediaSegment* activeSkippableSegment(int64_t positionTicks) const {
        for (const auto& segment : mediaSegments_) {
            if (segment.endTicks - segment.startTicks < 30000000) continue;
            if (isBogusRecap(activeItem_, segment)) continue;
            // External intro markers can be for a different cut or episode.
            // Do not offer a skip that would jump through most of this video.
            if (segment.type == "Intro" &&
                (segment.endTicks > 8LL * 60 * 10000000 ||
                 (activeItem_.runtimeTicks > 0 && segment.endTicks > activeItem_.runtimeTicks / 3))) {
                continue;
            }
            if (positionTicks >= segment.startTicks && positionTicks < segment.endTicks - 5000000) return &segment;
        }
        return nullptr;
    }

    [[nodiscard]] bool fallbackAttempted() const { return fallbackAttempted_; }

    void markFallbackAttempted() { fallbackAttempted_ = true; }

    void resetFallbackAttempted() { fallbackAttempted_ = false; }

    void beginPreparing(TimePoint now = Clock::now()) { preparingSince_ = now; }

    void clearPreparing() { preparingSince_ = {}; }

    [[nodiscard]] bool preparing() const { return preparingSince_ != TimePoint{}; }

    int64_t preparingElapsedMs(TimePoint now = Clock::now()) {
        if (!preparing()) {
            beginPreparing(now);
            return 0;
        }
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - preparingSince_).count();
    }

    [[nodiscard]] VideoZoomMode zoomMode() const { return zoomMode_; }

    void setZoomMode(VideoZoomMode mode) { zoomMode_ = mode; }

    void setActive(JellyfinItem item, PlaybackTarget target) {
        // An unprobed fallback may omit tracks. Never reuse track indexes from
        // the failed source; native demux discovery fills them in after open.
        const bool switchedSource =
            !target.mediaSourceId.empty() &&
            ((!item.mediaSourceId.empty() && item.mediaSourceId != target.mediaSourceId) ||
             (!activeTarget_.mediaSourceId.empty() && activeTarget_.mediaSourceId != target.mediaSourceId));
        if (!target.audioTracks.empty())
            item.audios = target.audioTracks;
        else if (switchedSource)
            item.audios.clear();
        if (!target.subtitleTracks.empty())
            item.subtitles = target.subtitleTracks;
        else if (switchedSource)
            item.subtitles.clear();
        if (!target.mediaSourceId.empty()) item.mediaSourceId = target.mediaSourceId;
        activeItem_ = std::move(item);
        activeTarget_ = std::move(target);
    }

    void clearActive() {
        activeItem_ = {};
        activeTarget_ = {};
    }

    [[nodiscard]] const JellyfinItem& activeItem() const { return activeItem_; }

    // MediaSource metadata can be unprobed when Remux starts a torrent. Merge
    // the actual demuxer tracks after playback opens without hiding external
    // subtitles already offered by the server.
    void mergeEmbeddedSubtitles(const std::vector<JellyfinSubtitleStream>& discovered) {
        for (const auto& track : discovered) {
            if (track.index < 0) continue;
            auto existing =
                std::find_if(activeItem_.subtitles.begin(), activeItem_.subtitles.end(),
                             [&](const JellyfinSubtitleStream& entry) { return entry.index == track.index; });
            if (existing == activeItem_.subtitles.end()) {
                activeItem_.subtitles.push_back(track);
            } else {
                if (!track.codec.empty()) existing->codec = track.codec;
                if (!track.language.empty()) existing->language = track.language;
                if (!track.title.empty()) existing->title = track.title;
                // The active demuxer's ff-index is authoritative after Remux
                // falls back to another release. Do not leave an earlier
                // server-side external track at the same index marked external.
                existing->forced = track.forced;
                existing->isDefault = track.isDefault;
                existing->isExternal = false;
                existing->deliveryUrl.clear();
                existing->discoveredByPlayer = true;
            }
        }
    }

    [[nodiscard]] const PlaybackTarget& activeTarget() const { return activeTarget_; }

    PlaybackTarget& activeTarget() { return activeTarget_; }

    void requestHomeRefresh() { homeRefreshRequested_ = true; }

    [[nodiscard]] bool homeRefreshRequested() const { return homeRefreshRequested_; }

    bool takeHomeRefreshRequest() {
        if (!homeRefreshRequested_) return false;
        homeRefreshRequested_ = false;
        return true;
    }

    [[nodiscard]] const std::string& lastPlaybackSummary() const { return lastPlaybackSummary_; }

    void setLastPlaybackSummary(std::string summary) { lastPlaybackSummary_ = std::move(summary); }

private:
    std::vector<JellyfinMediaSegment> mediaSegments_;
    bool mediaSegmentsRequested_ = false;
    TimePoint mediaSegmentsRetryAfter_{};
    bool fallbackAttempted_ = false;
    TimePoint preparingSince_{};
    VideoZoomMode zoomMode_ = VideoZoomMode::Fit;
    JellyfinItem activeItem_;
    PlaybackTarget activeTarget_;
    bool homeRefreshRequested_ = false;
    std::string lastPlaybackSummary_;
};
