#pragma once

#include "unicode_text.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <utility>

enum class LoginScreenInput {
    None,
    Back,
    Up,
    Down,
    Left,
    Right,
    Activate,
};

enum class LoginScreenCommandType {
    None,
    FinishActivity,
    CancelQuickConnect,
    MoveKeyboard,
    ActivateKeyboard,
    EditField,
    Login,
    QuickConnect,
    Discover,
    OpenProfiles,
};

struct LoginScreenCommand {
    LoginScreenCommandType type = LoginScreenCommandType::None;
    int fieldIndex = -1;
    int keyboardX = 0;
    int keyboardY = 0;
};

enum class LoginFormInput {
    None,
    Up,
    Down,
    Left,
    Right,
    Activate,
};

enum class LoginFormCommandType {
    None,
    EditField,
    Login,
    QuickConnect,
    Discover,
    OpenProfiles,
};

struct LoginFormCommand {
    LoginFormCommandType type = LoginFormCommandType::None;
    int fieldIndex = -1;
};

enum class ProfilesScreenInput {
    None,
    Back,
    Up,
    Down,
    Left,
    Right,
    Activate,
};

enum class ProfilesScreenCommandType {
    None,
    Back,
    AddAccount,
    SwitchSession,
    EditServer,
    ForgetSession,
};

struct ProfilesScreenCommand {
    ProfilesScreenCommandType type = ProfilesScreenCommandType::None;
    int sessionIndex = -1;
};

class AccountScreenState {
public:
    static constexpr int kServerField = 0;
    static constexpr int kUsernameField = 1;
    static constexpr int kPasswordField = 2;
    static constexpr int kLoginAction = 3;
    static constexpr int kQuickConnectAction = 4;
    static constexpr int kDiscoverAction = 5;
    static constexpr int kSavedUsersAction = 6;

    static constexpr int kUseProfileAction = 0;
    static constexpr int kAddressProfileAction = 1;
    static constexpr int kForgetProfileAction = 2;

    [[nodiscard]] const std::array<std::string, 3>& fields() const { return fields_; }

    [[nodiscard]] const std::string& field(int index) const { return fields_[static_cast<size_t>(index)]; }

    void setField(int index, std::string value) {
        if (index < 0 || index >= static_cast<int>(fields_.size())) return;
        fields_[static_cast<size_t>(index)] = std::move(value);
    }

    void appendToFocusedField(char value) {
        if (loginFocus_ >= 0 && loginFocus_ < static_cast<int>(fields_.size())) {
            fields_[static_cast<size_t>(loginFocus_)].push_back(value);
        }
    }

    bool backspaceFocusedField() {
        if (loginFocus_ < 0 || loginFocus_ >= static_cast<int>(fields_.size())) return false;
        auto& value = fields_[static_cast<size_t>(loginFocus_)];
        return eraseLastUtf8CodePoint(value);
    }

    [[nodiscard]] int loginFocus() const { return loginFocus_; }

    void setLoginFocus(int focus) { loginFocus_ = std::clamp(focus, kServerField, kSavedUsersAction); }

