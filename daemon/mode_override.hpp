#pragma once

#include "daemon/config.hpp"

namespace bpds {

// Temporarily switches usb_audio_mode from Direct to Daemon while a built-in test runs, then puts it
// back. In Direct mode the daemon's own CoreAudio path is bypassed (Wine writes straight to the
// controller), so the CLI test tones would never be heard.
//
// The state is NOT persisted: config.json keeps saying "direct" throughout. Overlapping tests are
// reference-counted so the mode is restored only when the last one finishes, and an explicit
// `bpds config usb_audio_mode ...` during a test cancels the pending restore so it is never clobbered.
// The caller guards every call with the same mutex that guards the live config.
class UsbModeOverride {
public:
    // Returns true if this call switched the live mode (the caller should then refresh the transport).
    bool begin(UsbAudioMode& live) {
        bool switched = false;
        if (depth_ == 0 && live == UsbAudioMode::Direct) {
            live = UsbAudioMode::Daemon;
            active_ = true;
            switched = true;
        }
        ++depth_;
        return switched;
    }

    // Returns true if this call restored the mode (the caller should then refresh the transport).
    bool end(UsbAudioMode& live) {
        if (depth_ == 0) return false;
        --depth_;
        if (depth_ == 0 && active_) {
            active_ = false;
            if (live == UsbAudioMode::Daemon) {
                live = UsbAudioMode::Direct;
                return true;
            }
        }
        return false;
    }

    // The user (or a config reload) chose a mode explicitly: do not restore over their choice.
    void cancel() { active_ = false; }

    bool active() const { return active_; }
    int depth() const { return depth_; }

private:
    int depth_ = 0;
    bool active_ = false;
};

} // namespace bpds
