#include "playback_session.hpp"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <vector>

int main() {
    using namespace std::chrono_literals;
    PlaybackSessionState state;
    assert(!state.mediaSegmentsRequested());
    assert(!state.fallbackAttempted());
    assert(state.zoomMode() == VideoZoomMode::Fit);

    {
        PlaybackSessionState selectedSourceState;
        JellyfinItem staleItem;
        JellyfinSubtitleStream staleSubtitle;
        staleSubtitle.index = 2;
        staleSubtitle.codec = "ass";
        staleSubtitle.language = "ita";
        staleItem.subtitles.push_back(staleSubtitle);
        PlaybackTarget selectedSource;
        selectedSource.mediaSourceId = "selected-source";
        selectedSource.subtitleTracks.push_back({
            .index = 9,
            .codec = "srt",
            .language = "eng",
            .title = "English (External)",
            .isExternal = true,
        });
        selectedSourceState.setActive(std::move(staleItem), std::move(selectedSource));
        assert(selectedSourceState.activeItem().subtitles.size() == 1);
        assert(selectedSourceState.activeItem().subtitles.front().index == 9);
        assert(selectedSourceState.activeItem().subtitles.front().isExternal);
        assert(selectedSourceState.activeItem().mediaSourceId == "selected-source");
    }

    // A source fallback without probed tracks must not retain indexes from
    // the failed torrent. The player discovers missing tracks on open.
    {
        PlaybackSessionState swapped;
        JellyfinItem stale;
        stale.mediaSourceId = "old-release";
        JellyfinAudioStream audio;
        audio.index = 4;
        stale.audios.push_back(audio);
        JellyfinSubtitleStream subtitle;
        subtitle.index = 8;
        stale.subtitles.push_back(subtitle);
        PlaybackTarget unprobed;
        unprobed.mediaSourceId = "new-release";
        swapped.setActive(stale, unprobed);
        assert(swapped.activeItem().audios.empty());
        assert(swapped.activeItem().subtitles.empty());
        assert(swapped.activeItem().mediaSourceId == "new-release");

        // Without a source change, the hydrated track list is still valid.
        swapped.clearActive();
        unprobed.mediaSourceId = "old-release";
        swapped.setActive(stale, unprobed);
        assert(swapped.activeItem().audios.size() == 1);
        assert(swapped.activeItem().subtitles.size() == 1);
    }

    JellyfinItem activeItem;
    activeItem.id = "episode-1";
    PlaybackTarget activeTarget;
    activeTarget.url = "https://media.example/episode-1";
    activeTarget.audioStreamIndex = 3;
    state.setActive(activeItem, activeTarget);
    assert(state.activeItem().id == "episode-1");
    assert(state.activeTarget().url == activeTarget.url);
    state.mergeEmbeddedSubtitles({{
        .index = 3,
        .codec = "ass",
        .language = "eng",
        .title = "Full Subtitles",
        .discoveredByPlayer = true,
    }});
    assert(state.activeItem().subtitles.size() == 1);
    assert(state.activeItem().subtitles.front().index == 3);
    assert(state.activeItem().subtitles.front().discoveredByPlayer);
    state.mergeEmbeddedSubtitles({{
        .index = 3,
        .codec = "ass",
        .language = "eng",
        .title = "Full Subtitles [P9]",
        .discoveredByPlayer = true,
    }});
    assert(state.activeItem().subtitles.size() == 1);
    assert(state.activeItem().subtitles.front().title == "Full Subtitles [P9]");

    // Real demuxed tracks override a stale server external track at the
    // same ff-index after source replacement.
    auto collidedItem = state.activeItem();
    collidedItem.subtitles = {{
        .index = 3,
        .codec = "srt",
        .language = "eng",
        .title = "External English",
        .isExternal = true,
        .deliveryUrl = "https://media.test/external.srt",
    }};
    state.setActive(collidedItem, state.activeTarget());
    state.mergeEmbeddedSubtitles({{
        .index = 3,
        .codec = "dvd_subtitle",
        .language = "dan",
        .title = "Danish",
        .discoveredByPlayer = true,
    }});
    assert(state.activeItem().subtitles.size() == 1);
    assert(state.activeItem().subtitles.front().language == "dan");
    assert(!state.activeItem().subtitles.front().isExternal);
    assert(state.activeItem().subtitles.front().deliveryUrl.empty());

    state.activeTarget().audioStreamIndex = 7;
    assert(state.activeTarget().audioStreamIndex == 7);

    state.begin(VideoZoomMode::Fill);
    assert(state.activeItem().id == "episode-1");
    assert(state.activeTarget().url == activeTarget.url);
    assert(!state.mediaSegmentsRequested());
    assert(!state.fallbackAttempted());
    assert(!state.preparing());
    assert(state.zoomMode() == VideoZoomMode::Fill);

    const auto preparingStart = PlaybackSessionState::Clock::now();
    assert(state.preparingElapsedMs(preparingStart) == 0);
    assert(state.preparing());
    assert(state.preparingElapsedMs(preparingStart + 14999ms) == 14999);
    state.clearPreparing();
    assert(!state.preparing());
    state.beginPreparing(preparingStart + 1s);
    assert(state.preparingElapsedMs(preparingStart + 3s) == 2000);

    const auto requestStart = PlaybackSessionState::Clock::now();
    assert(state.beginMediaSegmentsRequest(requestStart));
    assert(!state.beginMediaSegmentsRequest(requestStart));
    state.mediaSegmentsRequestFailed(requestStart);
    assert(!state.mediaSegmentsRequested());
    assert(!state.beginMediaSegmentsRequest(requestStart + 4999ms));
    assert(state.beginMediaSegmentsRequest(requestStart + 5000ms));
    state.setMediaSegments({
        JellyfinMediaSegment{"Intro", 10'000'000, 60'000'000},
        JellyfinMediaSegment{"Tiny", 70'000'000, 80'000'000},
    });
    assert(!state.activeSkippableSegment(5'000'000));
    const auto intro = state.activeSkippableSegment(20'000'000);
    assert(intro);
    assert(intro->type == "Intro");
    assert(!state.activeSkippableSegment(75'000'000));
    assert(state.mediaSegmentsRequested());

    // A marker from a mismatched episode/cut must never skip to the end.
    JellyfinItem shortEpisode;
    shortEpisode.id = "short-episode";
    shortEpisode.runtimeTicks = 18LL * 60 * 10000000;
    state.setActive(shortEpisode, activeTarget);
    state.setMediaSegments({
        {"Intro", 0, 17LL * 60 * 10000000},
        {"Outro", 17LL * 60 * 10000000, 18LL * 60 * 10000000},
    });
    assert(state.activeSkippableSegment(10LL * 10000000) == nullptr);
    assert(state.activeSkippableSegment(17LL * 60 * 10000000) != nullptr);
    state.setMediaSegments({{"Intro", 80LL * 10000000, 170LL * 10000000}});
    assert(state.activeSkippableSegment(90LL * 10000000) != nullptr);
    state.setMediaSegments({{"Intro", 0, 9LL * 60 * 10000000}});
    assert(state.activeSkippableSegment(10LL * 10000000) == nullptr);

    JellyfinItem premiere;
    premiere.type = "Episode";
    premiere.parentIndexNumber = 1;
    premiere.indexNumber = 1;
    state.setActive(premiere, {});
    state.setMediaSegments({{.type = "Recap", .startTicks = 0, .endTicks = 848760000}});
    assert(state.activeSkippableSegment(10LL * 10000000) == nullptr);
    premiere.parentIndexNumber = 2;
    state.setActive(premiere, {});
    assert(state.activeSkippableSegment(10LL * 10000000) != nullptr);
    premiere.parentIndexNumber = 1;
    premiere.indexNumber = 2;
    state.setActive(premiere, {});
    assert(state.activeSkippableSegment(10LL * 10000000) != nullptr);

    state.requestHomeRefresh();
    assert(state.homeRefreshRequested());
    assert(state.takeHomeRefreshRequest());
    assert(!state.homeRefreshRequested());
    assert(!state.takeHomeRefreshRequest());
    state.requestHomeRefresh();
    state.begin(VideoZoomMode::Fill);
    assert(state.homeRefreshRequested());

    state.markFallbackAttempted();
    assert(state.fallbackAttempted());
    state.setLastPlaybackSummary("DirectPlay / h264 / 1920X1080");
    assert(state.lastPlaybackSummary() == "DirectPlay / h264 / 1920X1080");
    state.begin(VideoZoomMode::Fill);
    assert(state.lastPlaybackSummary() == "DirectPlay / h264 / 1920X1080");
    state.resetMediaSegments();
    assert(!state.mediaSegmentsRequested());
    assert(state.mediaSegments().empty());

    state.reset();
    assert(state.activeItem().id.empty());
    assert(state.activeTarget().url.empty());
    assert(!state.homeRefreshRequested());
    assert(state.lastPlaybackSummary().empty());
    assert(!state.fallbackAttempted());
    assert(!state.preparing());
    assert(state.zoomMode() == VideoZoomMode::Fit);
    return 0;
}