    [[nodiscard]] LoginScreenCommand handleLoginInput(LoginScreenInput input, bool hasSavedUsers) {
        if (quickConnectActive_) {
            if (input == LoginScreenInput::Back) {
                endQuickConnect(true);
                return {.type = LoginScreenCommandType::CancelQuickConnect};
            }
            return {};
        }

        if (input == LoginScreenInput::Back) {
            if (keyboardActive_) {
                keyboardActive_ = false;
                return {};
            }
            return {.type = LoginScreenCommandType::FinishActivity};
        }

        if (keyboardActive_) {
            if (input == LoginScreenInput::Left) return {.type = LoginScreenCommandType::MoveKeyboard, .keyboardX = -1};
            if (input == LoginScreenInput::Right) return {.type = LoginScreenCommandType::MoveKeyboard, .keyboardX = 1};
            if (input == LoginScreenInput::Up) return {.type = LoginScreenCommandType::MoveKeyboard, .keyboardY = -1};
            if (input == LoginScreenInput::Down) return {.type = LoginScreenCommandType::MoveKeyboard, .keyboardY = 1};
            if (input == LoginScreenInput::Activate) return {.type = LoginScreenCommandType::ActivateKeyboard};
            return {};
        }

        LoginFormInput formInput = LoginFormInput::None;
        if (input == LoginScreenInput::Up)
            formInput = LoginFormInput::Up;
        else if (input == LoginScreenInput::Down)
            formInput = LoginFormInput::Down;
        else if (input == LoginScreenInput::Left)
            formInput = LoginFormInput::Left;
        else if (input == LoginScreenInput::Right)
            formInput = LoginFormInput::Right;
        else if (input == LoginScreenInput::Activate)
            formInput = LoginFormInput::Activate;

        const LoginFormCommand command = handleLoginFormInput(formInput, hasSavedUsers);
        switch (command.type) {
        case LoginFormCommandType::EditField:
            return {.type = LoginScreenCommandType::EditField, .fieldIndex = command.fieldIndex};
        case LoginFormCommandType::Login:
            return {.type = LoginScreenCommandType::Login};
        case LoginFormCommandType::QuickConnect:
            return {.type = LoginScreenCommandType::QuickConnect};
        case LoginFormCommandType::Discover:
            return {.type = LoginScreenCommandType::Discover};
        case LoginFormCommandType::OpenProfiles:
            return {.type = LoginScreenCommandType::OpenProfiles};
        case LoginFormCommandType::None:
            return {};
        }
        return {};
    }

    [[nodiscard]] LoginFormCommand handleLoginFormInput(LoginFormInput input, bool hasSavedUsers) {
        if (input == LoginFormInput::Up) {
            moveLoginVertical(-1);
            return {};
        }
        if (input == LoginFormInput::Down) {
            moveLoginVertical(1);
            return {};
        }
        if (input == LoginFormInput::Left) {
            moveLoginAction(-1, hasSavedUsers);
            return {};
        }
        if (input == LoginFormInput::Right) {
            moveLoginAction(1, hasSavedUsers);
            return {};
        }
        if (input != LoginFormInput::Activate) return {};

        if (loginFocus_ < kLoginAction) {
            return {
                .type = LoginFormCommandType::EditField,
                .fieldIndex = loginFocus_,
            };
        }
        if (loginFocus_ == kLoginAction) return {.type = LoginFormCommandType::Login};
        if (loginFocus_ == kQuickConnectAction) return {.type = LoginFormCommandType::QuickConnect};
        if (loginFocus_ == kDiscoverAction) return {.type = LoginFormCommandType::Discover};
        return {.type = LoginFormCommandType::OpenProfiles};
    }

    void moveLoginVertical(int direction) {
        if (direction < 0)
            loginFocus_ = loginFocus_ >= kLoginAction ? kPasswordField : std::max(kServerField, loginFocus_ - 1);
        else if (direction > 0) {
            if (loginFocus_ < kPasswordField)
                ++loginFocus_;
            else if (loginFocus_ == kPasswordField)
                loginFocus_ = kLoginAction;
        }
    }

    void moveLoginAction(int direction, bool hasSavedUsers) {
        if (loginFocus_ < kLoginAction || direction == 0) return;
        const int maximum = hasSavedUsers ? kSavedUsersAction : kDiscoverAction;
        if (direction < 0)
            loginFocus_ = loginFocus_ <= kLoginAction ? maximum : loginFocus_ - 1;
        else
            loginFocus_ = loginFocus_ >= maximum ? kLoginAction : loginFocus_ + 1;
    }

    void finishTextField(int field, std::string value) {
        setField(field, std::move(value));
        loginFocus_ = std::min(kLoginAction, field + 1);
    }

    [[nodiscard]] bool keyboardActive() const { return keyboardActive_; }

    void setKeyboardActive(bool active) { keyboardActive_ = active; }

