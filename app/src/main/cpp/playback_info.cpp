#include "playback_info.hpp"
#include "audio_policy.hpp"

#include "media_player_policy.hpp"
#include "subtitle_policy.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <vector>
#include <nlohmann/json.hpp>
#include <sstream>

using nlohmann::json;

namespace {
template <typename T> T scalarValueOr(const json& value, const char* key, T fallback) {
    const auto match = value.find(key);
    if (match == value.end() || match->is_null()) return fallback;
    try {
        return match->get<T>();
    } catch (const json::exception&) {
        return fallback;
    }
}

std::string playbackSourceFingerprint(const json& source) {
    const auto path = scalarValueOr(source, "Path", std::string{});
    const auto runtime = scalarValueOr<int64_t>(source, "RunTimeTicks", 0);
    if (path.empty() || runtime <= 0 || !source.contains("MediaStreams") || !source["MediaStreams"].is_array())
        return {};
    json streams = json::array();
    for (const auto& track : source["MediaStreams"]) {
        if (!track.is_object() || scalarValueOr(track, "IsExternal", false)) continue;
        json physical;
        for (const char* key : {"Index", "Type", "Codec", "Language", "Channels", "SampleRate", "Width", "Height",
                                "RealFrameRate", "AverageFrameRate"})
            physical[key] = track.value(key, json(nullptr));
        streams.push_back(std::move(physical));
    }
    if (streams.empty()) return {};
    // IDs and ETags can both be aliases. Delivery URLs and external providers
    // can change without changing the release; exclude them from this identity.
    const std::string identity = json{
        {"path", path},
        {"runtime", runtime},
        {"size", scalarValueOr<int64_t>(source, "Size", 0)},
        {"container", scalarValueOr(source, "Container", std::string{})},
        {"streams",
         std::move(streams)}}.dump();
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char value : identity) {
        hash ^= value;
        hash *= 1099511628211ULL;
    }
    std::ostringstream out;
    out << std::hex << hash;
    return out.str();
}

bool isNoStreamsPlaceholder(const json& source) {
    // Remux exposes an explicit sentinel media source when provider lookup
    // yielded no playable streams. It advertises DirectPlay/DirectStream so
    // generic Jellyfin clients can render its placeholder clip, but SloppaTV
    // must not mistake that clip for successful media playback.
    return source.is_object() && scalarValueOr(source, "Path", std::string{}) == "/videos/no-streams";
}

std::string joinCodecs(const std::vector<std::string>& codecs) {
    std::ostringstream out;
    for (size_t index = 0; index < codecs.size(); ++index) {
        if (index) out << ',';
        out << codecs[index];
    }
    return out.str();
}
} // namespace

