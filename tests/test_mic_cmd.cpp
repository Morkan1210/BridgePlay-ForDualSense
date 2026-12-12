#include "daemon/mic_cmd.hpp"

#include <cassert>
#include <cstdio>

using bpds::MicAction;
using bpds::MicCmd;
using bpds::parse_mic_cmd;
using Args = std::vector<std::string>;

int main() {
    MicCmd c;
    assert(parse_mic_cmd(Args{}, c) && c.action == MicAction::Status);
    assert(parse_mic_cmd(Args{"status"}, c) && c.action == MicAction::Status);
    assert(parse_mic_cmd(Args{"Mute"}, c) && c.action == MicAction::Mute);
    assert(parse_mic_cmd(Args{"unmute"}, c) && c.action == MicAction::Unmute);

    assert(parse_mic_cmd(Args{"gain", "50"}, c) && c.action == MicAction::SetGain && c.gain_percent == 50);
    assert(parse_mic_cmd(Args{"GAIN", "0"}, c) && c.gain_percent == 0);
    assert(parse_mic_cmd(Args{"gain", "100"}, c) && c.gain_percent == 100);

    assert(!parse_mic_cmd(Args{"gain"}, c));            // missing value
    assert(!parse_mic_cmd(Args{"gain", "101"}, c));     // out of range
    assert(!parse_mic_cmd(Args{"gain", "-5"}, c));      // not digits
    assert(!parse_mic_cmd(Args{"gain", "5x"}, c));
    assert(!parse_mic_cmd(Args{"gain", ""}, c));
    assert(!parse_mic_cmd(Args{"gain", "1000"}, c));    // too long
    assert(!parse_mic_cmd(Args{"mute", "now"}, c));     // extra argument
    assert(!parse_mic_cmd(Args{"boost"}, c));

    std::printf("PASS: test_mic_cmd (mic command parsing)\n");
    return 0;
}