    [[nodiscard]] bool quickConnectActive() const { return quickConnectActive_; }

    [[nodiscard]] const std::string& quickConnectCode() const { return quickConnectCode_; }

    void beginQuickConnect(std::string code = "------") {
        quickConnectActive_ = true;
        quickConnectCode_ = std::move(code);
    }

    void setQuickConnectCode(std::string code) { quickConnectCode_ = std::move(code); }

    void endQuickConnect(bool focusAction = false) {
        quickConnectActive_ = false;
        quickConnectCode_.clear();
        if (focusAction) loginFocus_ = kQuickConnectAction;
    }

    [[nodiscard]] const std::string& discoveryStatus() const { return discoveryStatus_; }

    void setDiscoveryStatus(std::string status) { discoveryStatus_ = std::move(status); }

    void clearDiscoveryStatus() { discoveryStatus_.clear(); }

    void clearSessionUi() {
        fields_[kUsernameField].clear();
        fields_[kPasswordField].clear();
        keyboardActive_ = false;
        endQuickConnect();
        discoveryStatus_.clear();
    }

    void beginAddAccount(const std::string& existingServer) {
        clearSessionUi();
        if (!existingServer.empty()) fields_[kServerField] = existingServer;
        loginFocus_ = kServerField;
    }

    void setAuthenticatedAccount(const std::string& server, const std::string& username) {
        fields_[kServerField] = server;
        fields_[kUsernameField] = username;
        fields_[kPasswordField].clear();
        keyboardActive_ = false;
        endQuickConnect();
    }

    void beginProfiles(int savedCount) {
        profileSelection_ = std::clamp(profileSelection_, 0, std::max(0, savedCount));
        profileAction_ = 0;
    }

    [[nodiscard]] ProfilesScreenCommand handleProfilesInput(ProfilesScreenInput input, int savedCount) {
        if (input == ProfilesScreenInput::Back) return {.type = ProfilesScreenCommandType::Back};
        if (input == ProfilesScreenInput::Up) {
            moveProfile(-1, savedCount);
            return {};
        }
        if (input == ProfilesScreenInput::Down) {
            moveProfile(1, savedCount);
            return {};
        }
        if (input == ProfilesScreenInput::Left || input == ProfilesScreenInput::Right) {
            moveProfileAction(input == ProfilesScreenInput::Left ? -1 : 1, savedCount);
            return {};
        }
        if (input != ProfilesScreenInput::Activate) return {};

        if (profileSelection_ == savedCount) return {.type = ProfilesScreenCommandType::AddAccount};
        if (profileSelection_ < 0 || profileSelection_ >= savedCount) return {};
        ProfilesScreenCommandType type = ProfilesScreenCommandType::SwitchSession;
        if (profileAction_ == kAddressProfileAction) type = ProfilesScreenCommandType::EditServer;
        if (profileAction_ == kForgetProfileAction) type = ProfilesScreenCommandType::ForgetSession;
        return {.type = type, .sessionIndex = profileSelection_};
    }

    void moveProfile(int direction, int savedCount) {
        if (direction < 0)
            profileSelection_ = std::max(0, profileSelection_ - 1);
        else if (direction > 0)
            profileSelection_ = std::min(std::max(0, savedCount), profileSelection_ + 1);
        profileAction_ = 0;
    }

    void moveProfileAction(int direction, int savedCount) {
        constexpr int actions = kForgetProfileAction + 1;
        if (profileSelection_ < savedCount) profileAction_ = (profileAction_ + direction + actions) % actions;
    }

    [[nodiscard]] int profileSelection() const { return profileSelection_; }

    [[nodiscard]] int profileAction() const { return profileAction_; }

private:
    std::array<std::string, 3> fields_{};
    int loginFocus_ = 0;
    bool keyboardActive_ = false;
    bool quickConnectActive_ = false;
    std::string quickConnectCode_;
    std::string discoveryStatus_;
    int profileSelection_ = 0;
    int profileAction_ = 0;
};
