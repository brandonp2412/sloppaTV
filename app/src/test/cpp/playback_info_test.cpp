#include "playback_info.hpp"

#include <cassert>
#include <nlohmann/json.hpp>

using nlohmann::json;

void testSourceFingerprintsIgnoreAliasesAndDetectBackingChanges() {
    json source = {
        {"Id", "alias"},
        {"ETag", "alias"},
        {"Path", "/releases/episode.mkv"},
        {"RunTimeTicks", 13363410000LL},
        {"Container", "mkv"},
        {"SupportsDirectPlay", true},
        {"MediaStreams",
         json::array({{{"Index", 0}, {"Type", "Video"}, {"Codec", "h264"}, {"Width", 1280}, {"Height", 720}},
                      {{"Index", 1}, {"Type", "Audio"}, {"Codec", "aac"}, {"Language", "eng"}, {"Channels", 2}}})}};
    const auto fingerprint = [](const json& value) {
        const auto parsed = parsePlaybackInfoOffer(json{{"MediaSources", json::array({value})}}.dump(), 1, -1);
        assert(parsed.ok);
        assert(parsed.value.sourceRuntimeTicks == value.value("RunTimeTicks", int64_t{0}));
        return parsed.value.sourceFingerprint;
    };
    const auto expected = fingerprint(source);
    assert(!expected.empty());
    auto alias = source;
    alias["Id"] = "other-alias";
    alias["ETag"] = "other-alias";
    assert(fingerprint(alias) == expected);
    alias["MediaStreams"].push_back(
        {{"Index", 7}, {"Type", "Subtitle"}, {"IsExternal", true}, {"DeliveryUrl", "https://provider/new-captions"}});
    assert(fingerprint(alias) == expected);
    auto changed = source;
    changed["MediaStreams"][1]["Codec"] = "ac3";
    assert(fingerprint(changed) != expected);
    changed = source;
    changed["RunTimeTicks"] = 13363840000LL;
    assert(fingerprint(changed) != expected);
    changed = source;
    changed["Path"] = "/releases/another-edit.mkv";
    assert(fingerprint(changed) != expected);
    changed = source;
    changed.erase("Path");
    assert(fingerprint(changed).empty());
    changed = source;
    changed["Size"] = 123456789;
    assert(fingerprint(changed) != expected);
}