std::string buildPlaybackInfoRequestBody(const JellyfinSession& session, const JellyfinItem& item,
                                         const PlaybackProfilePlan& plan, PlaybackOverrides overrides,
                                         int maxStreamingBitrate, int maxAudioChannels, int audioStreamIndex,
                                         int subtitleStreamIndex) {
    // Embedded libmpv renders these formats itself. Advertise embedded support so
    // Jellyfin does not burn PGS/ASS/etc. into the video and force a transcode.
    // Text formats may still be delivered externally when Jellyfin prefers that.
    json subtitleProfiles = json::array({
        {{"Format", "vtt"}, {"Method", "External"}},
        {{"Format", "vtt"}, {"Method", "Embed"}},
        {{"Format", "webvtt"}, {"Method", "External"}},
        {{"Format", "webvtt"}, {"Method", "Embed"}},
        {{"Format", "srt"}, {"Method", "External"}},
        {{"Format", "srt"}, {"Method", "Embed"}},
        {{"Format", "subrip"}, {"Method", "External"}},
        {{"Format", "subrip"}, {"Method", "Embed"}},
        {{"Format", "mov_text"}, {"Method", "External"}},
        {{"Format", "mov_text"}, {"Method", "Embed"}},
        {{"Format", "ass"}, {"Method", "External"}},
        {{"Format", "ass"}, {"Method", "Embed"}},
        {{"Format", "ssa"}, {"Method", "External"}},
        {{"Format", "ssa"}, {"Method", "Embed"}},
        {{"Format", "pgs"}, {"Method", "Embed"}},
        {{"Format", "pgssub"}, {"Method", "Embed"}},
        {{"Format", "hdmv_pgs_subtitle"}, {"Method", "Embed"}},
        {{"Format", "dvdsub"}, {"Method", "Embed"}},
        {{"Format", "dvd_subtitle"}, {"Method", "Embed"}},
        {{"Format", "dvbsub"}, {"Method", "Embed"}},
        {{"Format", "dvb_subtitle"}, {"Method", "Embed"}},
        {{"Format", "xsub"}, {"Method", "Embed"}},
    });

    const std::string videoCodecList = joinCodecs(plan.videoCodecs);
    const std::string serverStreamVideoCodecs = serverStreamVideoCodecList(plan.videoCodecs);
    const std::string audioCodecList = joinCodecs(plan.audioCodecs);
    const std::string transcodeAudioCodecList = joinCodecs(plan.transcodeAudioCodecs);
    json profile = {
        {"Name", "sloppaTV-Native"},
        {"MaxStaticBitrate", 120000000},
        {"MaxStreamingBitrate", std::max(1000000, maxStreamingBitrate)},
        {"MusicStreamingTranscodingBitrate", 192000},
        {"DirectPlayProfiles", json::array({
                                   {
                                       {"Container", "mkv,matroska,mp4,m4v,mov,ts,mpegts,webm"},
                                       {"Type", "Video"},
                                       {"VideoCodec", videoCodecList},
                                       {"AudioCodec", audioCodecList},
                                   },
                               })},
        {"TranscodingProfiles", json::array({
                                    {
                                        {"Container", "ts"},
                                        {"Type", "Video"},
                                        {"VideoCodec", serverStreamVideoCodecs},
                                        {"AudioCodec", transcodeAudioCodecList},
                                        {"Protocol", "hls"},
                                        {"Context", "Streaming"},
                                        {"CopyTimestamps", false},
                                        {"EnableSubtitlesInManifest", true},
                                        {"MaxAudioChannels", std::to_string(maxAudioChannels)},
                                    },
                                })},
        {"CodecProfiles", json::array({
                              {
                                  {"Type", "VideoAudio"},
                                  {"Conditions", json::array({
                                                     {
                                                         {"Condition", "LessThanEqual"},
                                                         {"Property", "AudioChannels"},
                                                         {"Value", std::to_string(maxAudioChannels)},
                                                         {"IsRequired", false},
                                                     },
                                                 })},
                              },
                          })},
        {"SubtitleProfiles", std::move(subtitleProfiles)},
    };

    const PlaybackRequestFlags requestFlags = playbackRequestFlags(plan, overrides);
    json body = {
        {"UserId", session.userId},
        {"StartTimeTicks", item.positionTicks},
        {"MediaSourceId", item.mediaSourceId.empty() ? json(nullptr) : json(item.mediaSourceId)},
        {"DeviceProfile", std::move(profile)},
        {"AudioStreamIndex", audioStreamIndex >= 0 ? json(audioStreamIndex) : json(nullptr)},
        {"MaxAudioChannels", maxAudioChannels},
        {"EnableDirectPlay", requestFlags.enableDirectPlay},
        {"EnableDirectStream", requestFlags.enableDirectStream},
        {"EnableTranscoding", true},
        {"AllowVideoStreamCopy", requestFlags.allowVideoStreamCopy},
        {"AllowAudioStreamCopy", requestFlags.allowAudioStreamCopy},
        {"AutoOpenLiveStream", true},
    };
    if (subtitleStreamIndex != kSubtitleServerDefaultIndex) {
        body["SubtitleStreamIndex"] = subtitleStreamIndex;
    }
    return body.dump();
}

