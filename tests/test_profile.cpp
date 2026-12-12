#include "daemon/profile.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>

using namespace bpds;
using Args = std::vector<std::string>;

int main() {
    // Names
    assert(valid_profile_name("my-game_2"));
    assert(!valid_profile_name(""));
    assert(!valid_profile_name("Has Space"));
    assert(!valid_profile_name("UPPER"));            // stored lower-case; parser lowers before validating
    assert(!valid_profile_name(std::string(33, 'a')));
    assert(valid_profile_name(std::string(32, 'a')));
    assert(!valid_profile_name("a/b"));

    // Built-ins: present, unique, in range, and "default" matches Config defaults
    Config defaults;
    Profile dp = profile_from_config(defaults);
    Profile d;
    assert(find_profile("default", {}, d));
    assert(d.speaker_volume == dp.speaker_volume && d.speaker_preamp == dp.speaker_preamp &&
           d.trigger_reduction == dp.trigger_reduction && std::fabs(d.haptics_gain - dp.haptics_gain) < 1e-6f);
    for (const auto& b : builtin_profiles()) {
        assert(valid_profile_name(b.name));
        assert(b.values.speaker_volume <= 100 && b.values.speaker_preamp <= 7 && b.values.trigger_reduction <= 7);
        assert(b.values.haptics_gain >= 0.0f && b.values.haptics_gain <= 2.0f);
        assert(is_builtin_profile(b.name));
    }
    Profile sub;
    assert(find_profile("subtle", {}, sub) && std::fabs(sub.haptics_gain - 0.5f) < 1e-6f);
    assert(!is_builtin_profile("my-game"));

    // User profiles are found; built-ins win on name clash
    std::map<std::string, Profile> user;
    Profile mine; mine.haptics_gain = 1.25f; mine.trigger_reduction = 2;
    user["my-game"] = mine;
    user["strong"] = mine;
    Profile got;
    assert(find_profile("my-game", user, got) && got.trigger_reduction == 2);
    assert(find_profile("strong", user, got) && std::fabs(got.haptics_gain - 1.5f) < 1e-6f);
    assert(!find_profile("nope", user, got));

    // Snapshot round trip
    Config c;
    c.haptics_gain = 0.8f; c.trigger_reduction = 3; c.speaker_volume = 70; c.speaker_preamp = 5;
    Profile snap = profile_from_config(c);
    Config other;
    apply_profile(other, snap);
    assert(other.speaker_volume == 70 && other.speaker_preamp == 5 && other.trigger_reduction == 3 &&
           std::fabs(other.haptics_gain - 0.8f) < 1e-6f);
    // Applying must not touch unrelated settings
    other.usb_audio_mode = UsbAudioMode::Daemon;
    apply_profile(other, sub);
    assert(other.usb_audio_mode == UsbAudioMode::Daemon);

    // Out-of-range stored values are clamped on apply
    Profile wild; wild.speaker_volume = 250; wild.speaker_preamp = 99; wild.haptics_gain = 9.0f; wild.trigger_reduction = 200;
    apply_profile(other, wild);
    assert(other.speaker_volume == 100 && other.speaker_preamp == 7 && other.trigger_reduction == 7 &&
           std::fabs(other.haptics_gain - 2.0f) < 1e-6f);
    wild.haptics_gain = -3.0f;
    apply_profile(other, wild);
    assert(other.haptics_gain == 0.0f);

    // Command parsing
    ProfileCmd pc;
    assert(parse_profile_cmd(Args{}, pc) && pc.action == ProfileAction::List);
    assert(parse_profile_cmd(Args{"LIST"}, pc) && pc.action == ProfileAction::List);
    assert(parse_profile_cmd(Args{"apply", "Subtle"}, pc) && pc.action == ProfileAction::Apply && pc.name == "subtle");
    assert(parse_profile_cmd(Args{"save", "my-game"}, pc) && pc.action == ProfileAction::Save && pc.name == "my-game");
    assert(parse_profile_cmd(Args{"show", "x"}, pc) && pc.action == ProfileAction::Show);
    assert(parse_profile_cmd(Args{"delete", "x"}, pc) && pc.action == ProfileAction::Delete);
    assert(!parse_profile_cmd(Args{"apply"}, pc));                 // missing name
    assert(!parse_profile_cmd(Args{"apply", "bad name"}, pc));     // invalid name
    assert(!parse_profile_cmd(Args{"apply", "a", "b"}, pc));       // extra argument
    assert(!parse_profile_cmd(Args{"rename", "a"}, pc));           // unknown action
    assert(!parse_profile_cmd(Args{"list", "x"}, pc));             // list takes no name

    std::printf("PASS: test_profile (built-ins, clamping, snapshot round trip, command parsing)\n");
    return 0;
}
