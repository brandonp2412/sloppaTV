#pragma once

#include "jellyfin_types.hpp"
#include "home_resume_merge.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <functional>
#include <iterator>
#include <string_view>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include <vector>

// The server's Resume list can lag a successful playback stop. Keep locally
// resumable episodes/movies visible across home refreshes and restarts, without mixing profiles.
class HomeResumeOverlay {
public:
    using Clock = std::chrono::system_clock;

    // Keep unfinished rewatches available after an app restart, even when the
    // server still labels an episode Watched. Never store credentials here.
    void restore(const std::string& dataPath) {
        recent_.clear();
        if (dataPath.empty()) return;
        std::ifstream in(dataPath + "/recent-resume.json");
        if (!in) return;
        try {
            const auto data = nlohmann::json::parse(in);
            if (!data.is_array()) return;
            for (const auto& saved : data) {
                if (!saved.is_object() || recent_.size() >= 12) break;
                Entry entry;
                entry.server = saved.value("server", std::string{});
                entry.userId = saved.value("userId", std::string{});
                entry.item.id = saved.value("id", std::string{});
                entry.item.type = saved.value("type", std::string{});
                entry.item.name = saved.value("name", std::string{});
                entry.item.seriesId = saved.value("seriesId", std::string{});
                entry.item.seriesName = saved.value("seriesName", std::string{});
                entry.item.seasonName = saved.value("seasonName", std::string{});
                entry.item.parentIndexNumber = saved.value("parentIndexNumber", -1);
                entry.item.indexNumber = saved.value("indexNumber", -1);
                entry.item.seriesPrimaryImageTag = saved.value("seriesPrimaryImageTag", std::string{});
                entry.item.imageTag = saved.value("imageTag", std::string{});
                entry.item.thumbTag = saved.value("thumbTag", std::string{});
                entry.item.backdropTag = saved.value("backdropTag", std::string{});
                entry.item.backdropItemId = saved.value("backdropItemId", std::string{});
                entry.item.positionTicks = saved.value("positionTicks", int64_t{0});
                entry.item.runtimeTicks = saved.value("runtimeTicks", int64_t{0});
                entry.time = Clock::time_point{std::chrono::milliseconds(saved.value("savedAtMs", int64_t{0}))};
                if (entry.server.empty() || entry.userId.empty() || entry.item.id.empty() ||
                    (entry.item.type != "Episode" && entry.item.type != "Movie") || entry.item.positionTicks <= 0 ||
                    entry.time > Clock::now() || Clock::now() - entry.time > std::chrono::hours(24 * 30))
                    continue;
                recent_.push_back(std::move(entry));
            }
        } catch (const nlohmann::json::exception&) {
            recent_.clear();
        }
    }

    void persist(const std::string& dataPath) const {
        if (dataPath.empty()) return;
        nlohmann::json data = nlohmann::json::array();
        for (const auto& entry : recent_) {
            if (entry.time > Clock::now() || Clock::now() - entry.time > std::chrono::hours(24 * 30)) continue;
            data.push_back({
                {"server", entry.server},
                {"userId", entry.userId},
                {"id", entry.item.id},
                {"type", entry.item.type},
                {"name", entry.item.name},
                {"seriesId", entry.item.seriesId},
                {"seriesName", entry.item.seriesName},
                {"seasonName", entry.item.seasonName},
                {"parentIndexNumber", entry.item.parentIndexNumber},
                {"indexNumber", entry.item.indexNumber},
                {"seriesPrimaryImageTag", entry.item.seriesPrimaryImageTag},
                {"imageTag", entry.item.imageTag},
                {"thumbTag", entry.item.thumbTag},
                {"backdropTag", entry.item.backdropTag},
                {"backdropItemId", entry.item.backdropItemId},
                {"positionTicks", entry.item.positionTicks},
                {"runtimeTicks", entry.item.runtimeTicks},
                {"savedAtMs",
                 std::chrono::duration_cast<std::chrono::milliseconds>(entry.time.time_since_epoch()).count()},
            });
        }
        const std::string path = dataPath + "/recent-resume.json";
        const std::string tmp = path + ".tmp";
        {
            std::ofstream out(tmp, std::ios::trunc);
            if (!out) return;
            out << data.dump();
            out.flush();
            if (!out) return;
        }
        if (std::rename(tmp.c_str(), path.c_str()) != 0) std::remove(tmp.c_str());
    }

    // Manual watched/unwatched clears resume state. Mask stale in-flight loads.
    void forget(const JellyfinSession& session, std::string_view itemId, Clock::time_point now = Clock::now()) {
        if (!session.valid() || itemId.empty()) return;
        std::erase_if(recent_, [&](const Entry& entry) {
            return entry.server == session.server && entry.userId == session.userId && entry.item.id == itemId;
        });
        std::erase_if(dismissed_, [&](const Dismissal& entry) {
            return entry.server == session.server && entry.userId == session.userId && entry.itemId == itemId;
        });
        dismissed_.push_back({session.server, session.userId, std::string(itemId), now});
        if (dismissed_.size() > 24) dismissed_.erase(dismissed_.begin());
    }

