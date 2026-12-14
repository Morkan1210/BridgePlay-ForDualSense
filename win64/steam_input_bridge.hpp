#pragma once

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "protocol/bpds_ipc.h"
#include "protocol/ds5_hid_protocol.h"

namespace bpds_win {

void log_remote(uint32_t category, const char* fmt, ...);
bool is_controller_connected();
void send_hid_output(const void* buf, ULONG len, uint8_t source_api);

// ---------------------------------------------------------------------------
// Steamworks ISteamInput006 Vtable Bridge -> BridgePlay-ForDualSense Daemon
// Universal for ALL Native Steam Input games (MHWilds Beta/Retail, etc.)
// Never modifies steam_api64.dll on disk — pure in-memory vtable hook.
// ---------------------------------------------------------------------------
namespace steam_input {

// Verified byte offsets from Valve steam_api64.dll ISteamInput006 flat C thunks:
//   TriggerVibration           = 0x0f0 (slot 30)
//   TriggerVibrationExtended   = 0x0f8 (slot 31)
//   TriggerSimpleHapticEvent   = 0x100 (slot 32)
//   SetLEDColor                = 0x108 (slot 33)
//   GetInputTypeForHandle      = 0x128 (slot 37)
//   SetDualSenseTriggerEffect  = 0x178 (slot 47)
constexpr size_t kSlotTriggerVibration         = 30;
constexpr size_t kSlotTriggerVibrationExtended = 31;
constexpr size_t kSlotTriggerSimpleHaptic      = 32;
constexpr size_t kSlotSetLEDColor              = 33;
constexpr size_t kSlotLegacyHapticPulse        = 34;
constexpr size_t kSlotLegacyRepeatedHaptic     = 35;
constexpr size_t kSlotGetInputTypeForHandle    = 37;
constexpr size_t kSlotSetDualSenseTrigger      = 47;

using InputHandle_t = uint64_t;
using HSteamUser    = int32_t;

// Valve isteamdualsense.h (exact Sony ScePadTriggerEffectParam binary layout)
#pragma pack(push, 1)
struct SceTriggerCmd {
    uint32_t mode; // 0=OFF, 1=FEEDBACK, 2=WEAPON, 3=VIBRATION, 4=MULTI_FEEDBACK, 5=SLOPE, 6=MULTI_VIB
    uint8_t  pad[4];
    union {
        struct { uint8_t position; uint8_t strength; } feedback;
        struct { uint8_t startPosition; uint8_t endPosition; uint8_t strength; } weapon;
        struct { uint8_t position; uint8_t amplitude; uint8_t frequency; } vibration;
        struct { uint8_t strength[10]; } multiFeedback;
        struct { uint8_t startPosition; uint8_t endPosition; uint8_t startStrength; uint8_t endStrength; } slope;
        struct { uint8_t frequency; uint8_t amplitude[10]; } multiVibration;
        uint8_t raw[48];
    } data;
};
struct SceTriggerParam {
    uint8_t       triggerMask; // bit0=L2, bit1=R2
    uint8_t       pad[7];
    SceTriggerCmd command[2];  // [0]=L2, [1]=R2
};
#pragma pack(pop)

using FnGetHSteamUser      = HSteamUser(__cdecl*)();
using FnFindOrCreateUserIf = void*(__cdecl*)(HSteamUser, const char*);

using FnTriggerVibration = void(__fastcall*)(void* self, InputHandle_t handle, uint16_t leftSpeed, uint16_t rightSpeed);
using FnTriggerVibrationExt = void(__fastcall*)(void* self, InputHandle_t handle, uint16_t leftSpeed, uint16_t rightSpeed, uint16_t leftTrigger, uint16_t rightTrigger);
using FnTriggerSimpleHaptic = void(__fastcall*)(void* self, InputHandle_t handle, int pad, uint8_t duration, int8_t gain, uint8_t nGain, uint8_t flags);
using FnSetLEDColor = void(__fastcall*)(void* self, InputHandle_t handle, uint8_t r, uint8_t g, uint8_t b, uint32_t flags);
using FnLegacyHapticPulse = void(__fastcall*)(void* self, InputHandle_t handle, int targetPad, uint16_t durationMicroSec);
using FnLegacyRepeatedHaptic = void(__fastcall*)(void* self, InputHandle_t handle, int targetPad, uint16_t durationMicroSec, uint16_t offMicroSec, uint16_t repeat, uint32_t flags);
using FnGetInputTypeForHandle = int(__fastcall*)(void* self, InputHandle_t handle);
using FnSetDualSenseTrigger = void(__fastcall*)(void* self, InputHandle_t handle, const SceTriggerParam* param);

inline FnTriggerVibration      g_orig_trig_vib = nullptr;
inline FnTriggerVibrationExt   g_orig_trig_vib_ext = nullptr;
inline FnTriggerSimpleHaptic   g_orig_simple_haptic = nullptr;
inline FnSetLEDColor           g_orig_set_led = nullptr;
inline FnLegacyHapticPulse     g_orig_legacy_haptic = nullptr;
inline FnLegacyRepeatedHaptic  g_orig_legacy_rep_haptic = nullptr;
inline FnGetInputTypeForHandle g_orig_get_type = nullptr;
inline FnSetDualSenseTrigger   g_orig_set_ds5_trigger = nullptr;

inline std::mutex g_mu;
inline bool       g_hooked = false;
inline uint8_t    g_last_l = 0;
inline uint8_t    g_last_r = 0;
inline ULONGLONG  g_last_vib_ms = 0;

inline void encode_sce_trigger_to_ds5_block(const SceTriggerCmd& cmd, uint8_t out[11]) {
    std::memset(out, 0, 11);
    switch (cmd.mode) {
    case 0: // OFF
        out[0] = 0x05;
        break;
    case 1: { // FEEDBACK (position 0..9, strength 1..8)
        uint8_t pos = cmd.data.feedback.position > 9 ? 9 : cmd.data.feedback.position;
        uint8_t str = cmd.data.feedback.strength;
        if (str == 0) { out[0] = 0x05; break; }
        if (str > 8) str = 8;
        uint16_t zones = 0;
        uint32_t forces = 0;
        uint32_t fval = static_cast<uint32_t>(str - 1u) & 0x7u;
        for (int i = pos; i < 10; ++i) {
            zones |= static_cast<uint16_t>(1u << i);
            forces |= (fval << (3 * i));
        }
        out[0] = 0x21;
        out[1] = static_cast<uint8_t>(zones & 0xFFu);
        out[2] = static_cast<uint8_t>((zones >> 8) & 0xFFu);
        out[3] = static_cast<uint8_t>(forces & 0xFFu);
        out[4] = static_cast<uint8_t>((forces >> 8) & 0xFFu);
        out[5] = static_cast<uint8_t>((forces >> 16) & 0xFFu);
        out[6] = static_cast<uint8_t>((forces >> 24) & 0xFFu);
        break;
    }
    case 2: { // WEAPON (startPosition 2..7, endPosition start+1..8, strength 1..8)
        uint8_t s = cmd.data.weapon.startPosition;
        uint8_t e = cmd.data.weapon.endPosition;
        uint8_t str = cmd.data.weapon.strength;
        if (str == 0 || s >= 9 || e <= s || e > 9) { out[0] = 0x05; break; }
        if (str > 8) str = 8;
        uint16_t mask = static_cast<uint16_t>((1u << s) | (1u << e));
        out[0] = 0x25;
        out[1] = static_cast<uint8_t>(mask & 0xFFu);
        out[2] = static_cast<uint8_t>((mask >> 8) & 0xFFu);
        out[3] = static_cast<uint8_t>((str - 1u) & 0x7u);
        break;
    }
    case 3: { // VIBRATION (position 0..9, amplitude 1..8, frequency 1..255)
        uint8_t pos = cmd.data.vibration.position > 9 ? 9 : cmd.data.vibration.position;
        uint8_t amp = cmd.data.vibration.amplitude;
        uint8_t freq = cmd.data.vibration.frequency;
        if (amp == 0 || freq == 0) { out[0] = 0x05; break; }
        if (amp > 8) amp = 8;
        uint16_t zones = 0;
        uint32_t amps = 0;
        uint32_t aval = static_cast<uint32_t>(amp - 1u) & 0x7u;
        for (int i = pos; i < 10; ++i) {
            zones |= static_cast<uint16_t>(1u << i);
            amps |= (aval << (3 * i));
        }
        out[0] = 0x26;
        out[1] = static_cast<uint8_t>(zones & 0xFFu);
        out[2] = static_cast<uint8_t>((zones >> 8) & 0xFFu);
        out[3] = static_cast<uint8_t>(amps & 0xFFu);
        out[4] = static_cast<uint8_t>((amps >> 8) & 0xFFu);
        out[5] = static_cast<uint8_t>((amps >> 16) & 0xFFu);
        out[6] = static_cast<uint8_t>((amps >> 24) & 0xFFu);
        out[9] = freq;
        break;
    }
    case 4: { // MULTIPLE_POSITION_FEEDBACK
        uint16_t zones = 0;
        uint32_t forces = 0;
        for (int i = 0; i < 10; ++i) {
            uint8_t s = cmd.data.multiFeedback.strength[i];
            if (s > 0) {
                if (s > 8) s = 8;
                zones |= static_cast<uint16_t>(1u << i);
                forces |= (static_cast<uint32_t>(s - 1u) << (3 * i));
            }
        }
        if (zones == 0) { out[0] = 0x05; break; }
        out[0] = 0x21;
        out[1] = static_cast<uint8_t>(zones & 0xFFu);
        out[2] = static_cast<uint8_t>((zones >> 8) & 0xFFu);
        out[3] = static_cast<uint8_t>(forces & 0xFFu);
        out[4] = static_cast<uint8_t>((forces >> 8) & 0xFFu);
        out[5] = static_cast<uint8_t>((forces >> 16) & 0xFFu);
        out[6] = static_cast<uint8_t>((forces >> 24) & 0xFFu);
        break;
    }
    case 5: { // SLOPE_FEEDBACK
        uint8_t s = cmd.data.slope.startPosition;
        uint8_t e = cmd.data.slope.endPosition;
        uint8_t ss = cmd.data.slope.startStrength;
        uint8_t es = cmd.data.slope.endStrength;
        if (s >= 9 || e <= s || e > 9 || (ss == 0 && es == 0)) { out[0] = 0x05; break; }
        if (ss > 8) ss = 8;
        if (es > 8) es = 8;
        uint16_t zones = static_cast<uint16_t>((1u << s) | (1u << e));
        out[0] = 0x22;
        out[1] = static_cast<uint8_t>(zones & 0xFFu);
        out[2] = static_cast<uint8_t>((zones >> 8) & 0xFFu);
        out[3] = static_cast<uint8_t>(((ss > 0 ? ss - 1u : 0u) & 0x7u) | (((es > 0 ? es - 1u : 0u) & 0x7u) << 3));
        break;
    }
    case 6: { // MULTIPLE_POSITION_VIBRATION
        uint8_t freq = cmd.data.multiVibration.frequency;
        uint16_t zones = 0;
        uint32_t amps = 0;
        for (int i = 0; i < 10; ++i) {
            uint8_t a = cmd.data.multiVibration.amplitude[i];
            if (a > 0) {
                if (a > 8) a = 8;
                zones |= static_cast<uint16_t>(1u << i);
                amps |= (static_cast<uint32_t>(a - 1u) << (3 * i));
            }
        }
        if (zones == 0 || freq == 0) { out[0] = 0x05; break; }
        out[0] = 0x26;
        out[1] = static_cast<uint8_t>(zones & 0xFFu);
        out[2] = static_cast<uint8_t>((zones >> 8) & 0xFFu);
        out[3] = static_cast<uint8_t>(amps & 0xFFu);
        out[4] = static_cast<uint8_t>((amps >> 8) & 0xFFu);
        out[5] = static_cast<uint8_t>((amps >> 16) & 0xFFu);
        out[6] = static_cast<uint8_t>((amps >> 24) & 0xFFu);
        out[9] = freq;
        break;
    }
    default:
        out[0] = 0x05;
        break;
    }
}

inline void send_rumble_usb02(uint16_t leftSpeed, uint16_t rightSpeed) {
    if (!is_controller_connected()) return;
    uint8_t ml = static_cast<uint8_t>(leftSpeed >> 8);
    uint8_t mr = static_cast<uint8_t>(rightSpeed >> 8);
    if (leftSpeed > 0 && ml == 0) ml = 1;
    if (rightSpeed > 0 && mr == 0) mr = 1;

    ULONGLONG now = GetTickCount64();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        bool stopping = (ml == 0 && mr == 0) && (g_last_l != 0 || g_last_r != 0);
        bool unchanged = (ml == g_last_l && mr == g_last_r);
        if (unchanged && (now - g_last_vib_ms < 150)) return;
        if (!stopping && (now - g_last_vib_ms < 20)) return;
        g_last_l = ml;
        g_last_r = mr;
        g_last_vib_ms = now;
    }

