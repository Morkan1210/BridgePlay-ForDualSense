#include "daemon/mode_override.hpp"

#include <cassert>
#include <cstdio>

using namespace bpds;

int main() {
    // Direct -> switched to Daemon for the test, restored afterwards
    {
        UsbModeOverride o; UsbAudioMode m = UsbAudioMode::Direct;
        assert(o.begin(m) && m == UsbAudioMode::Daemon && o.active());
        assert(o.end(m) && m == UsbAudioMode::Direct && !o.active() && o.depth() == 0);
    }
    // Already Daemon: nothing to switch, nothing to restore
    {
        UsbModeOverride o; UsbAudioMode m = UsbAudioMode::Daemon;
        assert(!o.begin(m) && m == UsbAudioMode::Daemon);
        assert(!o.end(m) && m == UsbAudioMode::Daemon);
    }
    // Overlapping tests: restore only after the last one ends
    {
        UsbModeOverride o; UsbAudioMode m = UsbAudioMode::Direct;
        assert(o.begin(m));            // first switches
        assert(!o.begin(m));           // second does not
        assert(!o.end(m) && m == UsbAudioMode::Daemon);   // first finishes: still needed
        assert(o.end(m) && m == UsbAudioMode::Direct);    // last finishes: restored
    }
    // User explicitly sets daemon mid-test: must stay daemon
    {
        UsbModeOverride o; UsbAudioMode m = UsbAudioMode::Direct;
        o.begin(m);
        m = UsbAudioMode::Daemon; o.cancel();
        assert(!o.end(m) && m == UsbAudioMode::Daemon);
    }
    // User sets direct mid-test (or a config reload does): stays direct, no spurious refresh
    {
        UsbModeOverride o; UsbAudioMode m = UsbAudioMode::Direct;
        o.begin(m);
        m = UsbAudioMode::Direct;
        assert(!o.end(m) && m == UsbAudioMode::Direct && !o.active());
    }
    // Unbalanced end is harmless
    {
        UsbModeOverride o; UsbAudioMode m = UsbAudioMode::Direct;
        assert(!o.end(m) && m == UsbAudioMode::Direct && o.depth() == 0);
    }
    // Reusable after a full cycle
    {
        UsbModeOverride o; UsbAudioMode m = UsbAudioMode::Direct;
        o.begin(m); o.end(m);
        assert(o.begin(m) && m == UsbAudioMode::Daemon);
        assert(o.end(m) && m == UsbAudioMode::Direct);
    }
    std::printf("PASS: test_mode_override (switch/restore, overlap, cancel, unbalanced)\n");
    return 0;
}
