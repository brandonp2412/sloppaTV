#pragma once

#include "app_screen.hpp"
#include "app_settings.hpp"
#include "content_mutation_flow.hpp"
#include "details_flow.hpp"
#include "navigation_stack.hpp"
#include "screen_navigation_key.hpp"
#include "seerr_completion_flow.hpp"
#include "seerr_domain.hpp"
#include "seerr_drive_navigation_controller.hpp"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

template <typename T>
inline constexpr bool isSeerrAppCompletionV = std::is_same_v<std::remove_cvref_t<T>, SeerrDeleteCompletion> ||
                                              std::is_same_v<std::remove_cvref_t<T>, SeerrRequestCompletion> ||
                                              std::is_same_v<std::remove_cvref_t<T>, SeerrSeasonsCompletion> ||
                                              std::is_same_v<std::remove_cvref_t<T>, SeerrStorageRefreshCompletion> ||
                                              std::is_same_v<std::remove_cvref_t<T>, SeerrPendingRefreshCompletion> ||
                                              std::is_same_v<std::remove_cvref_t<T>, SeerrConnectCompletion>;

template <typename AsyncExecutor, typename ConnectionCoordinator, typename RequestCoordinator,
          typename RefreshCoordinator, typename CompletionFlow>
class SeerrAppCoordinator {
public:
    SeerrAppCoordinator(SeerrDomainState& domain, ContentMutationFlow& mutations, DetailsFlow& details,
                        AppSettings& settings, JellyfinSession& session, bool& loading,
                        NavigationStack<Screen>& navigation, Screen& screen, AsyncExecutor& async,
                        ConnectionCoordinator& connection, RequestCoordinator& request, RefreshCoordinator& refresh,
                        CompletionFlow& completions)
        : domain_(domain), mutations_(mutations), details_(details), settings_(settings), session_(session),
          loading_(loading), navigation_(navigation), screen_(screen), async_(async), connection_(connection),
          request_(request), refresh_(refresh), completions_(completions) {}

    void resetForSessionChange() {
        domain_.requests().resetPending();
        domain_.resetSearch();
        domain_.connection().failConnect();
        domain_.seasonPicker.cancel();
        settings_.seerrSessionCookie.clear();
        domain_.resetStorageForSessionClear();
    }

    // Other saved profiles that may authorize Seerr when the active server cannot.
    void setFallbackAuthorizers(std::function<std::vector<JellyfinSession>()> provider) {
        fallbackAuthorizers_ = std::move(provider);
    }

    void invalidateStorage() { domain_.invalidateStorageTargets(); }

    [[nodiscard]] SeerrEndpoint endpoint() const {
        return SeerrEndpoint{
            .server = settings_.seerrServer,
            .auth = {.sessionCookie = settings_.seerrSessionCookie, .apiKey = settings_.seerrApiKey},
        };
    }

    [[nodiscard]] SeerrAuth auth() const { return endpoint().auth; }

    [[nodiscard]] SeerrCompletionHostEffects connect(bool announce = true) {
        SeerrCompletionHostEffects effects;
        auto plan = connection_.prepare(settings_.seerrServer, session_,
                                        fallbackAuthorizers_ ? fallbackAuthorizers_() : std::vector<JellyfinSession>{});
        switch (plan.action) {
        case SeerrDomainState::ConnectAction::AlreadyConnecting:
            return effects;
        case SeerrDomainState::ConnectAction::MissingServer:
            if (announce) {
                effects.notice = "SET THE SEERR SERVER FIRST";
                effects.noticeSeconds = 4;
            }
            return effects;
        case SeerrDomainState::ConnectAction::MissingJellyfin:
            if (announce) {
                effects.notice = "JELLYFIN LOGIN REQUIRED";
                effects.noticeSeconds = 4;
            }
            return effects;
        case SeerrDomainState::ConnectAction::Submit:
            break;
        }
        if (announce) effects.clearError = true;
        if (!connection_.submit(std::move(plan), announce) && announce) {
            effects.notice = "COULD NOT START SEERR CONNECTION";
            effects.noticeSeconds = 4;
        }
        return effects;
    }

    void refreshStorage(bool force = false) {
        refresh_.refreshStorage(endpoint(), force, std::chrono::steady_clock::now());
    }

    [[nodiscard]] SeerrCompletionHostEffects refreshPending() {
        SeerrCompletionHostEffects effects;
        if (refresh_.refreshPending(endpoint()) == SeerrDomainState::RefreshStartAction::Reset) effects.syncHome = true;
        return effects;
    }

