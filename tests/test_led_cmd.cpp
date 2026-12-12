#include "daemon/led_parse.hpp"
#include "protocol/ds5_hid_protocol.h"

#include <cassert>
#include <cstdio>
#include <cstring>

using bpds::parse_lightbar_color;
using bpds::parse_mic_led;
using bpds::parse_player_leds;
using Args = std::vector<std::string>;

int main() {
    uint8_t rgb[3]{};

    // Lightbar parsing
    assert(parse_lightbar_color(Args{"255", "0", "128"}, rgb) && rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 128);
    assert(parse_lightbar_color(Args{"#ff0080"}, rgb) && rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 128);
    assert(parse_lightbar_color(Args{"FF0080"}, rgb) && rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 128);
    assert(parse_lightbar_color(Args{"Red"}, rgb) && rgb[0] == 255 && rgb[1] == 0 && rgb[2] == 0);
    assert(parse_lightbar_color(Args{"off"}, rgb) && rgb[0] == 0 && rgb[1] == 0 && rgb[2] == 0);
    assert(!parse_lightbar_color(Args{"256", "0", "0"}, rgb));   // out of range
    assert(!parse_lightbar_color(Args{"-1", "0", "0"}, rgb));    // not a digit string
    assert(!parse_lightbar_color(Args{"10", "20"}, rgb));        // wrong arity
    assert(!parse_lightbar_color(Args{"#ff00"}, rgb));           // short hex
    assert(!parse_lightbar_color(Args{"#gg0000"}, rgb));         // bad hex digit
    assert(!parse_lightbar_color(Args{}, rgb));
    assert(!parse_lightbar_color(Args{"notacolour"}, rgb));

    // Player LEDs
    uint8_t m = 0xFF;
    assert(parse_player_leds(Args{"off"}, m) && m == 0x00);
    assert(parse_player_leds(Args{"1"}, m) && m == 0x04);
    assert(parse_player_leds(Args{"2"}, m) && m == 0x0A);
    assert(parse_player_leds(Args{"5"}, m) && m == 0x1F);
    assert(parse_player_leds(Args{"mask", "21"}, m) && m == 21);
    assert(!parse_player_leds(Args{"6"}, m));
    assert(!parse_player_leds(Args{"mask", "32"}, m));
    assert(!parse_player_leds(Args{"mask"}, m));
    assert(!parse_player_leds(Args{}, m));

    // Mic LED
    uint8_t mic = 9;
    assert(parse_mic_led(Args{"off"}, mic) && mic == 0);
    assert(parse_mic_led(Args{"on"}, mic) && mic == 1);
    assert(parse_mic_led(Args{"PULSE"}, mic) && mic == 2);
    assert(!parse_mic_led(Args{"blink"}, mic));
    assert(!parse_mic_led(Args{}, mic));

    // Report building: only the requested groups' valid flags and bytes are set
    uint8_t s[47]{};
    const uint8_t col[3] = {10, 20, 30};
    ds5_apply_leds_47(s, DS5_LED_LIGHTBAR, col, 0x1F, 2);
    assert(s[1] == 0x04 && s[44] == 10 && s[45] == 20 && s[46] == 30);
    assert(s[43] == 0 && s[8] == 0);                 // player + mic untouched

    uint8_t p[47]{};
    ds5_apply_leds_47(p, DS5_LED_PLAYER, col, 0xFF, 2);
    assert(p[1] == 0x10 && p[43] == 0x1F);           // mask limited to 5 bits
    assert(p[44] == 0 && p[8] == 0);

    uint8_t mc[47]{};
    ds5_apply_leds_47(mc, DS5_LED_MIC, col, 0, 2);
    assert(mc[1] == 0x01 && mc[8] == 2);
    ds5_apply_leds_47(mc, DS5_LED_MIC, col, 0, 7);   // invalid mode falls back to off
    assert(mc[8] == 0);

    uint8_t all[47]{};
    ds5_apply_leds_47(all, DS5_LED_LIGHTBAR | DS5_LED_PLAYER | DS5_LED_MIC, col, 0x04, 1);
    assert(all[1] == 0x15 && all[43] == 0x04 && all[8] == 1 && all[46] == 30);

    // Round-trips through the USB report builder at the documented offsets
    uint8_t usb[DS5_USB_REPORT_SIZE]{};
    ds5_build_usb_02(usb, all);
    assert(usb[1 + 44] == 10 && usb[1 + 46] == 30 && usb[1 + 43] == 0x04);

    std::printf("PASS: test_led_cmd (LED parsing and report building)\n");
    return 0;
}