int main() {
    testSourceFingerprintsIgnoreAliasesAndDetectBackingChanges();
    JellyfinSession session;
    session.userId = "user";

    JellyfinItem item;
    item.id = "episode";
    item.mediaSourceId = "source";
    item.positionTicks = 12345;

    PlaybackProfilePlan plan;
    plan.videoCodecs = {"hevc", "h264", "mpeg4"};
    plan.audioCodecs = {"aac", "eac3", "mp2", "pcm_s16le"};
    plan.transcodeAudioCodecs = {"aac"};
    plan.maxAudioChannels = 6;
    plan.allowAudioStreamCopy = true;

    const std::string request = buildPlaybackInfoRequestBody(session, item, plan, {}, 50000000, 6, 2, 5);
    const auto body = json::parse(request);
    assert(body["UserId"] == "user");
    assert(body["StartTimeTicks"] == 12345);
    assert(body["MediaSourceId"] == "source");
    assert(body["AudioStreamIndex"] == 2);
    assert(body["SubtitleStreamIndex"] == 5);
    assert(body["MaxAudioChannels"] == 6);
    assert(body["EnableDirectPlay"].get<bool>());
    assert(body["AllowAudioStreamCopy"].get<bool>());
    assert(body["DeviceProfile"]["MaxStreamingBitrate"] == 50000000);
    assert(body["DeviceProfile"]["DirectPlayProfiles"][0]["VideoCodec"] == "hevc,h264,mpeg4");
    assert(body["DeviceProfile"]["DirectPlayProfiles"][0]["AudioCodec"] == "aac,eac3,mp2,pcm_s16le");
    bool hasPgsEmbed = false;
    bool hasPgsEncode = false;
    bool hasAssEmbed = false;
    for (const auto& subtitleProfile : body["DeviceProfile"]["SubtitleProfiles"]) {
        const std::string format = subtitleProfile.value("Format", std::string{});
        const std::string method = subtitleProfile.value("Method", std::string{});
        if ((format == "pgs" || format == "pgssub") && method == "Embed") hasPgsEmbed = true;
        if ((format == "pgs" || format == "pgssub") && method == "Encode") hasPgsEncode = true;
        if (format == "ass" && method == "Embed") hasAssEmbed = true;
    }
    assert(hasPgsEmbed);
    assert(!hasPgsEncode);
    assert(hasAssEmbed);

    PlaybackOverrides forceTranscode;
    forceTranscode.forceTranscode = true;
    const auto forced = json::parse(
        buildPlaybackInfoRequestBody(session, item, plan, forceTranscode, 500000, 2, -1, kSubtitleServerDefaultIndex));
    assert(forced["DeviceProfile"]["MaxStreamingBitrate"] == 1000000);
    assert(!forced["EnableDirectPlay"].get<bool>());
    assert(!forced["EnableDirectStream"].get<bool>());
    assert(forced["MediaSourceId"] == "source");
    assert(forced["AudioStreamIndex"].is_null());
    assert(!forced.contains("SubtitleStreamIndex"));

    PlaybackOverrides forceServerStream;
    forceServerStream.forceServerStream = true;
    const auto streamed =
        json::parse(buildPlaybackInfoRequestBody(session, item, plan, forceServerStream, 50000000, 6, 2, 5));
    assert(!streamed["EnableDirectPlay"].get<bool>());
    assert(streamed["EnableDirectStream"].get<bool>());
    assert(streamed["AllowVideoStreamCopy"].get<bool>());

    const std::string response = R"({
        "PlaySessionId":"play-session",
        "MediaSources":[{
            "Id":"resolved-source",
            "Container":"mkv",
            "DefaultAudioStreamIndex":3,
            "DefaultSubtitleStreamIndex":7,
            "SupportsDirectPlay":true,
            "SupportsDirectStream":true,
            "SupportsTranscoding":true,
            "TranscodingUrl":"/Videos/episode/master.m3u8",
            "MediaStreams":[
                {"Type":"Subtitle","Index":7,"Codec":"srt","Language":"eng","DisplayTitle":"English External","IsDefault":true,"IsForced":false,"IsExternal":true,"DeliveryMethod":"External","DeliveryUrl":"/Videos/episode/subtitles/7/0/Stream.srt"}
            ]
        }]
    })";
    auto offer = parsePlaybackInfoOffer(response, -1, kSubtitleServerDefaultIndex);
    assert(offer.ok);
    assert(offer.value.playSessionId == "play-session");
    assert(offer.value.mediaSourceId == "resolved-source");
    assert(offer.value.audioStreamIndex == 3);
    assert(offer.value.subtitleStreamIndex == 7);
    assert(offer.value.subtitleTracks.size() == 1);
    assert(offer.value.subtitleTracks[0].index == 7);
    assert(offer.value.subtitleTracks[0].codec == "srt");
    assert(offer.value.subtitleTracks[0].language == "eng");
    assert(offer.value.subtitleTracks[0].title == "English External");
    assert(offer.value.subtitleTracks[0].isDefault);
    assert(offer.value.subtitleTracks[0].isExternal);
    assert(offer.value.subtitleTracks[0].deliveryUrl == "/Videos/episode/subtitles/7/0/Stream.srt");
    assert(offer.value.subtitleDeliveryUrl == "/Videos/episode/subtitles/7/0/Stream.srt");
    assert(offer.value.transcodingUrl == "/Videos/episode/master.m3u8");
    assert(offer.value.container == "mkv");
    assert(offer.value.supportsDirectPlay);

    const std::string pgsResponse = R"({
        "MediaSources":[{
            "Id":"source",
            "DefaultSubtitleStreamIndex":4,
            "MediaStreams":[
                {"Type":"Subtitle","Index":4,"Codec":"pgs","DeliveryMethod":"External","DeliveryUrl":"/subtitle"}
            ]
        }]
    })";
    offer = parsePlaybackInfoOffer(pgsResponse, 8, 4);
    assert(offer.ok);
    assert(offer.value.audioStreamIndex == 8);
    assert(offer.value.subtitleStreamIndex == 4);
    assert(offer.value.subtitleDeliveryUrl == "/subtitle");

    const auto noisyOffer = parsePlaybackInfoOffer(R"({
        "PlaySessionId": null,
        "MediaSources": [
            null,
            {
                "Id": "usable-source",
                "Container": null,
                "DefaultAudioStreamIndex": null,
                "DefaultSubtitleStreamIndex": null,
                "SupportsDirectPlay": true,
                "SupportsDirectStream": null,
                "SupportsTranscoding": true,
                "TranscodingUrl": null,
                "MediaStreams": [null, {"Type":"Subtitle","Index":4,"Codec":null}]
            }
        ]
    })",
                                                   -1, kSubtitleServerDefaultIndex);
    assert(noisyOffer.ok);
    assert(noisyOffer.value.mediaSourceId == "usable-source");
    assert(noisyOffer.value.audioStreamIndex == -1);
    assert(noisyOffer.value.subtitleStreamIndex == kSubtitleOffIndex);
    assert(noisyOffer.value.transcodingUrl.empty());
    assert(noisyOffer.value.supportsDirectPlay);

    const auto numericBooleanOffer = parsePlaybackInfoOffer(R"({
        "MediaSources": [{
            "Id": "numeric-boolean-source",
            "SupportsDirectPlay": true,
            "SupportsDirectStream": 1,
            "SupportsTranscoding": 1
        }]
    })",
                                                            -1, kSubtitleServerDefaultIndex);
    assert(numericBooleanOffer.ok);
    assert(numericBooleanOffer.value.supportsDirectPlay);
    assert(!numericBooleanOffer.value.supportsDirectStream);
    assert(!numericBooleanOffer.value.supportsTranscoding);

    const auto alternateVersionOffer = parsePlaybackInfoOffer(R"({
        "MediaSources": [
            {
                "Id": "offline-version",
                "Container": "mkv",
                "SupportsDirectPlay": false,
                "SupportsDirectStream": false,
                "SupportsTranscoding": false
            },
            {
                "Id": "playable-version",
                "Container": "mp4",
                "DefaultAudioStreamIndex": 2,
                "SupportsDirectPlay": true
            }
        ]
    })",
                                                              -1, kSubtitleServerDefaultIndex);
    assert(alternateVersionOffer.ok);
    assert(alternateVersionOffer.value.mediaSourceId == "playable-version");
    assert(alternateVersionOffer.value.container == "mp4");
    assert(alternateVersionOffer.value.audioStreamIndex == 2);
    assert(alternateVersionOffer.value.supportsDirectPlay);
    const auto selectedVersionOffer = parsePlaybackInfoOffer(R"({
        "MediaSources": [
            {"Id":"first","Container":"mkv","SupportsDirectPlay":true},
            {"Id":"known-good","Container":"mp4","SupportsDirectPlay":true}
        ]
    })",
                                                             -1, kSubtitleServerDefaultIndex, {}, "known-good");
    assert(selectedVersionOffer.ok);
    assert(selectedVersionOffer.value.mediaSourceId == "known-good");
    assert(selectedVersionOffer.value.container == "mp4");
    assert(selectedVersionOffer.value.alternativeMediaSourceId.empty());
    const std::string threeVersionResponse = R"({
        "MediaSources": [
            {"Id":"slow", "SupportsDirectPlay":true},
            {"Id":"cached", "SupportsDirectPlay":true},
            {"Id":"backup", "SupportsDirectPlay":true},
            {"Id":"unavailable", "SupportsDirectPlay":false}
        ]
    })";
    const auto firstChoice = parsePlaybackInfoOffer(threeVersionResponse, -1, kSubtitleOffIndex);
    const auto secondChoice = parsePlaybackInfoOffer(threeVersionResponse, -1, kSubtitleOffIndex, {}, "cached");
    const auto lastChoice = parsePlaybackInfoOffer(threeVersionResponse, -1, kSubtitleOffIndex, {}, "backup");
    assert(firstChoice.ok && firstChoice.value.mediaSourceId == "slow" &&
           firstChoice.value.alternativeMediaSourceId == "cached");
    assert(firstChoice.value.sourceCount == 4 && firstChoice.value.directPlaySourceCount == 3);
    assert(secondChoice.ok && secondChoice.value.mediaSourceId == "cached" &&
           secondChoice.value.alternativeMediaSourceId == "backup");
    assert(lastChoice.ok && lastChoice.value.mediaSourceId == "backup" &&
           lastChoice.value.alternativeMediaSourceId.empty());
    // The fallback file can tag Italian as the default track despite the
    // failed (English) source using the same stream index for English.
    // Keep the server-probed source order even when advertised seeder hints differ.
    const auto seededOffer = parsePlaybackInfoOffer(R"({"MediaSources":[
        {"Id":"4k-zero","SupportsDirectPlay":true,"Remux":{"ProviderInfo":{"seeders":0}}},
        {"Id":"hd-healthy","SupportsDirectPlay":true,"Remux":{"ProviderInfo":{"seeders":46}}},
        {"Id":"hd-backup","SupportsDirectPlay":true,"Remux":{"ProviderInfo":{"seeders":2}}}
    ]})",
                                                    -1, kSubtitleOffIndex);
    assert(seededOffer.ok && seededOffer.value.mediaSourceId == "4k-zero");
    assert(seededOffer.value.alternativeMediaSourceId == "hd-healthy");
    const auto mixedSources = parsePlaybackInfoOffer(R"({"MediaSources":[
        {"Id":"debrid-cached","SupportsDirectPlay":true,"Remux":{"ProviderInfo":{"service_cached":true}}},
        {"Id":"torrent-seeded","SupportsDirectPlay":true,"Remux":{"ProviderInfo":{"seeders":82}}}
    ]})",
                                                     -1, kSubtitleOffIndex);
    assert(mixedSources.ok && mixedSources.value.mediaSourceId == "debrid-cached");
    assert(mixedSources.value.alternativeMediaSourceId == "torrent-seeded");
    // A fallback must include transcode-only or direct-stream-only versions,
    // while skipping versions with no viable route or no transcode URL.
    const std::string routeFallbacks = R"({"MediaSources":[
        {"Id":"first","SupportsDirectPlay":true},
        {"Id":"unplayable"},
        {"Id":"missing-url","SupportsTranscoding":true},
        {"Id":"transcode-backup","SupportsTranscoding":true,"TranscodingUrl":"/Videos/item/master.m3u8"},
        {"Id":"direct-stream-backup","SupportsDirectStream":true,"TranscodingUrl":"/Videos/item/stream.m3u8"},
        {"Id":"last-direct","SupportsDirectPlay":true}
    ]})";
    const auto primary = parsePlaybackInfoOffer(routeFallbacks, -1, kSubtitleOffIndex);
    const auto transcodeBackup = parsePlaybackInfoOffer(routeFallbacks, -1, kSubtitleOffIndex, {}, "transcode-backup");
    const auto directStreamBackup =
        parsePlaybackInfoOffer(routeFallbacks, -1, kSubtitleOffIndex, {}, "direct-stream-backup");
    assert(primary.ok && primary.value.alternativeMediaSourceId == "transcode-backup");
    assert(transcodeBackup.ok && transcodeBackup.value.mediaSourceId == "transcode-backup" &&
           transcodeBackup.value.alternativeMediaSourceId == "direct-stream-backup");
    assert(directStreamBackup.ok && directStreamBackup.value.alternativeMediaSourceId == "last-direct");
    const std::string multilingual = R"({"MediaSources":[{
        "Id":"fallback-file","SupportsDirectPlay":true,
        "DefaultAudioStreamIndex":1,
        "MediaStreams":[
            {"Type":"Video","Index":0,"Codec":"h264"},
            {"Type":"Audio","Index":1,"Codec":"eac3","Language":"ita","IsDefault":true,"Channels":2},
            {"Type":"Audio","Index":2,"Codec":"eac3","Language":"eng","IsDefault":false,"Channels":6},
            {"Type":"Subtitle","Index":3,"Language":"eng"}
        ]}]})";
    const auto english = parsePlaybackInfoOffer(multilingual, 1, kSubtitleOffIndex, {}, {}, "eng");
    assert(english.ok);
    assert(english.value.audioStreamIndex == 2);
    assert(english.value.audioOrdinal == 1);
    assert(english.value.audioTracks.size() == 2);
    assert(english.value.audioTracks[0].language == "ita");
    assert(english.value.audioTracks[1].language == "eng");
    // Fallback sources can label English as "en" or "English".
    auto aliasVersion = nlohmann::json::parse(multilingual);
    aliasVersion["MediaSources"][0]["MediaStreams"][2]["Language"] = "en";
    const auto aliasEnglish = parsePlaybackInfoOffer(aliasVersion.dump(), 1, kSubtitleOffIndex, {}, {}, "eng");
    assert(aliasEnglish.ok && aliasEnglish.value.audioStreamIndex == 2);
    assert(aliasEnglish.value.audioOrdinal == 1);
    aliasVersion["MediaSources"][0]["MediaStreams"][2]["Language"] = "English";
    const auto namedEnglish = parsePlaybackInfoOffer(aliasVersion.dump(), 1, kSubtitleOffIndex, {}, {}, "en");
    assert(namedEnglish.ok && namedEnglish.value.audioStreamIndex == 2);
    assert(namedEnglish.value.audioOrdinal == 1);
    const auto italian = parsePlaybackInfoOffer(multilingual, -1, kSubtitleOffIndex, {}, {}, "ita");
    assert(italian.value.audioStreamIndex == 1);
    assert(italian.value.audioOrdinal == 0);
    const auto unconfigured = parsePlaybackInfoOffer(multilingual, -1, kSubtitleOffIndex);
    assert(unconfigured.value.audioStreamIndex == 1);
    assert(unconfigured.value.serverDefaultAudioStreamIndex == 1);

    // French "MULTi" release: the French dub is first and flagged as the
    // container default. Remux chose English from the show's original language,
    // and nobody picked a track, so the server's choice must win.
    const std::string multiRelease = R"({"MediaSources":[{
        "Id":"multi","SupportsDirectPlay":true,
        "DefaultAudioStreamIndex":2,
        "MediaStreams":[
            {"Type":"Video","Index":0,"Codec":"h264"},
            {"Type":"Audio","Index":1,"Codec":"ac3","Language":"fre","IsDefault":true,"Channels":2},
            {"Type":"Audio","Index":2,"Codec":"dts","Language":"eng","IsDefault":false,"Channels":6}
        ]}]})";
    const auto serverChoice = parsePlaybackInfoOffer(multiRelease, -1, kSubtitleOffIndex);
    assert(serverChoice.ok && serverChoice.value.audioStreamIndex == 2);
    assert(serverChoice.value.audioOrdinal == 1);
    // A language is carried only for an explicit choice, which still wins.
    const auto chosenFrench = parsePlaybackInfoOffer(multiRelease, 1, kSubtitleOffIndex, {}, {}, "fre");
    assert(chosenFrench.ok && chosenFrench.value.audioStreamIndex == 1);
    assert(chosenFrench.value.audioOrdinal == 0);
    const auto chosenIndex = parsePlaybackInfoOffer(multiRelease, 1, kSubtitleOffIndex);
    assert(chosenIndex.ok && chosenIndex.value.audioStreamIndex == 1);

    // No server default (unprobed or metadata-poor): prefer English over the
    // flagged French dub, accepting "en" / "English" aliases.
    auto noServerDefault = nlohmann::json::parse(multiRelease);
    noServerDefault["MediaSources"][0]["DefaultAudioStreamIndex"] = nullptr;
    const auto englishFallback = parsePlaybackInfoOffer(noServerDefault.dump(), -1, kSubtitleOffIndex);
    assert(englishFallback.ok && englishFallback.value.audioStreamIndex == 2);
    assert(englishFallback.value.audioOrdinal == 1);
    assert(englishFallback.value.serverDefaultAudioStreamIndex == -1);
    noServerDefault["MediaSources"][0]["MediaStreams"][2]["Language"] = "English";
    assert(parsePlaybackInfoOffer(noServerDefault.dump(), -1, kSubtitleOffIndex).value.audioStreamIndex == 2);
    // A server default that is not on this source is ignored.
    noServerDefault["MediaSources"][0]["DefaultAudioStreamIndex"] = 9;
    noServerDefault["MediaSources"][0]["MediaStreams"][2]["Language"] = "eng";
    assert(parsePlaybackInfoOffer(noServerDefault.dump(), -1, kSubtitleOffIndex).value.audioStreamIndex == 2);
    // An explicit language missing from this source falls back to English,
    // not to the flagged dub.
    noServerDefault["MediaSources"][0]["DefaultAudioStreamIndex"] = nullptr;
    const auto missingGerman = parsePlaybackInfoOffer(noServerDefault.dump(), 3, kSubtitleOffIndex, {}, {}, "deu");
    assert(missingGerman.ok && missingGerman.value.audioStreamIndex == 2);

    // Untagged tracks never count as English; the flagged track wins, then
    // the first track.
    const std::string untagged = R"({"MediaSources":[{
        "Id":"untagged","SupportsDirectPlay":true,
        "MediaStreams":[
            {"Type":"Audio","Index":1,"Codec":"ac3","Language":"und","Channels":2},
            {"Type":"Audio","Index":2,"Codec":"aac","IsDefault":true,"Channels":2},
            {"Type":"Audio","Index":3,"Codec":"aac","Language":"","Channels":2}
        ]}]})";
    const auto untaggedOffer = parsePlaybackInfoOffer(untagged, -1, kSubtitleOffIndex);
    assert(untaggedOffer.ok && untaggedOffer.value.audioStreamIndex == 2);
    auto unflagged = nlohmann::json::parse(untagged);
    unflagged["MediaSources"][0]["MediaStreams"][1]["IsDefault"] = false;
    const auto firstUntagged = parsePlaybackInfoOffer(unflagged.dump(), -1, kSubtitleOffIndex);
    assert(firstUntagged.ok && firstUntagged.value.audioStreamIndex == 1);
    assert(firstUntagged.value.audioOrdinal == 0);
    // An untagged "preferred" language from an untagged chosen track is not a match.
    const auto untaggedPreference = parsePlaybackInfoOffer(unflagged.dump(), -1, kSubtitleOffIndex, {}, {}, "und");
    assert(untaggedPreference.ok && untaggedPreference.value.audioStreamIndex == 1);
    // A non-English user language can replace the English fallback.
    const auto frenchViewer = parsePlaybackInfoOffer(noServerDefault.dump(), -1, kSubtitleOffIndex, {}, {}, {}, "fra");
    assert(frenchViewer.ok && frenchViewer.value.audioStreamIndex == 1);
    const auto absentVersionOffer = parsePlaybackInfoOffer(R"({
        "MediaSources": [
            {"Id":"first","SupportsDirectPlay":true},
            {"Id":"other","SupportsDirectPlay":true}
        ]
    })",
                                                           -1, kSubtitleServerDefaultIndex, {}, "not-present");
    assert(absentVersionOffer.ok);
    assert(absentVersionOffer.value.mediaSourceId == "first");
    assert(absentVersionOffer.value.alternativeMediaSourceId == "other");
    assert(alternateVersionOffer.value.alternativeMediaSourceId.empty());
    const auto incompatiblePreferred = parsePlaybackInfoOffer(R"({
        "MediaSources": [
            {"Id":"healthy","SupportsDirectPlay":true},
            {"Id":"preferred","SupportsDirectPlay":false,"SupportsDirectStream":false,"SupportsTranscoding":false}
        ]
    })",
                                                              -1, kSubtitleServerDefaultIndex, {}, "preferred");
    assert(incompatiblePreferred.ok);
    assert(incompatiblePreferred.value.mediaSourceId == "healthy");

    const auto preferDirectPlayOffer = parsePlaybackInfoOffer(R"({
        "MediaSources": [
            {
                "Id": "transcode-version",
                "Container": "mkv",
                "SupportsTranscoding": true,
                "TranscodingUrl": "/Videos/item/master.m3u8"
            },
            {
                "Id": "direct-version",
                "Container": "mp4",
                "SupportsDirectPlay": true
            }
        ]
    })",
                                                              -1, kSubtitleServerDefaultIndex);
    assert(preferDirectPlayOffer.ok);
    assert(preferDirectPlayOffer.value.mediaSourceId == "transcode-version");
    assert(!preferDirectPlayOffer.value.supportsDirectPlay);
    assert(!preferDirectPlayOffer.value.transcodingUrl.empty());

    const auto preferDirectStreamOffer = parsePlaybackInfoOffer(R"({
        "MediaSources": [
            {
                "Id": "transcode-version",
                "SupportsTranscoding": true,
                "TranscodingUrl": "/Videos/item/master.m3u8"
            },
            {
                "Id": "direct-stream-version",
                "SupportsDirectStream": true,
                "TranscodingUrl": "/Videos/item/directstream.m3u8?TranscodeReasons=ContainerNotSupported"
            }
        ]
    })",
                                                                -1, kSubtitleServerDefaultIndex);
    assert(preferDirectStreamOffer.ok);
    assert(preferDirectStreamOffer.value.mediaSourceId == "transcode-version");
    assert(!preferDirectStreamOffer.value.supportsDirectStream);
    assert(preferDirectStreamOffer.value.supportsTranscoding);

    PlaybackOverrides forceTranscodeOffer;
    forceTranscodeOffer.forceTranscode = true;
    const auto forcedTranscodeOffer = parsePlaybackInfoOffer(R"({
        "MediaSources": [
            {
                "Id": "direct-only-version",
                "Container": "mp4",
                "SupportsDirectPlay": true
            },
            {
                "Id": "transcode-version",
                "Container": "mkv",
                "SupportsTranscoding": true,
                "TranscodingUrl": "/Videos/item/transcode.m3u8?TranscodeReasons=VideoCodecNotSupported"
            }
        ]
    })",
                                                             -1, kSubtitleServerDefaultIndex, forceTranscodeOffer);
    assert(forcedTranscodeOffer.ok);
    assert(forcedTranscodeOffer.value.mediaSourceId == "transcode-version");
    assert(forcedTranscodeOffer.value.supportsTranscoding);
    assert(!forcedTranscodeOffer.value.transcodingUrl.empty());

    PlaybackOverrides forceServerStreamOffer;
    forceServerStreamOffer.forceServerStream = true;
    const auto forcedServerStream = parsePlaybackInfoOffer(R"({
        "MediaSources": [
            {
                "Id": "direct-only-version",
                "Container": "mp4",
                "SupportsDirectPlay": true
            },
            {
                "Id": "stream-version",
                "Container": "mkv",
                "SupportsDirectStream": true,
                "TranscodingUrl": "/Videos/item/directstream.m3u8?TranscodeReasons=ContainerNotSupported"
            }
        ]
    })",
                                                           -1, kSubtitleServerDefaultIndex, forceServerStreamOffer);
    assert(forcedServerStream.ok);
    assert(forcedServerStream.value.mediaSourceId == "stream-version");
    assert(forcedServerStream.value.supportsDirectStream);

    const auto missingDirectStreamUrl = parsePlaybackInfoOffer(R"({
        "MediaSources": [
            {
                "Id": "broken-stream-version",
                "SupportsDirectStream": true
            },
            {
                "Id": "working-transcode-version",
                "SupportsTranscoding": true,
                "TranscodingUrl": "/Videos/item/master.m3u8?TranscodeReasons=VideoCodecNotSupported"
            }
        ]
    })",
                                                               -1, kSubtitleServerDefaultIndex);
    assert(missingDirectStreamUrl.ok);
    assert(missingDirectStreamUrl.value.mediaSourceId == "working-transcode-version");
    assert(missingDirectStreamUrl.value.supportsTranscoding);

    const auto noSources = parsePlaybackInfoOffer(R"({"MediaSources":[]})", -1, kSubtitleServerDefaultIndex);
    assert(!noSources.ok);
    assert(noSources.error == "Jellyfin returned no playable media source");

    const auto remuxNoStreamsPlaceholder = parsePlaybackInfoOffer(R"({
        "MediaSources": [{
            "Id": "episode",
            "Name": "No streams found",
            "Path": "/videos/no-streams",
            "Container": "mp4",
            "SupportsDirectPlay": true,
            "SupportsDirectStream": true,
            "SupportsTranscoding": true
        }]
    })",
                                                                  -1, kSubtitleServerDefaultIndex);
    assert(!remuxNoStreamsPlaceholder.ok);
    assert(remuxNoStreamsPlaceholder.error == "No playable Remux source (720p minimum)");

    const auto placeholderBeforeRealSource = parsePlaybackInfoOffer(R"({
        "MediaSources": [
            {
                "Id": "episode",
                "Name": "No streams found",
                "Path": "/videos/no-streams",
                "Container": "mp4",
                "SupportsDirectPlay": true
            },
            {
                "Id": "real-source",
                "Name": "Torrentio",
                "Path": "/stream/real-source",
                "Container": "mkv",
                "SupportsDirectPlay": true
            }
        ]
    })",
                                                                    -1, kSubtitleServerDefaultIndex);
    assert(placeholderBeforeRealSource.ok);
    assert(placeholderBeforeRealSource.value.mediaSourceId == "real-source");
    assert(placeholderBeforeRealSource.value.directPlaySourceCount == 1);
    const auto noObjectSources =
        parsePlaybackInfoOffer(R"({"MediaSources":[null,"bad"]})", -1, kSubtitleServerDefaultIndex);
    assert(!noObjectSources.ok);
    assert(noObjectSources.error == "Jellyfin returned no playable media source");

    const auto malformed = parsePlaybackInfoOffer("not-json", -1, kSubtitleServerDefaultIndex);
    assert(!malformed.ok);
    return 0;
}