    uint8_t usb[48]{};
    usb[0]  = DS5_USB_REPORT_ID;
    usb[1]  = 0x03; // valid_flag0: compatible rumble + motor enable
    usb[3]  = mr;   // motor_right (high-freq)
    usb[4]  = ml;   // motor_left (low-freq)
    usb[39] = 0x04; // valid_flag2: modern BT rumble
    send_hid_output(usb, sizeof(usb), 3 /* ISteamInput */);

    static std::atomic<int> log_cnt{0};
    if ((ml > 0 || mr > 0) && log_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
        log_remote(BPDS_LOG_HID, "ISteamInput rumble -> DualSense L=%u R=%u", ml, mr);
    }
}

inline void __fastcall hooked_TriggerVibration(void* self, InputHandle_t handle, uint16_t leftSpeed, uint16_t rightSpeed) {
    static std::atomic<int> call_cnt{0};
    if (call_cnt.fetch_add(1, std::memory_order_relaxed) < 5) {
        log_remote(BPDS_LOG_HID, "ISteamInput::TriggerVibration(L=%u, R=%u)", leftSpeed, rightSpeed);
    }
    send_rumble_usb02(leftSpeed, rightSpeed);
    if (g_orig_trig_vib) g_orig_trig_vib(self, handle, leftSpeed, rightSpeed);
}

inline void __fastcall hooked_TriggerVibrationExtended(void* self, InputHandle_t handle, uint16_t leftSpeed, uint16_t rightSpeed, uint16_t leftTrigger, uint16_t rightTrigger) {
    static std::atomic<int> call_cnt{0};
    if (call_cnt.fetch_add(1, std::memory_order_relaxed) < 5) {
        log_remote(BPDS_LOG_HID, "ISteamInput::TriggerVibrationExtended(L=%u, R=%u, LT=%u, RT=%u)", leftSpeed, rightSpeed, leftTrigger, rightTrigger);
    }
    send_rumble_usb02(leftSpeed, rightSpeed);
    if (g_orig_trig_vib_ext) g_orig_trig_vib_ext(self, handle, leftSpeed, rightSpeed, leftTrigger, rightTrigger);
}

inline void __fastcall hooked_LegacyHapticPulse(void* self, InputHandle_t handle, int targetPad, uint16_t durationMicroSec) {
    static std::atomic<int> call_cnt{0};
    if (call_cnt.fetch_add(1, std::memory_order_relaxed) < 5) {
        log_remote(BPDS_LOG_HID, "ISteamInput::Legacy_TriggerHapticPulse(pad=%d, dur=%u)", targetPad, durationMicroSec);
    }
    if (durationMicroSec > 0) {
        uint16_t mag = static_cast<uint16_t>(std::min<uint32_t>(65535u, 16000u + durationMicroSec));
        send_rumble_usb02(targetPad == 0 ? mag : 0, targetPad == 1 ? mag : mag);
    }
    if (g_orig_legacy_haptic) g_orig_legacy_haptic(self, handle, targetPad, durationMicroSec);
}

inline void __fastcall hooked_LegacyRepeatedHaptic(void* self, InputHandle_t handle, int targetPad, uint16_t durationMicroSec, uint16_t offMicroSec, uint16_t repeat, uint32_t flags) {
    static std::atomic<int> call_cnt{0};
    if (call_cnt.fetch_add(1, std::memory_order_relaxed) < 5) {
        log_remote(BPDS_LOG_HID, "ISteamInput::Legacy_TriggerRepeatedHapticPulse(pad=%d, dur=%u, rep=%u)", targetPad, durationMicroSec, repeat);
    }
    if (durationMicroSec > 0) {
        uint16_t mag = static_cast<uint16_t>(std::min<uint32_t>(65535u, 16000u + durationMicroSec));
        send_rumble_usb02(targetPad == 0 ? mag : 0, targetPad == 1 ? mag : mag);
    }
    if (g_orig_legacy_rep_haptic) g_orig_legacy_rep_haptic(self, handle, targetPad, durationMicroSec, offMicroSec, repeat, flags);
}

inline void __fastcall hooked_TriggerSimpleHaptic(void* self, InputHandle_t handle, int pad, uint8_t duration, int8_t gain, uint8_t nGain, uint8_t flags) {
    if (is_controller_connected() && duration > 0) {
        uint16_t mag = static_cast<uint16_t>(std::min<int>(65535, 16000 + duration * 1500));
        send_rumble_usb02(pad == 0 ? mag : 0, pad == 1 ? mag : mag);
    }
    if (g_orig_simple_haptic) g_orig_simple_haptic(self, handle, pad, duration, gain, nGain, flags);
}

inline void __fastcall hooked_SetLEDColor(void* self, InputHandle_t handle, uint8_t r, uint8_t g, uint8_t b, uint32_t flags) {
    if (is_controller_connected()) {
        uint8_t usb[48]{};
        usb[0]  = DS5_USB_REPORT_ID;
        usb[2]  = 0x04; // valid_flag1: lightbar RGB
        usb[45] = r;
        usb[46] = g;
        usb[47] = b;
        send_hid_output(usb, sizeof(usb), 3);
    }
    if (g_orig_set_led) g_orig_set_led(self, handle, r, g, b, flags);
}

inline int __fastcall hooked_GetInputTypeForHandle(void* self, InputHandle_t handle) {
    int t = g_orig_get_type ? g_orig_get_type(self, handle) : 0;
    static std::atomic<int> log_cnt{0};
    if (log_cnt.fetch_add(1, std::memory_order_relaxed) < 5) {
        log_remote(BPDS_LOG_HID, "ISteamInput::GetInputTypeForHandle(0x%llx) -> %d",
                   static_cast<unsigned long long>(handle), t);
    }
    return t;
}

inline void __fastcall hooked_SetDualSenseTriggerEffect(void* self, InputHandle_t handle, const SceTriggerParam* param) {
    if (is_controller_connected() && param) {
        uint8_t usb[48]{};
        usb[0] = DS5_USB_REPORT_ID;
        if (param->triggerMask & 0x02u) { // R2
            usb[1] |= 0x04u;
            encode_sce_trigger_to_ds5_block(param->command[1], &usb[11]);
        }
        if (param->triggerMask & 0x01u) { // L2
            usb[1] |= 0x08u;
            encode_sce_trigger_to_ds5_block(param->command[0], &usb[22]);
        }
        if (usb[1] != 0) {
            send_hid_output(usb, sizeof(usb), 3);
            static std::atomic<int> log_cnt{0};
            if (log_cnt.fetch_add(1, std::memory_order_relaxed) < 10) {
                log_remote(BPDS_LOG_HID, "ISteamInput::SetDualSenseTriggerEffect(mask=0x%02x, L2.mode=%u [%02x %02x %02x], R2.mode=%u [%02x %02x %02x])",
                           param->triggerMask,
                           param->command[0].mode, param->command[0].data.raw[0], param->command[0].data.raw[1], param->command[0].data.raw[2],
                           param->command[1].mode, param->command[1].data.raw[0], param->command[1].data.raw[1], param->command[1].data.raw[2]);
            }
        }
    }
    if (g_orig_set_ds5_trigger) g_orig_set_ds5_trigger(self, handle, param);
}

inline bool patch_vtable_slot(void** vtbl, size_t slot, void* hook_fn, void** out_orig) {
    if (!vtbl || !vtbl[slot]) return false;
    if (vtbl[slot] == hook_fn) return true;
    DWORD oldp = 0;
    if (!VirtualProtect(&vtbl[slot], sizeof(void*), PAGE_READWRITE, &oldp)) return false;
    if (out_orig && !*out_orig) *out_orig = vtbl[slot];
    vtbl[slot] = hook_fn;
    DWORD dummy = 0;
    VirtualProtect(&vtbl[slot], sizeof(void*), oldp, &dummy);
    return true;
}

inline bool try_hook() {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (g_hooked) return true;
    }
    HMODULE steam = GetModuleHandleW(L"steam_api64.dll");
    if (!steam) return false;