ApiValueResult<PlaybackInfoOffer> parsePlaybackInfoOffer(std::string_view responseBody, int audioStreamIndex,
                                                         int subtitleStreamIndex, PlaybackOverrides overrides,
                                                         std::string_view requestedMediaSourceId,
                                                         std::string_view preferredAudioLanguage,
                                                         std::string_view fallbackAudioLanguage) {
    ApiValueResult<PlaybackInfoOffer> result;
    try {
        const auto data = json::parse(responseBody);
        if (!data.contains("MediaSources") || !data["MediaSources"].is_array() || data["MediaSources"].empty()) {
            result.error = "Jellyfin returned no playable media source";
            return result;
        }

        const auto& sources = data["MediaSources"];
        const auto firstObject = std::find_if(sources.begin(), sources.end(), [](const json& candidate) {
            return candidate.is_object() && !isNoStreamsPlaceholder(candidate);
        });
        if (firstObject == sources.end()) {
            const bool remuxUnavailable = std::any_of(sources.begin(), sources.end(), isNoStreamsPlaceholder);
            result.error = remuxUnavailable ? "No playable Remux source (720p minimum)"
                                            : "Jellyfin returned no playable media source";
            return result;
        }
        // Jellyfin can return multiple media versions. Rank each source with the same
        // route policy used by resolvePlayback so forced server-stream/transcode modes
        // cannot accidentally select a direct-play-only version and report a false
        // "no playback path" failure. Stable ranking preserves the first server result
        // when routes are equivalent or when older/noisy servers omit all capability flags.
        std::vector<json::const_iterator> candidates;
        for (auto candidate = firstObject; candidate != sources.end(); ++candidate) {
            if (candidate->is_object() && !isNoStreamsPlaceholder(*candidate)) candidates.push_back(candidate);
        }
        // Preserve the server's ordering. Remux may have spent the PlaybackInfo
        // budget proving the first torrent (or one of its internal fallbacks)
        // readable; re-sorting by advertised seeders or preferring an unprobed
        // later DirectPlay flag can make the URL SloppaTV opens differ from the
        // source whose bytes were actually verified.
        auto source = candidates.front();
        if (!requestedMediaSourceId.empty()) {
            const auto requested = std::find_if(candidates.begin(), candidates.end(), [&](const auto& candidate) {
                if (scalarValueOr(*candidate, "Id", std::string{}) != requestedMediaSourceId) return false;
                const std::string transcodingUrl = scalarValueOr(*candidate, "TranscodingUrl", std::string{});
                return choosePlaybackServerRoute(
                           {
                               .supportsDirectPlay = scalarValueOr(*candidate, "SupportsDirectPlay", false),
                               .supportsDirectStream = scalarValueOr(*candidate, "SupportsDirectStream", false),
                               .supportsTranscoding = scalarValueOr(*candidate, "SupportsTranscoding", false),
                               .transcodingUrl = transcodingUrl,
                           },
                           overrides) != PlaybackServerRoute::Unavailable;
            });
            if (requested != candidates.end()) source = *requested;
        } else {
            const std::string firstTranscodingUrl = scalarValueOr(*source, "TranscodingUrl", std::string{});
            const PlaybackServerRoute firstRoute = choosePlaybackServerRoute(
                {
                    .supportsDirectPlay = scalarValueOr(*source, "SupportsDirectPlay", false),
                    .supportsDirectStream = scalarValueOr(*source, "SupportsDirectStream", false),
                    .supportsTranscoding = scalarValueOr(*source, "SupportsTranscoding", false),
                    .transcodingUrl = firstTranscodingUrl,
                },
                overrides);
            if (firstRoute == PlaybackServerRoute::Unavailable) {
                const auto usable =
                    std::find_if(std::next(candidates.begin()), candidates.end(), [&](const auto& candidate) {
                        const std::string transcodingUrl = scalarValueOr(*candidate, "TranscodingUrl", std::string{});
                        return choosePlaybackServerRoute(
                                   {
                                       .supportsDirectPlay = scalarValueOr(*candidate, "SupportsDirectPlay", false),
                                       .supportsDirectStream = scalarValueOr(*candidate, "SupportsDirectStream", false),
                                       .supportsTranscoding = scalarValueOr(*candidate, "SupportsTranscoding", false),
                                       .transcodingUrl = transcodingUrl,
                                   },
                                   overrides) != PlaybackServerRoute::Unavailable;
                    });
                if (usable != candidates.end()) source = *usable;
            }
        }

        PlaybackInfoOffer offer;
        offer.sourceCount = static_cast<int>(sources.size());
        offer.directPlaySourceCount =
            static_cast<int>(std::count_if(sources.begin(), sources.end(), [](const json& candidate) {
                return candidate.is_object() && !isNoStreamsPlaceholder(candidate) &&
                       scalarValueOr(candidate, "SupportsDirectPlay", false);
            }));
        offer.playSessionId = scalarValueOr(data, "PlaySessionId", std::string{});
        offer.mediaSourceId = scalarValueOr(*source, "Id", std::string{});
        // Fall back through this request's availability-ranked ordering, never
        // backwards to an already attempted version (A -> B -> A loop).
        for (auto candidate = std::next(std::find(candidates.begin(), candidates.end(), source));
             candidate != candidates.end(); ++candidate) {
            const std::string id = scalarValueOr(**candidate, "Id", std::string{});
            if (id.empty() || id == offer.mediaSourceId) continue;
            const std::string transcodingUrl = scalarValueOr(**candidate, "TranscodingUrl", std::string{});
            // A viable backup may require DirectStream or transcoding. Applying
            // the same route policy as selection avoids skipping the only usable
            // fallback when DirectPlay is unavailable on the alternate source.
            if (choosePlaybackServerRoute(
                    {
                        .supportsDirectPlay = scalarValueOr(**candidate, "SupportsDirectPlay", false),
                        .supportsDirectStream = scalarValueOr(**candidate, "SupportsDirectStream", false),
                        .supportsTranscoding = scalarValueOr(**candidate, "SupportsTranscoding", false),
                        .transcodingUrl = transcodingUrl,
                    },
                    overrides) == PlaybackServerRoute::Unavailable)
                continue;
            offer.alternativeMediaSourceId = id;
            break;
        }
        // Stream indexes are scoped to a media file. After choosing a different
        // torrent, index 1 can be Italian where index 1 was English on the
        // previous source. Match the intended language against THIS source's
        // audio tracks and carry the native ordinal to libmpv.
        offer.sourceFingerprint = playbackSourceFingerprint(*source);
        offer.sourceRuntimeTicks = scalarValueOr<int64_t>(*source, "RunTimeTicks", 0);
        offer.serverDefaultAudioStreamIndex = scalarValueOr(*source, "DefaultAudioStreamIndex", -1);
        offer.audioStreamIndex = offer.serverDefaultAudioStreamIndex;
        if (source->contains("MediaStreams") && (*source)["MediaStreams"].is_array()) {
            for (const auto& track : (*source)["MediaStreams"]) {
                if (!track.is_object()) continue;
                const std::string type = scalarValueOr(track, "Type", std::string{});
                if (type == "Audio") {
                    JellyfinAudioStream audio;
                    audio.index = scalarValueOr(track, "Index", -1);
                    audio.language = scalarValueOr(track, "Language", std::string{});
                    audio.codec = scalarValueOr(track, "Codec", std::string{});
                    audio.title = scalarValueOr(track, "DisplayTitle", std::string{});
                    audio.channels = scalarValueOr(track, "Channels", 0);
                    audio.isDefault = scalarValueOr(track, "IsDefault", false);
                    if (audio.index >= 0) offer.audioTracks.push_back(std::move(audio));
                } else if (type == "Subtitle") {
                    JellyfinSubtitleStream subtitle;
                    subtitle.index = scalarValueOr(track, "Index", -1);
                    subtitle.language = scalarValueOr(track, "Language", std::string{});
                    subtitle.codec = scalarValueOr(track, "Codec", std::string{});
                    subtitle.title = scalarValueOr(track, "DisplayTitle", std::string{});
                    subtitle.forced = scalarValueOr(track, "IsForced", false);
                    subtitle.isDefault = scalarValueOr(track, "IsDefault", false);
                    subtitle.isExternal = scalarValueOr(track, "IsExternal", false);
                    subtitle.deliveryUrl = scalarValueOr(track, "DeliveryUrl", std::string{});
                    if (subtitle.index >= 0) offer.subtitleTracks.push_back(std::move(subtitle));
                }
            }
        }
        // Audio precedence:
        //  1. the language of a track the user (or a saved series preference)
        //     explicitly chose, re-mapped onto THIS source's tracks;
        //  2. the explicitly requested index when no language was carried;
        //  3. the server's DefaultAudioStreamIndex when the client made no
        //     choice. Remux and Jellyfin resolve it from the user's audio
        //     preference or the title's original language;
        //  4. a track in the fallback language (English);
        //  5. the container's default-flagged track, then the first track.
        // Untagged tracks never satisfy a language match.
        const auto withLanguage = [&](std::string_view language) {
            if (!audioLanguageKnown(language)) return offer.audioTracks.end();
            return std::find_if(
                offer.audioTracks.begin(), offer.audioTracks.end(), [&](const JellyfinAudioStream& track) {
                    return audioLanguageKnown(track.language) && audioLanguageEquals(track.language, language);
                });
        };
        const auto withIndex = [&](int index) {
            if (index < 0) return offer.audioTracks.end();
            return std::find_if(offer.audioTracks.begin(), offer.audioTracks.end(),
                                [&](const JellyfinAudioStream& track) { return track.index == index; });
        };
        auto chosenAudio = withLanguage(preferredAudioLanguage);
        if (chosenAudio == offer.audioTracks.end() && preferredAudioLanguage.empty())
            chosenAudio = withIndex(audioStreamIndex);
        if (chosenAudio == offer.audioTracks.end() && audioStreamIndex < 0)
            chosenAudio = withIndex(offer.serverDefaultAudioStreamIndex);
        if (chosenAudio == offer.audioTracks.end()) chosenAudio = withLanguage(fallbackAudioLanguage);
        if (chosenAudio == offer.audioTracks.end()) {
            chosenAudio = std::find_if(offer.audioTracks.begin(), offer.audioTracks.end(),
                                       [](const JellyfinAudioStream& track) { return track.isDefault; });
        }
        if (chosenAudio == offer.audioTracks.end() && !offer.audioTracks.empty())
            chosenAudio = offer.audioTracks.begin();
        if (chosenAudio != offer.audioTracks.end()) {
            offer.audioOrdinal = static_cast<int>(std::distance(offer.audioTracks.begin(), chosenAudio));
            offer.audioStreamIndex = chosenAudio->index;
        } else if (audioStreamIndex >= 0) {
            // Metadata-poor servers: retain the explicit request when there
            // are no source-local tracks to re-map.
            offer.audioStreamIndex = audioStreamIndex;
        }
        offer.subtitleStreamIndex = resolvedSubtitleIndex(
            subtitleStreamIndex, scalarValueOr(*source, "DefaultSubtitleStreamIndex", kSubtitleOffIndex));
        offer.transcodingUrl = scalarValueOr(*source, "TranscodingUrl", std::string{});
        offer.container = scalarValueOr(*source, "Container", std::string{});
        offer.supportsDirectPlay = scalarValueOr(*source, "SupportsDirectPlay", false);
        offer.supportsDirectStream = scalarValueOr(*source, "SupportsDirectStream", false);
        offer.supportsTranscoding = scalarValueOr(*source, "SupportsTranscoding", false);

        if (offer.subtitleStreamIndex >= 0 && source->contains("MediaStreams") &&
            (*source)["MediaStreams"].is_array()) {
            const auto stream = std::find_if(
                (*source)["MediaStreams"].begin(), (*source)["MediaStreams"].end(), [&](const json& candidate) {
                    return candidate.is_object() && scalarValueOr(candidate, "Type", std::string{}) == "Subtitle" &&
                           scalarValueOr(candidate, "Index", -1) == offer.subtitleStreamIndex;
                });
            if (stream != (*source)["MediaStreams"].end()) {
                const std::string subtitleCodec = scalarValueOr(*stream, "Codec", std::string{});
                const std::string delivery = scalarValueOr(*stream, "DeliveryMethod", std::string{});
                const std::string deliveryUrl = scalarValueOr(*stream, "DeliveryUrl", std::string{});
                if (delivery == "External" && !deliveryUrl.empty() &&
                    subtitleStrategy(subtitleCodec) != SubtitleStrategy::ServerTranscode) {
                    offer.subtitleDeliveryUrl = deliveryUrl;
                }
            }
        }

        result.value = std::move(offer);
        result.ok = true;
    } catch (const std::exception& e) {
        result.error = std::string("Unable to parse playback info: ") + e.what();
    }
    return result;
}
