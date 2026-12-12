#pragma once

#include "activities/MediaPlayer.h"
#include "audio/audio_radio.h"
#include "renderer/P4JpegDecoder.h"
#include "ui/SystemFont.h"
#include "ui/UiLocale.h"
#include "ui/home_icons_1bpp.h"
#include "ui/music_icons_1bpp.h"
#include <algorithm>
#include <cstdio>

namespace mypaper::board::s31::standby::card {
enum class State { Playing, Connecting, Paused, Failed };

inline State state(const MediaPlayer &player) {
    if (player.connecting()) return State::Connecting;
    if (player.start_failed) return State::Failed;
    switch (audio_radio_get_state()) {
    case AUDIO_PLAYBACK_PLAYING: return State::Playing;
    case AUDIO_PLAYBACK_PAUSED: return State::Paused;
    default: return State::Failed;
    }
}

// S31 portrait layout: leave 24 px below the notification strip, even when empty.
inline constexpr int notice_height = 56;
inline constexpr int top = 1216 / 3 + notice_height / 2 + 24;
inline constexpr int info_top = top + 24;
inline constexpr int controls_top = top + 140;
inline constexpr int centers[] = {174, 342, 510};
inline bool hit(int x, int y, MediaPlayer::Action &action) {
    if (y < top + 197 || y >= top + 315) return false;
    for (int i = 0; i < 3; ++i) {
        if (x >= centers[i]-72 && x < centers[i]+72) {
            action = static_cast<MediaPlayer::Action>(i);
            return true;
        }
    }
    return false;
}

inline void label(const std::string &s, int x, int baseline, int px) {
    system_font::draw_left_sized(M5.Display, s, x, baseline-system_font::baseline(px), px);
}

inline void artwork(const MediaInfo &info) {
    auto &d = M5.Display;
    constexpr float scale = 96.f / 360.f;
    if (!info.cover.empty() &&
        (p4_jpeg::draw_file(d, info.cover.c_str(), 72, top + 30, 96, 96) ||
         d.drawJpgFile(info.cover.c_str(), 72, top + 30, 96, 96, 0, 0, scale, scale))) return;
    const auto id = info.radio ? HomeIconId::Radio : HomeIconId::Music;
    const IconBitmap1bpp icon{home_icon_1bpp_data(id), HOME_ICON_1BPP_WIDTH, HOME_ICON_1BPP_HEIGHT,
                              HOME_ICON_1BPP_STRIDE, HOME_ICON_1BPP_DATA_SIZE, 0, 0};
    draw_icon_1bpp(d, icon, 72, top + 30, TFT_BLACK, TFT_WHITE, 96, 96);
}

inline std::string time_label(uint32_t ms) {
    char buf[20];
    snprintf(buf, sizeof(buf), "%02u:%02u", unsigned(ms/60000), unsigned(ms/1000%60));
    return buf;
}

inline void progress(bool radio, State status, uint32_t elapsed, uint32_t duration) {
    using ui_locale::TextId;
    auto &d = M5.Display;
    d.fillRect(76, controls_top, 532, 60, TFT_WHITE);
    if (radio || status == State::Failed) {
        const auto id = status == State::Connecting ? TextId::MediaConnecting :
                        status == State::Failed ? TextId::PlaybackFailed :
                        status == State::Paused ? TextId::Paused : TextId::MediaLive;
        const auto title = system_font::ellipsize(ui_locale::text(id), 156, 23);
        d.fillRect(82, top + 165, 176, 2, 0xAD55);
        d.fillRect(426, top + 165, 176, 2, 0xAD55);
        label(title, 342-system_font::measure(title, 23)/2, top + 174, 23);
    } else {
        if (duration) {
            const int played = uint64_t(std::min(elapsed,duration))*520/duration;
            d.fillRect(82, top + 155, 520, 5, 0xBDD7);
            if (played) d.fillRect(82, top + 155, played, 5, TFT_BLACK);
        }
        label(time_label(elapsed), 82, top + 190, 21);
        const std::string total = duration ? time_label(duration) : "--:--";
        label(total, 602-system_font::measure(total, 21), top + 190, 21);
    }
}

inline void buttons(State status) {
    auto &d = M5.Display;
    d.fillRect(76, controls_top + 60, 532, 100, TFT_WHITE);
    const bool playing = status == State::Playing || status == State::Connecting;
    const MusicIconId ids[] = {MusicIconId::Previous, playing ? MusicIconId::Pause : MusicIconId::Play,
                               MusicIconId::Next};
    for (int i = 0; i < 3; ++i) {
        const auto *icon = music_icons::get(ids[i]);
        if (!icon || !icon_bitmap_1bpp_valid(*icon)) continue;
        const int size = std::max(icon->width, icon->height);
        draw_icon_1bpp(d, *icon, centers[i], top + 255, TFT_BLACK, TFT_WHITE,
                       icon->width*50/size, icon->height*50/size);
    }
}

inline void frame(const MediaInfo &info, bool entering) {
    auto &d = M5.Display;
    if (entering) {
        d.fillRoundRect(40, top, 604, 332, 34, TFT_BLACK);
        d.fillRoundRect(42, top + 2, 600, 328, 32, TFT_WHITE);
    }
    d.fillRect(72, info_top, 540, 108, TFT_WHITE);
    artwork(info);
}

inline void caption(const MediaInfo &info, const std::string &lyric) {
    M5.Display.fillRect(190, info_top, 422, 108, TFT_WHITE);
    const auto &first = lyric.empty() ? info.title : lyric;
    int px = 34;
    while (!lyric.empty() && px > 24 && system_font::measure(first, px) > 415) px -= 2;
    const auto title = system_font::ellipsize(first, 415, px);
    const int baseline = top + 69 - (34 - px) / 2;
    label(title, 194, baseline, px);
    label(title, 195, baseline, px);
    auto second = info.subtitle;
    if (!lyric.empty()) {
        if (!second.empty()) second += " · ";
        second += info.title;
    }
    label(system_font::ellipsize(second, 416, 24), 194, top + 110, 24);
}
} // namespace mypaper::board::s31::standby::card