    auto get_user = reinterpret_cast<FnGetHSteamUser>(GetProcAddress(steam, "SteamAPI_GetHSteamUser"));
    auto find_if  = reinterpret_cast<FnFindOrCreateUserIf>(GetProcAddress(steam, "SteamInternal_FindOrCreateUserInterface"));
    if (!get_user || !find_if) return false;

    HSteamUser user = get_user();
    if (user == 0) return false; // SteamAPI_Init not completed yet — retry on heartbeat

    void* iface = find_if(user, "SteamInput006");
    if (!iface) return false;

    void** vtbl = *reinterpret_cast<void***>(iface);
    if (!vtbl) return false;

    std::lock_guard<std::mutex> lk(g_mu);
    if (g_hooked) return true;

    int cnt = 0;
    cnt += patch_vtable_slot(vtbl, kSlotTriggerVibration,         reinterpret_cast<void*>(&hooked_TriggerVibration),         reinterpret_cast<void**>(&g_orig_trig_vib)) ? 1 : 0;
    cnt += patch_vtable_slot(vtbl, kSlotTriggerVibrationExtended, reinterpret_cast<void*>(&hooked_TriggerVibrationExtended), reinterpret_cast<void**>(&g_orig_trig_vib_ext)) ? 1 : 0;
    cnt += patch_vtable_slot(vtbl, kSlotTriggerSimpleHaptic,      reinterpret_cast<void*>(&hooked_TriggerSimpleHaptic),      reinterpret_cast<void**>(&g_orig_simple_haptic)) ? 1 : 0;
    cnt += patch_vtable_slot(vtbl, kSlotSetLEDColor,              reinterpret_cast<void*>(&hooked_SetLEDColor),              reinterpret_cast<void**>(&g_orig_set_led)) ? 1 : 0;
    cnt += patch_vtable_slot(vtbl, kSlotLegacyHapticPulse,        reinterpret_cast<void*>(&hooked_LegacyHapticPulse),        reinterpret_cast<void**>(&g_orig_legacy_haptic)) ? 1 : 0;
    cnt += patch_vtable_slot(vtbl, kSlotLegacyRepeatedHaptic,     reinterpret_cast<void*>(&hooked_LegacyRepeatedHaptic),     reinterpret_cast<void**>(&g_orig_legacy_rep_haptic)) ? 1 : 0;
    cnt += patch_vtable_slot(vtbl, kSlotGetInputTypeForHandle,    reinterpret_cast<void*>(&hooked_GetInputTypeForHandle),    reinterpret_cast<void**>(&g_orig_get_type)) ? 1 : 0;
    cnt += patch_vtable_slot(vtbl, kSlotSetDualSenseTrigger,      reinterpret_cast<void*>(&hooked_SetDualSenseTriggerEffect),reinterpret_cast<void**>(&g_orig_set_ds5_trigger)) ? 1 : 0;
    g_hooked = (cnt > 0);
    log_remote(BPDS_LOG_HID, "Hooked ISteamInput006 vtable (%p, %d/8 methods -> DualSense rumble/triggers/LED)", iface, cnt);
    return g_hooked;
}

} // namespace steam_input
} // namespace bpds_win