    [[nodiscard]] SeerrCompletionHostEffects openDrivePicker(const SeerrMediaItem& item) {
        SeerrCompletionHostEffects effects;
        const auto status = domain_.prepareStoragePicker(item);
        if (status == SeerrStorageState::PickerStatus::Loading) {
            return effects;
        }
        if (status == SeerrStorageState::PickerStatus::Unavailable) {
            effects.notice = domain_.storageError().empty() ? "NO SEERR STORAGE TARGETS ARE AVAILABLE"
                                                            : "SEERR STORAGE: " + domain_.storageError();
            effects.noticeSeconds = 5;
            return effects;
        }
        effects.openDrivePicker = item;
        return effects;
    }

    [[nodiscard]] SeerrCompletionHostEffects handleDrivePicker(ScreenNavigationKey key) {
        SeerrDriveNavigationAction navigation = SeerrDriveNavigationController::handle(domain_.storage(), key);
        if (navigation.type == SeerrDriveNavigationActionType::Back) {
            screen_ = navigation_.popOr(Screen::Search);
            return {};
        }
        if (navigation.type != SeerrDriveNavigationActionType::Selected || !navigation.selection) return {};

        auto selected = std::move(*navigation.selection);
        screen_ = navigation_.popOr(Screen::Search);
        SeerrCompletionHostEffects effects = requestMedia(selected.item, &selected.target, true);
        effects.log = SeerrCompletionLog{
            SeerrCompletionLogLevel::Info,
            "Seerr storage selected media=" + selected.item.mediaType +
                " server=" + std::to_string(selected.target.serverId) + " path=" + selected.target.path,
        };
        return effects;
    }

    // Request a library or Remux title in Seerr without going through search.
    // Returns nullopt when the title cannot be requested directly (no TMDB id,
    // or an episode); the caller then falls back to a Seerr search.
    [[nodiscard]] std::optional<SeerrCompletionHostEffects> requestLibraryItem(const JellyfinItem& item) {
        const auto media = seerrRequestMediaFromLibraryItem(item, domain_.pendingRequests());
        if (!media) return std::nullopt;
        return requestMedia(*media);
    }

    [[nodiscard]] SeerrCompletionHostEffects requestMedia(const SeerrMediaItem& item,
                                                          const SeerrStorageTarget* selectedTarget = nullptr,
                                                          bool skipDrivePrompt = false) {
        SeerrCompletionHostEffects effects;
        if (mutations_.loading()) return effects;
        auto plan = request_.prepare(item, endpoint(), settings_.seerrSelectDrive, skipDrivePrompt, selectedTarget);
        switch (plan.action) {
        case SeerrDomainState::RequestAction::Invalid:
            return effects;
        case SeerrDomainState::RequestAction::AlreadyRequested:
            effects.notice = item.status.empty() ? "ALREADY REQUESTED IN SEERR" : item.status;
            effects.noticeSeconds = 5;
            return effects;
        case SeerrDomainState::RequestAction::NotConfigured:
            effects.notice = "CONNECT SEERR IN SETTINGS FIRST";
            effects.noticeSeconds = 5;
            return effects;
        case SeerrDomainState::RequestAction::DeferredForConnection:
            return effects;
        case SeerrDomainState::RequestAction::ChooseStorage:
            refreshStorage(plan.refreshStorage);
            return openDrivePicker(item);
        case SeerrDomainState::RequestAction::Submit:
            break;
        }
        if (item.television() && item.selectedSeasons.empty()) {
            auto& picker = domain_.seasonPicker;
            picker.open(item, plan.target);
            navigation_.push(Screen::SeerrSeasonPicker);
            screen_ = Screen::SeerrSeasonPicker;
            loadSeasons();
            effects.clearError = true;
            return effects;
        }
        mutations_.begin();
        effects.clearError = true;
        if (!request_.submit(std::move(plan))) {
            mutations_.finish();
            effects.notice.reset();
            effects.clearNotice = true;
            effects.error = "COULD NOT START SEERR REQUEST";
        }
        return effects;
    }

    void loadSeasons() {
        auto& picker = domain_.seasonPicker;
        if (!async_.loadSeasons(endpoint(), picker.item.tmdbId, picker.target && picker.target->is4k,
                                picker.generation))
            picker.complete(picker.generation, {}, "Could not load seasons. Press OK to retry.");
    }

