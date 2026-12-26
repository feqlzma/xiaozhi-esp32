#pragma once

// Sophia's countdown timer.
//
// How it works:
//   1. The AI hears "set a timer for 10 minutes" and calls self.timer.start.
//   2. Once a second, Tick() works out the time left and redraws the ring.
//   3. At zero, it chimes until you tap the screen, speak to Sophia, or it has
//      rung 10 times.
//
// The countdown runs on the board, so it keeps going if Wi-Fi drops.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

#include <esp_err.h>
#include <esp_timer.h>
#include <lvgl.h>

#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "display.h"
#include "mcp_server.h"

// These come from sophia_fonts.c
extern "C" const lv_font_t sophia_font_big;
extern "C" const lv_font_t sophia_font_small;

class SophiaTimer {
public:
    // Settings you can change
    static constexpr int kMaxSeconds = 12 * 60 * 60;  // Longest timer: 12 hours
    static constexpr int kMaxChimes = 10;             // How many times it rings
    static constexpr int kSecondsBetweenChimes = 3;
    static constexpr int kWarningSeconds = 10;        // When the ring turns orange
    static constexpr uint32_t kRingColor = 0x2EC4B6;     // Teal
    static constexpr uint32_t kWarningColor = 0xFF9F1C;  // Orange
    static constexpr uint32_t kTrackColor = 0x263238;    // Dark gray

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
    int total_seconds_ = 0;
    std::string label_;
    int chimes_ = 0;
    int seconds_until_chime_ = 0;
    bool was_idle_when_ringing_began_ = false;

    // The parts of the timer screen
    lv_obj_t* screen_ = nullptr;
    lv_obj_t* ring_ = nullptr;
    lv_obj_t* time_text_ = nullptr;
    lv_obj_t* label_text_ = nullptr;
    lv_obj_t* status_text_ = nullptr;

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
        total_seconds_ = seconds;
        end_time_us_ = esp_timer_get_time() + static_cast<int64_t>(seconds) * 1000000;
        state_ = State::kRunning;
        ESP_ERROR_CHECK(esp_timer_start_periodic(clock_, 1000000));
        Show(seconds);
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
            Hide();
        }
    }

    // Runs once a second while the timer is counting down or ringing.
    void Tick() {
        if (state_ == State::kRunning) {
            const int left = SecondsLeft();
            if (left > 0) {
                Show(left);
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
        // Saying "Sophia" or pressing BOOT silences the chime. So does a tap.
        const bool user_responded = was_idle_when_ringing_began_ && !IsIdle();
        if (user_responded || chimes_ >= kMaxChimes) {
            Stop();
            return;
        }
        Show(0);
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

    // Builds the timer screen the first time it's needed. Call with the display locked.
    void CreateScreen() {
        screen_ = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(screen_);
        lv_obj_set_size(screen_, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_bg_color(screen_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(screen_, LV_OPA_COVER, 0);
        lv_obj_remove_flag(screen_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(screen_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(
            screen_,
            [](lv_event_t* event) {
                auto* self = static_cast<SophiaTimer*>(lv_event_get_user_data(event));
                Application::GetInstance().Schedule([self]() {
                    if (self->state_ == State::kRinging) {
                        self->Stop();
                    }
                });
            },
            LV_EVENT_CLICKED, this);

        ring_ = lv_arc_create(screen_);
        lv_obj_set_size(ring_, LV_PCT(94), LV_PCT(94));
        lv_obj_center(ring_);
        lv_arc_set_rotation(ring_, 270);  // Start at the top
        lv_arc_set_bg_angles(ring_, 0, 360);
        lv_arc_set_range(ring_, 0, 1000);
        lv_obj_remove_style(ring_, nullptr, LV_PART_KNOB);
        lv_obj_remove_flag(ring_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_arc_width(ring_, 18, LV_PART_MAIN);
        lv_obj_set_style_arc_width(ring_, 18, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(ring_, lv_color_hex(kTrackColor), LV_PART_MAIN);

        time_text_ = CreateText(&sophia_font_big, 0xFFFFFF, 0);
        label_text_ = CreateText(&sophia_font_small, 0xFFFFFF, -90);
        status_text_ = CreateText(&sophia_font_small, 0xB0BEC5, 90);
    }

    lv_obj_t* CreateText(const lv_font_t* font, uint32_t color, int y) {
        lv_obj_t* text = lv_label_create(screen_);
        lv_obj_set_style_text_font(text, font, 0);
        lv_obj_set_style_text_color(text, lv_color_hex(color), 0);
        lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_CENTER, 0);
        if (y != 0) {
            // Long names end in "..." so they stay inside the ring.
            lv_obj_set_size(text, LV_PCT(62), lv_font_get_line_height(font));
            lv_label_set_long_mode(text, LV_LABEL_LONG_MODE_DOTS);
        }
        lv_obj_align(text, LV_ALIGN_CENTER, 0, y);
        return text;
    }

    void Show(int seconds_left) {
        const char* status = "";
        const auto device_state = Application::GetInstance().GetDeviceState();
        if (state_ == State::kRinging) {
            status = "Time's up!";
        } else if (device_state == kDeviceStateListening) {
            status = "Listening";
        } else if (device_state == kDeviceStateSpeaking) {
            status = "Speaking";
        }
        const int progress =
            state_ == State::kRinging
                ? 1000
                : static_cast<int>(static_cast<int64_t>(seconds_left) * 1000 / total_seconds_);
        const bool warning = seconds_left <= kWarningSeconds;

        DisplayLockGuard lock(Board::GetInstance().GetDisplay());
        if (!lock) {
            return;
        }
        if (screen_ == nullptr) {
            CreateScreen();
        }
        lv_obj_set_style_arc_color(ring_, lv_color_hex(warning ? kWarningColor : kRingColor),
                                   LV_PART_INDICATOR);
        lv_arc_set_value(ring_, progress);
        lv_label_set_text(time_text_, FormatTime(seconds_left).c_str());
        lv_label_set_text(label_text_, label_.c_str());
        lv_label_set_text(status_text_, status);
        lv_obj_remove_flag(screen_, LV_OBJ_FLAG_HIDDEN);
    }

    void Hide() {
        DisplayLockGuard lock(Board::GetInstance().GetDisplay());
        if (lock && screen_ != nullptr) {
            lv_obj_add_flag(screen_, LV_OBJ_FLAG_HIDDEN);
        }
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