    void remember(const JellyfinSession& session, JellyfinItem item, int64_t positionTicks, bool completed,
                  Clock::time_point now = Clock::now()) {
        // Mask a stale server Resume response after a completed stop. Simply
        // removing the local overlay is insufficient: an in-flight home load
        // can still return the old unfinished position.
        if (completed) {
            forget(session, item.id, now);
            return;
        }
        std::erase_if(recent_, [&](const Entry& entry) {
            return entry.server == session.server && entry.userId == session.userId && entry.item.id == item.id;
        });
        std::erase_if(dismissed_, [&](const Dismissal& entry) {
            return entry.server == session.server && entry.userId == session.userId && entry.itemId == item.id;
        });
        // An item may be marked Watched from an earlier viewing. A new partial
        // rewatch still belongs in Continue Watching until it is finished.
        if (!session.valid() || item.id.empty() || (item.type != "Episode" && item.type != "Movie") || completed ||
            positionTicks <= 0 || (item.runtimeTicks > 0 && positionTicks >= item.runtimeTicks))
            return;
        item.positionTicks = positionTicks;
        recent_.insert(recent_.begin(), {session.server, session.userId, std::move(item), now});
        if (recent_.size() > 12) recent_.resize(12);
    }

    void apply(const JellyfinSession& session, JellyfinHomeData& home, Clock::time_point now = Clock::now(),
               const std::function<bool(const JellyfinItem&)>& isHidden = {}) const {
        auto resume = std::find_if(home.rows.begin(), home.rows.end(),
                                   [](const JellyfinHomeRow& row) { return row.title == "Continue Watching"; });
        if (resume != home.rows.end()) {
            std::erase_if(resume->items, [&](const JellyfinItem& item) {
                return (isHidden && isHidden(item)) ||
                       std::any_of(dismissed_.begin(), dismissed_.end(), [&](const Dismissal& entry) {
                           return entry.server == session.server && entry.userId == session.userId &&
                                  entry.itemId == item.id && now >= entry.time &&
                                  now - entry.time < std::chrono::minutes(2);
                       });
            });
        }
        for (auto entry = recent_.rbegin(); entry != recent_.rend(); ++entry) {
            if (entry->server != session.server || entry->userId != session.userId ||
                now - entry->time > std::chrono::hours(24 * 30) || now < entry->time ||
                (isHidden && isHidden(entry->item)))
                continue;
            if (resume == home.rows.end()) {
                home.rows.push_back({"Continue Watching", {}});
                resume = std::prev(home.rows.end());
            }
            const auto existing = std::find_if(resume->items.begin(), resume->items.end(),
                                               [&](const JellyfinItem& item) { return item.id == entry->item.id; });
            // Keep the most advanced position when a stale server response races
            // the local stop snapshot, and promote the just-played item to the front.
            JellyfinItem current = entry->item;
            if (existing != resume->items.end()) {
                if (existing->positionTicks > current.positionTicks) current = *existing;
                resume->items.erase(existing);
            }
            // Use the local stop time so an intentional new rewatch survives,
            // while an old persisted snapshot cannot resurrect a superseded episode.
            const auto savedTime = Clock::to_time_t(entry->time);
            std::tm utc{};
            gmtime_r(&savedTime, &utc);
            char date[32]{};
            std::strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%SZ", &utc);
            current.lastPlayedDate = date;
            resume->items.insert(resume->items.begin(), std::move(current));
        }
        if (resume != home.rows.end()) mergeHomeResumeCandidates(resume->items, home.recentPlayback);
        bool emptiedNextUp = false;
        const auto current = std::find_if(home.rows.begin(), home.rows.end(),
                                          [](const JellyfinHomeRow& row) { return row.title == "Continue Watching"; });
        if (current != home.rows.end()) {
            for (auto& row : home.rows) {
                if (row.title != "Next Up") continue;
                const size_t oldSize = row.items.size();
                std::erase_if(row.items, [&](const JellyfinItem& item) {
                    return std::any_of(current->items.begin(), current->items.end(), [&](const JellyfinItem& resumed) {
                        if (!item.id.empty() && item.id == resumed.id) return true;
                        if (item.type != "Episode" || resumed.type != "Episode") return false;
                        const bool sameSeries = (!item.seriesId.empty() && item.seriesId == resumed.seriesId) ||
                                                (!item.seriesName.empty() && item.seriesName == resumed.seriesName);
                        if (!sameSeries) return false;
                        // An old partial rewatch (e.g. Friends S4E9) must not hide
                        // the next unwatched episode (S4E19).
                        if (item.parentIndexNumber >= 0 && resumed.parentIndexNumber >= 0 && item.indexNumber >= 0 &&
                            resumed.indexNumber >= 0) {
                            if (item.parentIndexNumber < resumed.parentIndexNumber ||
                                (item.parentIndexNumber == resumed.parentIndexNumber &&
                                 item.indexNumber < resumed.indexNumber))
                                return false;
                            if (item.parentIndexNumber == resumed.parentIndexNumber &&
                                resumed.indexNumber + 1 < item.indexNumber)
                                return false;
                            if (resumed.parentIndexNumber + 1 < item.parentIndexNumber) return false;
                        }
                        return true;
                    });
                });
                emptiedNextUp |= oldSize > 0 && row.items.empty();
            }
        }
        std::erase_if(home.rows, [emptiedNextUp](const JellyfinHomeRow& row) {
            return (row.title == "Continue Watching" || (emptiedNextUp && row.title == "Next Up")) && row.items.empty();
        });
        // Prioritize active viewing over browsing and hypothetical next episodes.
        std::stable_sort(home.rows.begin(), home.rows.end(), [](const JellyfinHomeRow& a, const JellyfinHomeRow& b) {
            const auto rank = [](const std::string& title) {
                if (title == "Continue Watching") return 0;
                if (title == "Next Up") return 1;
                if (title == "My Media") return 2;
                return 3;
            };
            return rank(a.title) < rank(b.title);
        });
    }

private:
    struct Entry {
        std::string server;
        std::string userId;
        JellyfinItem item;
        Clock::time_point time;
    };

    struct Dismissal {
        std::string server;
        std::string userId;
        std::string itemId;
        Clock::time_point time;
    };

    std::vector<Entry> recent_;
    std::vector<Dismissal> dismissed_;
};
