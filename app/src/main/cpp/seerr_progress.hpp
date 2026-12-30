#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

inline int seerrProgressPercent(double size, double sizeLeft) {
    if (!(size > 0.0) || !std::isfinite(size) || !std::isfinite(sizeLeft)) return -1;
    const double completed = std::clamp((size - sizeLeft) / size, 0.0, 1.0);
    return static_cast<int>(std::lround(completed * 100.0));
}

inline bool seerrParseNonNegativeInt(std::string_view text, int& result) {
    if (text.empty()) return false;
    int value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < 0) return false;
    result = value;
    return true;
}

inline std::string seerrCompactTimeLeft(std::string value) {
    if (value.empty()) return {};
    int days = 0;
    const auto firstColon = value.find(':');
    const auto dayDot = value.find('.');
    if (dayDot != std::string::npos && firstColon != std::string::npos && dayDot < firstColon) {
        if (!seerrParseNonNegativeInt(std::string_view(value).substr(0, dayDot), days)) return {};
        value.erase(0, dayDot + 1);
    }

    std::vector<int> parts;
    std::stringstream stream(value);
    std::string token;
    while (std::getline(stream, token, ':')) {
        const auto fraction = token.find('.');
        if (fraction != std::string::npos) token.resize(fraction);
        int part = 0;
        if (!seerrParseNonNegativeInt(token, part)) return {};
        parts.push_back(part);
    }
    if (parts.size() != 3) return {};
    const int64_t totalSeconds = static_cast<int64_t>(days) * 86400 + static_cast<int64_t>(parts[0]) * 3600 +
                                 static_cast<int64_t>(parts[1]) * 60 + parts[2];
    if (totalSeconds <= 0) return {};
    if (totalSeconds >= 86400) {
        const int64_t d = totalSeconds / 86400;
        const int64_t h = (totalSeconds % 86400) / 3600;
        return h > 0 ? std::to_string(d) + "d " + std::to_string(h) + "h" : std::to_string(d) + "d";
    }
    if (totalSeconds >= 3600) {
        const int64_t h = totalSeconds / 3600;
        const int64_t m = (totalSeconds % 3600) / 60;
        return m > 0 ? std::to_string(h) + "h " + std::to_string(m) + "m" : std::to_string(h) + "h";
    }
    if (totalSeconds >= 60) return std::to_string(totalSeconds / 60) + "m";
    return "<1m";
}

inline std::string seerrProgressLabel(const std::string& mediaType, int seasonNumber, int episodeNumber, int percent) {
    if (percent < 0) return {};
    const bool complete = percent >= 100;
    if (mediaType == "movie") return complete ? "Downloaded" : "Downloading";
    if (seasonNumber >= 0 && episodeNumber >= 0) {
        return "S" + std::to_string(seasonNumber) + "E" + std::to_string(episodeNumber) +
               (complete ? " downloaded" : " downloading");
    }
    return complete ? "Season pack downloaded" : "Season pack downloading";
}

// The chip beside a download: when it becomes watchable, not how long the
// download client thinks is left.
inline std::string seerrProgressEta(int percent, const std::string& timeLeft) {
    if (percent < 0) return {};
    if (percent >= 100) return "Importing";
    const std::string remaining = seerrCompactTimeLeft(timeLeft);
    return remaining.empty() ? std::string{} : "Ready in " + remaining;
}

// One line for places without a chip, such as search cards: what will be
// watchable first and when, for example "S1E1 ready in 11m (63%)".
inline std::string seerrProgressStatus(const std::string& mediaType, int seasonNumber, int episodeNumber, int percent,
                                       const std::string& timeLeft) {
    if (percent < 0) return {};
    std::string subject;
    if (mediaType != "movie") {
        subject = seasonNumber >= 0 && episodeNumber >= 0
                      ? "S" + std::to_string(seasonNumber) + "E" + std::to_string(episodeNumber)
                      : std::string("Season pack");
    }
    if (percent >= 100) return subject.empty() ? "Downloaded, ready soon" : subject + " downloaded, ready soon";
    const std::string remaining = seerrCompactTimeLeft(timeLeft);
    const std::string percentText = std::to_string(percent) + "%";
    if (remaining.empty()) {
        return (subject.empty() ? std::string("Downloading") : subject + " downloading") + " " + percentText;
    }
    return (subject.empty() ? std::string("Ready") : subject + " ready") + " in " + remaining + " (" + percentText +
           ")";
}
