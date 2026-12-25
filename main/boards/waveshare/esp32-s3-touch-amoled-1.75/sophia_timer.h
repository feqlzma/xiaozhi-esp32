#pragma once

// Sophia's countdown timer.
//
// How it works:
//   1. The AI hears "set a timer for 10 minutes" and calls self.timer.start.
//   2. Once a second, Tick() works out the time left and shows it on screen.
//   3. At zero, it chimes until you speak to Sophia or it has rung 10 times.
//
// The countdown runs on the board, so it keeps going if Wi-Fi drops.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

#include <esp_err.h>
#include <esp_timer.h>

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "display.h"
#include "mcp_server.h"

class SophiaTimer {
public:
    // Settings you can change
    static constexpr int kMaxSeconds = 12 * 60 * 60;  // Longest timer: 12 hours
    static constexpr int kMaxChimes = 10;             // How many times it rings
    static constexpr int kSecondsBetweenChimes = 3;

    static SophiaTimer& GetInstance() {
        static SophiaTimer instance;
        return instance;
    }

    // Tells the AI which timer actions exist and when to use each one.
    void RegisterTools() {
        auto& server = McpServer::GetInstance();

        server.AddTool(
            "self.timer.start",
            "Start a countdown timer on this device. Use this whenever the user asks for a timer. "
            "Convert the time to seconds: 10 minutes is 600. Only one timer can run at a time, so "
            "starting a new one replaces the old one.",
            PropertyList({Property("seconds", kPropertyTypeInteger, 1, kMaxSeconds),
                          Property("label", kPropertyTypeString, std::string(""))}),
            [this](const PropertyList& properties) {
                return Start(properties["seconds"].value<int>(),
                             properties["label"].value<std::string>());
            });

        server.AddTool("self.timer.status", "Check how much time is left on the countdown timer.",
                       PropertyList(), [this](const PropertyList&) { return Status(); });

        server.AddTool("self.timer.cancel",
                       "Cancel the countdown timer, or stop it if it is ringing.", PropertyList(),
                       [this](const PropertyList&) { return Cancel(); });
    }

private:
    enum class State { kOff, kRunning, kRinging };

    State state_ = State::kOff;
    esp_timer_handle_t clock_ = nullptr;
    int64_t end_time_us_ = 0;
    std::string label_;
    int chimes_ = 0;
    int seconds_until_chime_ = 0;
    bool was_idle_when_ringing_began_ = false;

    SophiaTimer() {
        esp_timer_create_args_t args = {};
        args.callback = [](void* arg) {
            // Hand the work to the main task, where the screen and sound are managed.
            auto* self = static_cast<SophiaTimer*>(arg);
            Application::GetInstance().Schedule([self]() { self->Tick(); });
        };
        args.arg = this;
        args.dispatch_method = ESP_TIMER_TASK;
        args.name = "sophia_timer";
        args.skip_unhandled_events = true;
        ESP_ERROR_CHECK(esp_timer_create(&args, &clock_));
    }

    std::string Start(int seconds, const std::string& label) {
        const bool replaced = state_ == State::kRunning;
        Stop();
        label_ = label;
        end_time_us_ = esp_timer_get_time() + static_cast<int64_t>(seconds) * 1000000;
        state_ = State::kRunning;
        ESP_ERROR_CHECK(esp_timer_start_periodic(clock_, 1000000));
        Show(FormatTime(seconds));
        return std::string(replaced ? "Previous timer replaced. " : "") + "Timer started for " +
               FormatTime(seconds) + ".";
    }

    std::string Status() const {
        if (state_ == State::kRinging) {
            return "The timer has finished and is ringing.";
        }
        if (state_ == State::kOff) {
            return "No timer is running.";
        }
        return "Time left: " + FormatTime(SecondsLeft()) + ".";
    }

    std::string Cancel() {
        if (state_ == State::kOff) {
            return "No timer is running.";
        }
        Stop();
        return "Timer stopped.";
    }

    void Stop() {
        if (state_ != State::kOff) {
            esp_timer_stop(clock_);
            state_ = State::kOff;
        }
    }

    // Runs once a second while the timer is counting down or ringing.
    void Tick() {
        if (state_ == State::kRunning) {
            const int left = SecondsLeft();
            if (left > 0) {
                Show(FormatTime(left));
                return;
            }
            state_ = State::kRinging;
            chimes_ = 0;
            seconds_until_chime_ = 0;
            was_idle_when_ringing_began_ = IsIdle();
        }
        if (state_ == State::kRinging) {
            Ring();
        }
    }

    void Ring() {
        // Saying "Sophia" or pressing BOOT also silences the chime.
        const bool user_responded = was_idle_when_ringing_began_ && !IsIdle();
        if (user_responded || chimes_ >= kMaxChimes) {
            Stop();
            return;
        }
        Show("Time's up!");
        if (seconds_until_chime_ > 0) {
            --seconds_until_chime_;
            return;
        }
        auto& app = Application::GetInstance();
        if (!app.GetAudioService().IsPlaybackIdle()) {
            return;  // Sophia is talking, so try again in a second.
        }
        app.PlaySound(Lang::Sounds::OGG_SUCCESS);
        ++chimes_;
        seconds_until_chime_ = kSecondsBetweenChimes - 1;
    }

    static bool IsIdle() {
        return Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
    }

    int SecondsLeft() const {
        const int64_t left_us = end_time_us_ - esp_timer_get_time();
        return static_cast<int>(std::max<int64_t>(0, (left_us + 500000) / 1000000));
    }

    void Show(const std::string& text) const {
        const std::string line = label_.empty() ? text : text + " " + label_;
        // Stays up slightly longer than a second so it doesn't flicker.
        Board::GetInstance().GetDisplay()->ShowNotification(line, 1500);
    }

    // 65 becomes "1:05" and 3725 becomes "1:02:05"
    static std::string FormatTime(int seconds) {
        char text[48];
        const int hours = seconds / 3600;
        const int minutes = (seconds % 3600) / 60;
        if (hours > 0) {
            snprintf(text, sizeof(text), "%d:%02d:%02d", hours, minutes, seconds % 60);
        } else {
            snprintf(text, sizeof(text), "%d:%02d", minutes, seconds % 60);
        }
        return text;
    }
};