    [[nodiscard]] SeerrCompletionHostEffects handleSeasonPicker(ScreenNavigationKey key) {
        auto& picker = domain_.seasonPicker;
        if (key == ScreenNavigationKey::Back) {
            picker.cancel();
            screen_ = navigation_.popOr(Screen::Search);
            return {};
        }
        const bool activate = key == ScreenNavigationKey::Activate || key == ScreenNavigationKey::Submit;
        if (picker.submitting) return {};
        if (activate && !picker.loading && !picker.error.empty()) {
            picker.open(picker.item, picker.target);
            loadSeasons();
            return {};
        }
        if (activate && !picker.loading && picker.selection == 0 && !picker.selected().empty()) {
            auto item = picker.item;
            item.selectedSeasons = picker.selected();
            const auto target = picker.target;
            auto effects = requestMedia(item, target ? &*target : nullptr, true);
            picker.submitting = mutations_.loading();
            return effects;
        }
        picker.navigate(key);
        return {};
    }

    [[nodiscard]] SeerrCompletionHostEffects complete(SeerrSeasonsCompletion& completion) {
        auto& picker = domain_.seasonPicker;
        if (screen_ != Screen::SeerrSeasonPicker || completion.generation != picker.generation) return {};
        if (!completion.endpoint.matches(endpoint().server, endpoint().auth)) {
            picker.complete(completion.generation, {}, "Seerr connection changed. Press OK to retry.");
            return {};
        }
        picker.complete(completion.generation, std::move(completion.result.value),
                        completion.result.ok ? std::string{}
                                             : (completion.result.error.empty() ? "Seerr did not return seasons."
                                                                                : completion.result.error));
        return {};
    }

    [[nodiscard]] SeerrCompletionHostEffects deleteCurrentRequest() {
        SeerrCompletionHostEffects effects;
        const auto pendingDelete = seerrDeleteRequestFromJellyfinItem(details_.item());
        if (loading_ || mutations_.loading() || !pendingDelete) {
            if (isSeerrItem(details_.item()) && details_.item().externalRequestId <= 0) {
                effects.error = "SEERR REQUEST ID IS NOT AVAILABLE YET";
                details_.state().setDeleteConfirmation(false);
            }
            return effects;
        }
        if (!endpoint().configured()) {
            effects.error = "SEERR IS NOT CONNECTED";
            details_.state().setDeleteConfirmation(false);
            return effects;
        }
        mutations_.begin();
        effects.clearError = true;
        if (!async_.deleteRequest(endpoint(), *pendingDelete)) {
            mutations_.finish();
            details_.state().setDeleteConfirmation(false);
            effects.error = "COULD NOT START SEERR DELETE";
        }
        return effects;
    }

    [[nodiscard]] SeerrCompletionHostEffects complete(const SeerrDeleteCompletion& completion) {
        return completions_.complete(completion, endpoint(), screen_ == Screen::ItemMenu);
    }

    [[nodiscard]] SeerrCompletionHostEffects complete(const SeerrRequestCompletion& completion) {
        auto effects = completions_.complete(completion, endpoint(), std::chrono::steady_clock::now());
        auto& picker = domain_.seasonPicker;
        if (screen_ == Screen::SeerrSeasonPicker && picker.submitting &&
            picker.item.id == completion.requestedItem.id) {
            picker.submitting = false;
            if (completion.result.ok && completion.endpoint.matches(endpoint().server, endpoint().auth)) {
                picker.cancel();
                screen_ = navigation_.popOr(Screen::Search);
            }
        }
        return effects;
    }

    [[nodiscard]] SeerrCompletionHostEffects complete(SeerrStorageRefreshCompletion& completion) {
        return completions_.complete(completion, endpoint(), settings_.seerrSelectDrive,
                                     std::chrono::steady_clock::now());
    }

    [[nodiscard]] SeerrCompletionHostEffects complete(SeerrPendingRefreshCompletion& completion) {
        return completions_.complete(completion, endpoint(), screen_ == Screen::ItemMenu,
                                     std::chrono::steady_clock::now());
    }

    [[nodiscard]] SeerrCompletionHostEffects complete(SeerrConnectCompletion& completion) {
        return completions_.complete(completion);
    }

private:
    SeerrDomainState& domain_;
    ContentMutationFlow& mutations_;
    DetailsFlow& details_;
    AppSettings& settings_;
    JellyfinSession& session_;
    std::function<std::vector<JellyfinSession>()> fallbackAuthorizers_;
    bool& loading_;
    NavigationStack<Screen>& navigation_;
    Screen& screen_;
    AsyncExecutor& async_;
    ConnectionCoordinator& connection_;
    RequestCoordinator& request_;
    RefreshCoordinator& refresh_;
    CompletionFlow& completions_;
};
