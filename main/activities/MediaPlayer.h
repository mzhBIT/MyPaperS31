#pragma once

#include <string>
#include <string_view>
#include <cstdint>

// UI-thread interface. The foreground Activity keeps servicing the audio pipeline.
struct MediaInfo {
    bool radio = false;
    std::string title, subtitle, cover;
};

class MediaPlayer {
public:
    enum class Action { Previous, Toggle, Next };
    virtual MediaInfo media_info() const = 0;
    // Valid until the next track change on the UI thread.
    virtual std::string_view lyric_at(uint32_t) const { return {}; }
    virtual void media_control(Action action) = 0;
    virtual void redraw_player() = 0;
    virtual bool connecting() const { return false; }
    virtual bool has_selection() const = 0;
    bool standby_visible = false;
    bool start_failed = false;
    uint32_t media_revision = 0;
    bool returning_from_call = false;
    bool resume_after_call = false;
protected:
    ~MediaPlayer() = default;
};
