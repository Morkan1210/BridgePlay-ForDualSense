#include "protocol/ds5_hid_protocol.h"

#include <cassert>
#include <cstdio>
#include <cstring>

// Pack one finger slot the way the controller does.
static void put_finger(uint8_t* t, bool down, uint8_t id, uint16_t x, uint16_t y) {
    t[0] = (uint8_t)((id & 0x7Fu) | (down ? 0x00u : 0x80u));
    t[1] = (uint8_t)(x & 0xFFu);
    t[2] = (uint8_t)(((x >> 8) & 0x0Fu) | ((y & 0x0Fu) << 4));
    t[3] = (uint8_t)(y >> 4);
}

static void usb_report(uint8_t out[64]) {
    std::memset(out, 0, 64);
    out[0] = 0x01u;
    out[33] = 0x80u;  // both fingers up by default
    out[37] = 0x80u;
}

int main() {
    // 1. Real bytes captured from a DualSense over USB: finger 1 "01 24 60 33", finger 2 "0f 98 f0 2c"
    uint8_t usb[64];
    usb_report(usb);
    const uint8_t cap1[4] = {0x01, 0x24, 0x60, 0x33};
    const uint8_t cap2[4] = {0x0F, 0x98, 0xF0, 0x2C};
    std::memcpy(usb + 33, cap1, 4);
    std::memcpy(usb + 37, cap2, 4);
    Ds5TouchState s = ds5_parse_touch(usb, sizeof(usb));
    assert(s.valid && !s.click);
    assert(s.finger[0].down && s.finger[0].id == 1 && s.finger[0].x == 0x24 && s.finger[0].y == 0x336);
    assert(s.finger[1].down && s.finger[1].id == 15 && s.finger[1].x == 0x98 && s.finger[1].y == 0x2CF);

    // 2. Range extremes survive the 12-bit packing
    usb_report(usb);
    put_finger(usb + 33, true, 3, DS5_TOUCH_MAX_X, DS5_TOUCH_MAX_Y);
    put_finger(usb + 37, true, 127, 0, 0);
    s = ds5_parse_touch(usb, sizeof(usb));
    assert(s.finger[0].x == DS5_TOUCH_MAX_X && s.finger[0].y == DS5_TOUCH_MAX_Y && s.finger[0].id == 3);
    assert(s.finger[1].x == 0 && s.finger[1].y == 0 && s.finger[1].id == 127);

    // 3. Not touching: down=false and coordinates ignored
    usb_report(usb);
    put_finger(usb + 33, false, 9, 1000, 500);
    s = ds5_parse_touch(usb, sizeof(usb));
    assert(s.valid && !s.finger[0].down && !s.finger[1].down);
    assert(s.finger[0].x == 0 && s.finger[0].y == 0);

    // 4. Touchpad click is bit 1 of byte 10 and is independent of the other buttons
    usb_report(usb);
    usb[8] = 0x08;
    usb[10] = 0x02;
    assert(ds5_parse_touch(usb, sizeof(usb)).click);
    usb[10] = 0x05;  // PS + mute bits only
    assert(!ds5_parse_touch(usb, sizeof(usb)).click);

    // 5. Bluetooth 0x31 shifts the payload by one byte
    uint8_t bt[78]{};
    bt[0] = 0x31u;
    bt[1 + 33] = 0x80u;
    bt[1 + 37] = 0x80u;
    put_finger(bt + 1 + 33, true, 4, 960, 540);
    bt[1 + 10] = 0x02;
    s = ds5_parse_touch(bt, sizeof(bt));
    assert(s.valid && s.click && s.finger[0].down && s.finger[0].x == 960 && s.finger[0].y == 540);
    assert(!s.finger[1].down);

    // 6. Wrong id, short report and null are rejected
    uint8_t other[64]{};
    other[0] = 0x05u;
    assert(!ds5_parse_touch(other, sizeof(other)).valid);
    usb_report(usb);
    assert(!ds5_parse_touch(usb, 40).valid);
    assert(!ds5_parse_touch(nullptr, 64).valid);
    bt[0] = 0x31u;
    assert(!ds5_parse_touch(bt, 77).valid);

    std::printf("PASS: test_touch (touch parsing, range, click, BT offset, rejection)\n");
    return 0;
}
