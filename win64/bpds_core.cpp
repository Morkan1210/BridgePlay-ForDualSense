#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <setupapi.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>

#include "protocol/bpds_ipc.h"
#include "protocol/ds5_hid_protocol.h"
#include "win64/bpds_core_api.h"
#include "win64/steam_input_bridge.hpp"
#include "win64/virtual_usb_hid.hpp"
#include "win64/wasapi_virtual_device.hpp"

namespace bpds_win {

namespace {

// ---------------------------------------------------------------------------
// Global IPC & Controller State (Split Lock-Free TX Socket + Dedicated HB Socket)
// ---------------------------------------------------------------------------
std::once_flag g_wsa_once;
std::once_flag g_tx_sock_once;
std::atomic<SOCKET> g_tx_sock{INVALID_SOCKET};
sockaddr_in g_peer{};

std::mutex g_hb_mu;
SOCKET g_hb_sock = INVALID_SOCKET;
std::atomic<uint16_t> g_seq{1};

std::atomic<bool>     g_daemon_alive{false};
std::atomic<bool>     g_connected{false};
std::atomic<uint8_t>  g_transport{BPDS_TRANSPORT_NONE};
std::atomic<bool>     g_usb_audio_managed{false};
std::atomic<bool>     g_usb_direct_passthrough{false};
std::atomic<uint8_t>  g_usb_hid_tuning{0x82u}; // valid=1, preamp=2, trigRed=0
std::atomic<bool>     g_headset_plugged{false};
std::atomic<bool>     g_mic_plugged{false};
std::atomic<bool>     g_log_enabled{false};
std::atomic<uint32_t> g_log_mask{BPDS_LOG_NONE};
std::atomic<ULONGLONG> g_last_rx_ms{0};
std::atomic<int>      g_default_audio_epoch{-1};
std::atomic<uint8_t>  g_virtual_hid_mode{BPDS_VHID_AUTO};
std::atomic<bool>     g_lib_sce_pad_loaded{false};

std::mutex g_guid_mu;
GUID g_container_guid = {0xD5B70001u, 0x504Eu, 0x5900u, {0x44u, 0x53u, 0x35u, 0x41u, 0x55u, 0x44u, 0x49u, 0x4Fu}};

char g_exe_name[64]{};
uint32_t g_pid = 0;

// Tracked Raw HID handles belonging to DualSense / DualSense Edge (for non-libScePad games!)
std::mutex g_hid_handles_mu;
std::unordered_set<HANDLE> g_ds5_hid_handles;

bool is_excluded_process() {
    wchar_t path[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return true;
    const wchar_t* s1 = std::wcsrchr(path, L'\\');
    const wchar_t* s2 = std::wcsrchr(path, L'/');
    const wchar_t* base = (s1 > s2) ? s1 : s2;
    const wchar_t* name = base ? (base + 1) : path;
    static constexpr const wchar_t* kExcl[] = {
        L"winedevice.exe", L"services.exe", L"explorer.exe", L"plugplay.exe",
        L"svchost.exe", L"rpcss.exe", L"wineboot.exe", L"rundll32.exe",
        L"reg.exe", L"regedit.exe", L"cmd.exe", L"conhost.exe",
        L"start.exe", L"msiexec.exe", L"winemenubuilder.exe",
        L"steam.exe", L"steamerrorreporter.exe", L"steamwebhelper.exe",
        L"crs-handler.exe", L"crs-video.exe", L"crashpad_handler.exe",
    };
    for (const wchar_t* ex : kExcl) {
        if (_wcsicmp(name, ex) == 0) return true;
    }
    if (_wcsnicmp(name, L"PsPcSdk", 7) == 0) return true;
    return false;
}

void init_wsa_once() {
    std::call_once(g_wsa_once, []() {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
        g_peer.sin_family = AF_INET;
        g_peer.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        g_peer.sin_port = htons(BPDS_IPC_UDP_PORT);
    });
}

SOCKET get_tx_socket() {
    std::call_once(g_tx_sock_once, []() {
        init_wsa_once();
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s != INVALID_SOCKET) {
            int sndbuf = 262144;
            setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof(sndbuf));
            u_long nb = 1;
            ioctlsocket(s, FIONBIO, &nb); // permanently non-blocking; never toggled!
            g_tx_sock.store(s, std::memory_order_release);
        }
    });
    return g_tx_sock.load(std::memory_order_acquire);
}

SOCKET ensure_hb_socket_locked() {
    init_wsa_once();
    if (g_hb_sock != INVALID_SOCKET) return g_hb_sock;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s != INVALID_SOCKET) {
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb); // permanently non-blocking; uses select() timeout!
        g_hb_sock = s;
    }
    return g_hb_sock;
}

void send_udp(const void* data, int len) {
    // Completely lock-free non-blocking UDP datagram send (never contends with heartbeat!)
    SOCKET s = get_tx_socket();
    if (s == INVALID_SOCKET) return;
    sendto(s, reinterpret_cast<const char*>(data), len, 0,
           reinterpret_cast<const sockaddr*>(&g_peer), sizeof(g_peer));
}

void prune_stale_hid_handles() {
    std::lock_guard<std::mutex> lk(g_hid_handles_mu);
    for (auto it = g_ds5_hid_handles.begin(); it != g_ds5_hid_handles.end(); ) {
        DWORD flags = 0;
        if (!*it || *it == INVALID_HANDLE_VALUE || !GetHandleInformation(*it, &flags)) {
            it = g_ds5_hid_handles.erase(it);
        } else {
            ++it;
        }
    }
}

bool query_hello_sync() {
    BpdsMsgHello hi{};
    hi.hdr.magic = BPDS_IPC_MAGIC;
    hi.hdr.version = BPDS_IPC_VERSION;
    hi.hdr.type = BPDS_MSG_HELLO;
    hi.hdr.payload_size = sizeof(BpdsMsgHello) - sizeof(BpdsHeader);
    hi.hdr.seq = g_seq.fetch_add(1, std::memory_order_relaxed);
    hi.pid = g_pid;
    std::memcpy(hi.exe_name, g_exe_name, sizeof(hi.exe_name));

    BpdsMsgStatus st{};
    bool got = false;
    {
        std::lock_guard<std::mutex> lk(g_hb_mu);
        SOCKET s = ensure_hb_socket_locked();
        if (s == INVALID_SOCKET) return false;

        // Drain any stale replies on the dedicated non-blocking heartbeat socket (no ioctlsocket toggle!)
        char discard[256];
        while (recvfrom(s, discard, sizeof(discard), 0, nullptr, nullptr) > 0) {}

        sendto(s, reinterpret_cast<const char*>(&hi), sizeof(hi), 0,
               reinterpret_cast<const sockaddr*>(&g_peer), sizeof(g_peer));

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 15000; // 15 ms select timeout
        if (select(0, &rfds, nullptr, nullptr, &tv) > 0 && FD_ISSET(s, &rfds)) {
            int r = recvfrom(s, reinterpret_cast<char*>(&st), sizeof(st), 0, nullptr, nullptr);
            if (r >= static_cast<int>(sizeof(BpdsMsgStatus)) &&
                st.hdr.magic == BPDS_IPC_MAGIC && st.hdr.type == BPDS_MSG_STATUS) {
                got = true;
            }
        }
    }

    if (got) {
        g_last_rx_ms.store(GetTickCount64(), std::memory_order_relaxed);
        g_daemon_alive.store(true, std::memory_order_release);

        bool now_conn = (st.connected != 0);
        bool prev_conn = g_connected.exchange(now_conn, std::memory_order_acq_rel);
        uint8_t prev_tr = g_transport.exchange(st.transport, std::memory_order_acq_rel);
        bool prev_direct = g_usb_direct_passthrough.exchange(st.usb_direct_passthrough != 0, std::memory_order_acq_rel);
        bool now_direct = (st.usb_direct_passthrough != 0);
        g_usb_audio_managed.store(st.usb_audio_managed != 0, std::memory_order_release);
        if (st.usb_hid_tuning & 0x80u) {
            g_usb_hid_tuning.store(st.usb_hid_tuning, std::memory_order_relaxed);
        }
        g_headset_plugged.store(st.headset_plugged != 0, std::memory_order_release);
        g_mic_plugged.store(st.mic_plugged != 0, std::memory_order_release);
        g_log_enabled.store(st.log_enabled != 0, std::memory_order_relaxed);
        g_log_mask.store(st.log_category_mask, std::memory_order_relaxed);
        g_virtual_hid_mode.store(st.hdr.flags & 0x03u, std::memory_order_release);
        {
            std::lock_guard<std::mutex> glk(g_guid_mu);
            std::memcpy(&g_container_guid, st.container_guid, 16);
        }
        if (prev_tr != st.transport) {
            prune_stale_hid_handles();
            log_remote(BPDS_LOG_IPC, "Transport changed: %u -> %u (directUsb=%d)",
                       prev_tr, st.transport, now_direct ? 1 : 0);
        }
        bool prev_virt = prev_conn && !prev_direct;
        bool now_virt  = now_conn && !now_direct;
        if (prev_virt != now_virt) {
            notify_hotplug(now_virt);
        }
        int cur_audio_ep = static_cast<int>(st.hdr.reserved);
        int prev_audio_ep = g_default_audio_epoch.exchange(cur_audio_ep, std::memory_order_acq_rel);
        if (prev_audio_ep >= 0 && prev_audio_ep != cur_audio_ep) {
            // Run COM notification on a short MTA worker so heartbeat thread never blocks
            std::thread([]() {
                HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                notify_default_output_changed();
                if (SUCCEEDED(co)) CoUninitialize();
            }).detach();
        }
    } else if (GetTickCount64() - g_last_rx_ms.load(std::memory_order_relaxed) > 2500) {
        g_daemon_alive.store(false, std::memory_order_release);
        bool prev_virt = g_connected.exchange(false, std::memory_order_acq_rel) &&
                         !g_usb_direct_passthrough.exchange(false, std::memory_order_acq_rel);
        if (prev_virt) {
            notify_hotplug(false);
        }
    }
    return got;
}

void send_hid_output_udp(const void* data, size_t len, uint8_t source_api) {
    if (!data || len < DS5_USB_REPORT_SIZE) return;
    BpdsMsgHidOutput msg{};
    msg.hdr.magic = BPDS_IPC_MAGIC;
    msg.hdr.version = BPDS_IPC_VERSION;
    msg.hdr.type = BPDS_MSG_HID_OUTPUT;
    msg.hdr.payload_size = sizeof(BpdsMsgHidOutput) - sizeof(BpdsHeader);
    msg.hdr.seq = g_seq.fetch_add(1, std::memory_order_relaxed);
    msg.report_id = reinterpret_cast<const uint8_t*>(data)[0];
    msg.report_len = static_cast<uint8_t>(std::min<size_t>(len, sizeof(msg.data)));
    msg.source_api = source_api;
    std::memcpy(msg.data, data, msg.report_len);
    send_udp(&msg, sizeof(msg));
}

// ---------------------------------------------------------------------------
// PE IAT Patcher
// ---------------------------------------------------------------------------
bool patch_iat(HMODULE mod, const char* dll_name, const char* func_name, void* hook_fn, void** out_orig) {
    if (!mod) return false;
    auto* base = reinterpret_cast<uint8_t*>(mod);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const auto& imp = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp.VirtualAddress == 0 || imp.Size == 0) return false;

    bool patched = false;
    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + imp.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char* mname = reinterpret_cast<const char*>(base + desc->Name);
        if (dll_name && _stricmp(mname, dll_name) != 0) continue;
        auto* orig_t = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* iat_t = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
        for (; orig_t->u1.AddressOfData != 0; ++orig_t, ++iat_t) {
            if (IMAGE_SNAP_BY_ORDINAL64(orig_t->u1.Ordinal)) continue;
            auto* ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + orig_t->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(ibn->Name), func_name) != 0) continue;
            void* cur = reinterpret_cast<void*>(iat_t->u1.Function);
            if (cur == hook_fn) { patched = true; continue; }
            if (out_orig && !*out_orig) *out_orig = cur;
            DWORD oldp = 0;
            if (VirtualProtect(&iat_t->u1.Function, sizeof(ULONGLONG), PAGE_READWRITE, &oldp)) {
                iat_t->u1.Function = reinterpret_cast<ULONGLONG>(hook_fn);
                DWORD dummy = 0;
                VirtualProtect(&iat_t->u1.Function, sizeof(ULONGLONG), oldp, &dummy);
                patched = true;
            }
        }
    }
    return patched;
}

bool patch_iat_ordinal(HMODULE mod, const char* dll_name, uint16_t ordinal, void* hook_fn, void** out_orig) {
    if (!mod || !dll_name) return false;
    auto* base = reinterpret_cast<uint8_t*>(mod);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    const auto& imp = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp.VirtualAddress == 0 || imp.Size == 0) return false;

    bool patched = false;
    auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + imp.VirtualAddress);
    for (; desc->Name != 0; ++desc) {
        const char* mname = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(mname, dll_name) != 0) continue;
        auto* orig_t = reinterpret_cast<IMAGE_THUNK_DATA64*>(
            base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* iat_t = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
        for (; orig_t->u1.AddressOfData != 0; ++orig_t, ++iat_t) {
            if (!IMAGE_SNAP_BY_ORDINAL64(orig_t->u1.Ordinal)) continue;
            if (IMAGE_ORDINAL64(orig_t->u1.Ordinal) != ordinal) continue;
            void* cur = reinterpret_cast<void*>(iat_t->u1.Function);
            if (cur == hook_fn) { patched = true; continue; }
            if (out_orig && !*out_orig) *out_orig = cur;
            DWORD oldp = 0;
            if (VirtualProtect(&iat_t->u1.Function, sizeof(ULONGLONG), PAGE_READWRITE, &oldp)) {
                iat_t->u1.Function = reinterpret_cast<ULONGLONG>(hook_fn);
                DWORD dummy = 0;
                VirtualProtect(&iat_t->u1.Function, sizeof(ULONGLONG), oldp, &dummy);
                patched = true;
            }
        }
    }
    return patched;
}

// ---------------------------------------------------------------------------
// Sony libScePad.dll + Raw HID WriteFile Hooks
// ---------------------------------------------------------------------------
using FnWriteFile = BOOL(WINAPI*)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
using FnScePadIsSupportedAudioFunction = BOOL(*)(int32_t);
using FnScePadGetContainerIdInfo = int32_t(*)(int32_t, void*);
using FnScePadSetAudioOutPath = int32_t(*)(int32_t, uint32_t);
using FnScePadSetVolumeGain = int32_t(*)(int32_t, const uint8_t*);
using FnScePadGetJackState = int32_t(*)(int32_t, void*);
using FnScePadGetControllerBusType = int32_t(*)(int32_t, int32_t*);
using FnGetProcAddress = FARPROC(WINAPI*)(HMODULE, LPCSTR);

using FnCloseHandle = BOOL(WINAPI*)(HANDLE);
FnWriteFile g_orig_scepad_writefile = nullptr;
FnWriteFile g_orig_exe_writefile = nullptr;
FnCloseHandle g_orig_close_handle = nullptr;
FnScePadIsSupportedAudioFunction g_orig_is_audio = nullptr;
FnScePadGetContainerIdInfo g_orig_get_container_id = nullptr;
FnScePadSetAudioOutPath g_orig_set_audio_out_path = nullptr;
FnScePadSetVolumeGain g_orig_set_volume_gain = nullptr;
FnScePadGetJackState g_orig_get_jack_state = nullptr;
FnScePadGetControllerBusType g_orig_get_bus_type = nullptr;
FnGetProcAddress g_orig_get_proc_address = nullptr;

bool is_dualsense_output_report(const void* buf, DWORD len) {
    if (!buf) return false;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(buf);
    return (len == DS5_BT_REPORT_31_SIZE && p[0] == DS5_BT_REPORT_31_ID) ||
           (len == DS5_USB_REPORT_SIZE && p[0] == DS5_USB_REPORT_ID);
}

// Inline 0-hop patch for wired USB 0x02 (48B) reports: ensures speaker/haptics are unmuted,
// audio routing + preamp + full trigger power are applied, and writes straight to Wine's physical USB HID handle!
void patch_usb02_inline(uint8_t out48[DS5_USB_REPORT_SIZE], const void* src_buf) {
    std::memcpy(out48, src_buf, DS5_USB_REPORT_SIZE);
    uint8_t tuning = g_usb_hid_tuning.load(std::memory_order_relaxed);
    uint8_t preamp = (tuning & 0x07u);
    uint8_t trig_red = (tuning >> 4) & 0x07u;
    uint8_t path = g_headset_plugged.load(std::memory_order_relaxed)
                       ? DS5_AUDIO_PATH_HEADSET
                       : DS5_AUDIO_PATH_SPEAKER;
    ds5_apply_audio_preamp_47(out48 + 1, path, 100u, 0x7Fu, preamp, trig_red,
                              false /* keep USB mic enabled */, true /* keep voice-coil audio haptics */);
}

BOOL WINAPI hooked_CloseHandle(HANDLE hObject) {
    if (VirtualUsbHid::instance().close_virtual_handle(hObject)) {
        return TRUE;
    }
    if (hObject && hObject != INVALID_HANDLE_VALUE) {
        std::lock_guard<std::mutex> lk(g_hid_handles_mu);
        g_ds5_hid_handles.erase(hObject);
    }
    return g_orig_close_handle ? g_orig_close_handle(hObject) : CloseHandle(hObject);
}

BOOL WINAPI hooked_ScePadWriteFile(
    HANDLE hFile, LPCVOID lpBuffer, DWORD nBytes, LPDWORD lpWritten, LPOVERLAPPED lpOv)
{
    if (g_connected.load(std::memory_order_acquire) && is_dualsense_output_report(lpBuffer, nBytes)) {
        const auto* bytes = reinterpret_cast<const uint8_t*>(lpBuffer);
        // Zero-hop wired USB passthrough: patch preamp/trigger-reduction inline and write directly to USB HID!
        if (g_usb_direct_passthrough.load(std::memory_order_acquire) &&
            nBytes == DS5_USB_REPORT_SIZE && bytes[0] == DS5_USB_REPORT_ID) {
            uint8_t patched[DS5_USB_REPORT_SIZE];
            patch_usb02_inline(patched, lpBuffer);
            static std::atomic<bool> logged_direct{false};
            if (!logged_direct.exchange(true, std::memory_order_relaxed)) {
                log_remote(BPDS_LOG_USB, "Direct 0-hop USB HID 0x02 active (inline preamp=%u)", patched[38]);
            }
            return g_orig_scepad_writefile
                       ? g_orig_scepad_writefile(hFile, patched, nBytes, lpWritten, lpOv)
                       : WriteFile(hFile, patched, nBytes, lpWritten, lpOv);
        }
        send_hid_output_udp(lpBuffer, nBytes, 1 /* libScePad */);
        if (lpWritten) *lpWritten = nBytes;
        if (lpOv) {
            lpOv->Internal = 0;
            lpOv->InternalHigh = nBytes;
            if (lpOv->hEvent) SetEvent(lpOv->hEvent);
        }
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    return g_orig_scepad_writefile
               ? g_orig_scepad_writefile(hFile, lpBuffer, nBytes, lpWritten, lpOv)
               : WriteFile(hFile, lpBuffer, nBytes, lpWritten, lpOv);
}

BOOL WINAPI hooked_GenericWriteFile(
    HANDLE hFile, LPCVOID lpBuffer, DWORD nBytes, LPDWORD lpWritten, LPOVERLAPPED lpOv)
{
    if (VirtualUsbHid::instance().is_virtual_handle(hFile)) {
        return VirtualUsbHid::instance().write_output(hFile, lpBuffer, nBytes, lpWritten, lpOv);
    }
    if (g_connected.load(std::memory_order_acquire) &&
        is_dualsense_output_report(lpBuffer, nBytes) &&
        GetFileType(hFile) != FILE_TYPE_DISK) {
        bool is_ds5_handle = false;
        {
            std::lock_guard<std::mutex> lk(g_hid_handles_mu);
            is_ds5_handle = (g_ds5_hid_handles.find(hFile) != g_ds5_hid_handles.end());
        }
        if (is_ds5_handle) {
            const auto* bytes = reinterpret_cast<const uint8_t*>(lpBuffer);
            if (g_usb_direct_passthrough.load(std::memory_order_acquire) &&
                nBytes == DS5_USB_REPORT_SIZE && bytes[0] == DS5_USB_REPORT_ID) {
                uint8_t patched[DS5_USB_REPORT_SIZE];
                patch_usb02_inline(patched, lpBuffer);
                return g_orig_exe_writefile
                           ? g_orig_exe_writefile(hFile, patched, nBytes, lpWritten, lpOv)
                           : WriteFile(hFile, patched, nBytes, lpWritten, lpOv);
            }
            send_hid_output_udp(lpBuffer, nBytes, 2 /* Raw HID WriteFile */);
            if (lpWritten) *lpWritten = nBytes;
            if (lpOv) {
                lpOv->Internal = 0;
                lpOv->InternalHigh = nBytes;
                if (lpOv->hEvent) SetEvent(lpOv->hEvent);
            }
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
    }
    return g_orig_exe_writefile
               ? g_orig_exe_writefile(hFile, lpBuffer, nBytes, lpWritten, lpOv)
               : WriteFile(hFile, lpBuffer, nBytes, lpWritten, lpOv);
}

// ---------------------------------------------------------------------------
// 14-byte x86_64 absolute jump inline detour (FF 25 00 00 00 00 <abs64>)
// Hooks libScePad.dll exports directly so calls are caught EVEN IF the game
// resolved GetProcAddress(libScePad, ...) BEFORE hid.dll loaded bpds_core!
// ---------------------------------------------------------------------------
bool patch_inline_jmp64(void* target, void* detour) {
    if (!target || !detour) return false;
    uint8_t stub[14];
    stub[0] = 0xFFu;
    stub[1] = 0x25u;
    stub[2] = 0x00u;
    stub[3] = 0x00u;
    stub[4] = 0x00u;
    stub[5] = 0x00u;
    uint64_t addr = reinterpret_cast<uint64_t>(detour);
    std::memcpy(stub + 6, &addr, 8);

    DWORD oldp = 0;
    if (!VirtualProtect(target, sizeof(stub), PAGE_EXECUTE_READWRITE, &oldp)) {
        return false;
    }
    std::memcpy(target, stub, sizeof(stub));
    DWORD dummy = 0;
    VirtualProtect(target, sizeof(stub), oldp, &dummy);
    FlushInstructionCache(GetCurrentProcess(), target, sizeof(stub));
    return true;
}

BOOL hooked_scePadIsSupportedAudioFunction(int32_t handle) {
    if (g_connected.load(std::memory_order_acquire)) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            log_remote(BPDS_LOG_SCEPAD, "scePadIsSupportedAudioFunction(%d) -> TRUE", handle);
        }
        return TRUE;
    }
    return FALSE;
}

int32_t hooked_scePadGetContainerIdInformation(int32_t handle, void* pInfo) {
    if (g_connected.load(std::memory_order_acquire) && pInfo) {
        GUID g{};
        get_container_guid(&g);
        wchar_t wstr[64]{};
        std::swprintf(wstr, 64, L"{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                      g.Data1, g.Data2, g.Data3,
                      g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
                      g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
        auto* len_out = reinterpret_cast<uint32_t*>(pInfo);
        auto* str_out = reinterpret_cast<wchar_t*>(reinterpret_cast<uint8_t*>(pInfo) + 4);
        std::memset(str_out, 0, 128);
        size_t n = std::wcslen(wstr) + 1;
        std::memcpy(str_out, wstr, n * sizeof(wchar_t));
        *len_out = static_cast<uint32_t>(n);
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            log_remote(BPDS_LOG_SCEPAD, "scePadGetContainerIdInformation(%d) -> %ls", handle, wstr);
        }
        return 0;
    }
    return -1;
}

int32_t hooked_scePadSetAudioOutPath(int32_t handle, uint32_t path) {
    send_audio_ctrl(static_cast<uint8_t>(path), 0xFF, 0xFF, 0xFF);
    log_remote(BPDS_LOG_SCEPAD, "scePadSetAudioOutPath(%d, path=%u)", handle, path);
    return g_connected.load(std::memory_order_acquire) ? 0 : -1;
}

int32_t hooked_scePadSetVolumeGain(int32_t handle, const uint8_t* pGain) {
    if (pGain) {
        send_audio_ctrl(3, pGain[0], pGain[1], pGain[3]);
        log_remote(BPDS_LOG_SCEPAD, "scePadSetVolumeGain(%d, spk=%u hp=%u hap=%u)", handle, pGain[0], pGain[1], pGain[3]);
    }
    return g_connected.load(std::memory_order_acquire) ? 0 : -1;
}

int32_t hooked_scePadGetJackState(int32_t handle, void* pJackState) {
    if (g_connected.load(std::memory_order_acquire)) {
        if (pJackState) {
            std::memset(pJackState, 0, 16);
            auto* j = reinterpret_cast<uint32_t*>(pJackState);
            j[0] = g_headset_plugged.load(std::memory_order_relaxed) ? 1u : 0u;
            j[1] = g_mic_plugged.load(std::memory_order_relaxed) ? 1u : 0u;
        }
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            log_remote(BPDS_LOG_SCEPAD, "scePadGetJackState(%d) -> hp=%d mic=%d",
                       handle, g_headset_plugged.load() ? 1 : 0, g_mic_plugged.load() ? 1 : 0);
        }
        return 0;
    }
    return -1;
}

int32_t hooked_scePadGetControllerBusType(int32_t handle, int32_t* pBusType) {
    if (g_connected.load(std::memory_order_acquire)) {
        if (pBusType) *pBusType = 1; // SCE_PAD_BUS_TYPE_USB (enables full speaker/haptics UI over USB & BT!)
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            log_remote(BPDS_LOG_SCEPAD, "scePadGetControllerBusType(%d) -> 1 (USB-capable)", handle);
        }
        return 0;
    }
    return -1;
}

void hook_lib_sce_pad(HMODULE mod) {
    if (!mod) return;
    g_lib_sce_pad_loaded.store(true, std::memory_order_release);
    static std::mutex mu;
    static std::unordered_set<HMODULE> done;
    std::lock_guard<std::mutex> lk(mu);
    if (!done.insert(mod).second) return;
    bool ok = patch_iat(mod, nullptr, "WriteFile",
                        reinterpret_cast<void*>(&hooked_ScePadWriteFile),
                        reinterpret_cast<void**>(&g_orig_scepad_writefile));

    auto inline_hook_export = [&](const char* name, void* detour) -> bool {
        FARPROC p = g_orig_get_proc_address ? g_orig_get_proc_address(mod, name) : GetProcAddress(mod, name);
        return p ? patch_inline_jmp64(reinterpret_cast<void*>(p), detour) : false;
    };
    int hooked = 0;
    hooked += inline_hook_export("scePadIsSupportedAudioFunction", reinterpret_cast<void*>(&hooked_scePadIsSupportedAudioFunction)) ? 1 : 0;
    hooked += inline_hook_export("scePadGetContainerIdInformation", reinterpret_cast<void*>(&hooked_scePadGetContainerIdInformation)) ? 1 : 0;
    hooked += inline_hook_export("scePadSetAudioOutPath", reinterpret_cast<void*>(&hooked_scePadSetAudioOutPath)) ? 1 : 0;
    hooked += inline_hook_export("scePadSetVolumeGain", reinterpret_cast<void*>(&hooked_scePadSetVolumeGain)) ? 1 : 0;
    hooked += inline_hook_export("scePadGetJackState", reinterpret_cast<void*>(&hooked_scePadGetJackState)) ? 1 : 0;
    hooked += inline_hook_export("scePadGetControllerBusType", reinterpret_cast<void*>(&hooked_scePadGetControllerBusType)) ? 1 : 0;

    log_remote(BPDS_LOG_SCEPAD, "Patched libScePad.dll (%p) WriteFile=%s inlineExports=%d/6",
               mod, ok ? "OK" : "NOT_FOUND", hooked);
}

bool is_module_name(HMODULE mod, const wchar_t* target) {
    if (!mod) return false;
    wchar_t path[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(mod, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    const wchar_t* s1 = std::wcsrchr(path, L'\\');
    const wchar_t* s2 = std::wcsrchr(path, L'/');
    const wchar_t* b = (s1 > s2) ? s1 : s2;
    return _wcsicmp(b ? (b + 1) : path, target) == 0;
}

FARPROC WINAPI hooked_GetProcAddress(HMODULE hMod, LPCSTR lpProcName) {
    FARPROC orig = g_orig_get_proc_address
                       ? g_orig_get_proc_address(hMod, lpProcName)
                       : GetProcAddress(hMod, lpProcName);
    if (!orig || !lpProcName || reinterpret_cast<uintptr_t>(lpProcName) <= 0xFFFFu) return orig;

    if (is_module_name(hMod, L"libScePad.dll")) {
        hook_lib_sce_pad(hMod);
        if (std::strcmp(lpProcName, "scePadIsSupportedAudioFunction") == 0) {
            if (!g_orig_is_audio) g_orig_is_audio = reinterpret_cast<FnScePadIsSupportedAudioFunction>(orig);
            return reinterpret_cast<FARPROC>(&hooked_scePadIsSupportedAudioFunction);
        }
        if (std::strcmp(lpProcName, "scePadGetContainerIdInformation") == 0) {
            if (!g_orig_get_container_id) g_orig_get_container_id = reinterpret_cast<FnScePadGetContainerIdInfo>(orig);
            return reinterpret_cast<FARPROC>(&hooked_scePadGetContainerIdInformation);
        }
        if (std::strcmp(lpProcName, "scePadSetAudioOutPath") == 0) {
            if (!g_orig_set_audio_out_path) g_orig_set_audio_out_path = reinterpret_cast<FnScePadSetAudioOutPath>(orig);
            return reinterpret_cast<FARPROC>(&hooked_scePadSetAudioOutPath);
        }
        if (std::strcmp(lpProcName, "scePadSetVolumeGain") == 0) {
            if (!g_orig_set_volume_gain) g_orig_set_volume_gain = reinterpret_cast<FnScePadSetVolumeGain>(orig);
            return reinterpret_cast<FARPROC>(&hooked_scePadSetVolumeGain);
        }
        if (std::strcmp(lpProcName, "scePadGetJackState") == 0) {
            if (!g_orig_get_jack_state) g_orig_get_jack_state = reinterpret_cast<FnScePadGetJackState>(orig);
            return reinterpret_cast<FARPROC>(&hooked_scePadGetJackState);
        }
        if (std::strcmp(lpProcName, "scePadGetControllerBusType") == 0) {
            if (!g_orig_get_bus_type) g_orig_get_bus_type = reinterpret_cast<FnScePadGetControllerBusType>(orig);
            return reinterpret_cast<FARPROC>(&hooked_scePadGetControllerBusType);
        }
    }
    return orig;
}

// ---------------------------------------------------------------------------
// COM CoCreateInstance / CoCreateInstanceEx Hooks (wraps IMMDeviceEnumerator
// even when Wine COM loads C:\windows\system32\mmdevapi.dll by absolute path!)
// ---------------------------------------------------------------------------
using FnCoCreateInstance   = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
using FnCoCreateInstanceEx = HRESULT(WINAPI*)(REFCLSID, IUnknown*, DWORD, COSERVERINFO*, DWORD, MULTI_QI*);

FnCoCreateInstance   g_orig_cocreate = nullptr;
FnCoCreateInstanceEx g_orig_cocreate_ex = nullptr;

inline constexpr GUID kClsidMMDeviceEnumerator = {0xBCDE0395u, 0xE52Fu, 0x467Cu, {0x8Eu, 0x3Du, 0xC4u, 0x57u, 0x92u, 0x91u, 0x69u, 0x2Eu}};

HRESULT WINAPI hooked_CoCreateInstance(
    REFCLSID rclsid, LPUNKNOWN pUnkOuter, DWORD dwClsContext, REFIID riid, LPVOID* ppv)
{
    HRESULT hr = g_orig_cocreate
                     ? g_orig_cocreate(rclsid, pUnkOuter, dwClsContext, riid, ppv)
                     : CoCreateInstance(rclsid, pUnkOuter, dwClsContext, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv && pUnkOuter == nullptr &&
        IsEqualGUID(rclsid, kClsidMMDeviceEnumerator) &&
        (IsEqualGUID(riid, kIidIMMDeviceEnumerator) || IsEqualGUID(riid, IID_IUnknown))) {
        auto* real_e = reinterpret_cast<IMMDeviceEnumerator*>(*ppv);
        *ppv = static_cast<IMMDeviceEnumerator*>(new WrappedMMDeviceEnumerator(real_e));
        static std::atomic<uint32_t> wrap_cnt{0};
        uint32_t n = wrap_cnt.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1 || (n % 200) == 0) {
            log_remote(BPDS_LOG_WASAPI, "Wrapped MMDeviceEnumerator (%p) via CoCreateInstance IAT (count=%u)", real_e, n);
        }
    }
    return hr;
}

HRESULT WINAPI hooked_CoCreateInstanceEx(
    REFCLSID rclsid, IUnknown* pUnkOuter, DWORD dwClsContext,
    COSERVERINFO* pServerInfo, DWORD dwCount, MULTI_QI* pResults)
{
    HRESULT hr = g_orig_cocreate_ex
                     ? g_orig_cocreate_ex(rclsid, pUnkOuter, dwClsContext, pServerInfo, dwCount, pResults)
                     : CoCreateInstanceEx(rclsid, pUnkOuter, dwClsContext, pServerInfo, dwCount, pResults);
    if (SUCCEEDED(hr) && pUnkOuter == nullptr && pResults && IsEqualGUID(rclsid, kClsidMMDeviceEnumerator)) {
        for (DWORD i = 0; i < dwCount; ++i) {
            if (SUCCEEDED(pResults[i].hr) && pResults[i].pItf && pResults[i].pIID &&
                (IsEqualGUID(*pResults[i].pIID, kIidIMMDeviceEnumerator) || IsEqualGUID(*pResults[i].pIID, IID_IUnknown))) {
                auto* real_e = reinterpret_cast<IMMDeviceEnumerator*>(pResults[i].pItf);
                pResults[i].pItf = static_cast<IMMDeviceEnumerator*>(new WrappedMMDeviceEnumerator(real_e));
                log_remote(BPDS_LOG_WASAPI, "Wrapped MMDeviceEnumerator (%p) via CoCreateInstanceEx IAT", real_e);
            }
        }
    }
    return hr;
}

bool is_system_dll_path(const wchar_t* full_path) {
    if (!full_path) return true;
    wchar_t lower[MAX_PATH]{};
    size_t i = 0;
    for (; full_path[i] && i + 1 < MAX_PATH; ++i) {
        wchar_t c = full_path[i];
        lower[i] = (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
    }
    return std::wcsstr(lower, L"\\windows\\system32\\") != nullptr ||
           std::wcsstr(lower, L"\\windows\\syswow64\\") != nullptr;
}

// ---------------------------------------------------------------------------
// v1.1 Virtual USB DualSense Raw HID IAT Hooks (SetupAPI + File I/O)
// ---------------------------------------------------------------------------
using FnSetupDiGetClassDevsW = HDEVINFO(WINAPI*)(const GUID*, PCWSTR, HWND, DWORD);
using FnSetupDiGetClassDevsA = HDEVINFO(WINAPI*)(const GUID*, PCSTR, HWND, DWORD);
using FnSetupDiEnumDeviceInterfaces = BOOL(WINAPI*)(HDEVINFO, PSP_DEVINFO_DATA, const GUID*, DWORD, PSP_DEVICE_INTERFACE_DATA);
using FnSetupDiGetDeviceInterfaceDetailW = BOOL(WINAPI*)(HDEVINFO, PSP_DEVICE_INTERFACE_DATA, PSP_DEVICE_INTERFACE_DETAIL_DATA_W, DWORD, PDWORD, PSP_DEVINFO_DATA);
using FnSetupDiGetDeviceInterfaceDetailA = BOOL(WINAPI*)(HDEVINFO, PSP_DEVICE_INTERFACE_DATA, PSP_DEVICE_INTERFACE_DETAIL_DATA_A, DWORD, PDWORD, PSP_DEVINFO_DATA);
using FnSetupDiGetDevicePropertyW = BOOL(WINAPI*)(HDEVINFO, PSP_DEVINFO_DATA, const void*, ULONG*, PBYTE, DWORD, PDWORD, DWORD);
using FnSetupDiGetDeviceInstanceIdW = BOOL(WINAPI*)(HDEVINFO, PSP_DEVINFO_DATA, PWSTR, DWORD, PDWORD);
using FnSetupDiGetDeviceRegistryPropertyW = BOOL(WINAPI*)(HDEVINFO, PSP_DEVINFO_DATA, DWORD, PDWORD, PBYTE, DWORD, PDWORD);
using FnSetupDiDestroyDeviceInfoList = BOOL(WINAPI*)(HDEVINFO);
using FnCreateFileW = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using FnCreateFileA = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using FnReadFile = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using FnGetOverlappedResult = BOOL(WINAPI*)(HANDLE, LPOVERLAPPED, LPDWORD, BOOL);
using FnCancelIo = BOOL(WINAPI*)(HANDLE);
using FnCancelIoEx = BOOL(WINAPI*)(HANDLE, LPOVERLAPPED);

FnSetupDiGetClassDevsW             g_orig_setupdi_get_class_devs_w = nullptr;
FnSetupDiGetClassDevsA             g_orig_setupdi_get_class_devs_a = nullptr;
FnSetupDiEnumDeviceInterfaces      g_orig_setupdi_enum_if = nullptr;
FnSetupDiGetDeviceInterfaceDetailW g_orig_setupdi_detail_w = nullptr;
FnSetupDiGetDeviceInterfaceDetailA g_orig_setupdi_detail_a = nullptr;
FnSetupDiGetDevicePropertyW        g_orig_setupdi_get_prop_w = nullptr;
FnSetupDiGetDeviceInstanceIdW      g_orig_setupdi_get_inst_id_w = nullptr;
FnSetupDiGetDeviceRegistryPropertyW g_orig_setupdi_get_reg_prop_w = nullptr;
FnSetupDiDestroyDeviceInfoList     g_orig_setupdi_destroy = nullptr;
FnCreateFileW                      g_orig_create_file_w = nullptr;
FnCreateFileA                      g_orig_create_file_a = nullptr;
FnReadFile                         g_orig_read_file = nullptr;
FnGetOverlappedResult              g_orig_get_overlapped = nullptr;
FnCancelIo                         g_orig_cancel_io = nullptr;
FnCancelIoEx                       g_orig_cancel_io_ex = nullptr;

using FnSetupDiEnumDeviceInfo = BOOL(WINAPI*)(HDEVINFO, DWORD, PSP_DEVINFO_DATA);
using FnDirectInput8Create = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, void*);
using FnRegisterRawInputDevices = BOOL(WINAPI*)(const RAWINPUTDEVICE*, UINT, UINT);
using FnXInputGetState = DWORD(WINAPI*)(DWORD, void*);
using FnRoGetActivationFactory = HRESULT(WINAPI*)(void*, REFIID, void**);
using FnWindowsGetStringRawBuffer = const wchar_t*(WINAPI*)(void*, uint32_t*);
FnSetupDiEnumDeviceInfo            g_orig_setupdi_enum_dev_info = nullptr;
FnDirectInput8Create               g_orig_dinput8_create = nullptr;
FnRegisterRawInputDevices          g_orig_reg_raw_input = nullptr;
FnXInputGetState                   g_orig_xinput_get_state = nullptr;
FnRoGetActivationFactory           g_orig_ro_get_act_factory = nullptr;

DWORD WINAPI hooked_XInputGetState(DWORD dwUserIndex, void* pState) {
    DWORD rc = g_orig_xinput_get_state ? g_orig_xinput_get_state(dwUserIndex, pState) : ERROR_DEVICE_NOT_CONNECTED;
    static std::atomic<int> log_cnt{0};
    if (dwUserIndex == 0 && log_cnt.fetch_add(1, std::memory_order_relaxed) < 3) {
        log_remote(BPDS_LOG_HID, "XInputGetState(idx=0) -> rc=%lu", static_cast<unsigned long>(rc));
    }
    return rc;
}

HRESULT WINAPI hooked_RoGetActivationFactory(void* activatableClassId, REFIID iid, void** factory) {
    HRESULT hr = g_orig_ro_get_act_factory ? g_orig_ro_get_act_factory(activatableClassId, iid, factory) : E_FAIL;
    const wchar_t* cname = L"?";
    if (HMODULE m = GetModuleHandleW(L"api-ms-win-core-winrt-string-l1-1-0.dll")) {
        auto fn = reinterpret_cast<FnWindowsGetStringRawBuffer>(GetProcAddress(m, "WindowsGetStringRawBuffer"));
        if (fn && activatableClassId) {
            uint32_t len = 0;
            const wchar_t* s = fn(activatableClassId, &len);
            if (s) cname = s;
        }
    }
    log_remote(BPDS_LOG_HID, "RoGetActivationFactory(%ls) -> hr=0x%08lx", cname, static_cast<unsigned long>(hr));
    return hr;
}

HDEVINFO WINAPI hooked_SetupDiGetClassDevsW(const GUID* ClassGuid, PCWSTR Enumerator, HWND hwndParent, DWORD Flags) {
    HDEVINFO h = g_orig_setupdi_get_class_devs_w
                     ? g_orig_setupdi_get_class_devs_w(ClassGuid, Enumerator, hwndParent, Flags)
                     : SetupDiGetClassDevsW(ClassGuid, Enumerator, hwndParent, Flags);
    VirtualUsbHid::instance().track_hdevinfo(h, ClassGuid);
    static std::atomic<int> log_cnt{0};
    if (log_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
        log_remote(BPDS_LOG_HID, "SetupDiGetClassDevsW(guid=%08lx, enum=%ls, flags=0x%lx) -> %p",
                   ClassGuid ? static_cast<unsigned long>(ClassGuid->Data1) : 0ul,
                   Enumerator ? Enumerator : L"null",
                   static_cast<unsigned long>(Flags), h);
    }
    return h;
}

BOOL WINAPI hooked_SetupDiEnumDeviceInfo(HDEVINFO DeviceInfoSet, DWORD MemberIndex, PSP_DEVINFO_DATA DeviceInfoData) {
    BOOL ok = g_orig_setupdi_enum_dev_info
                  ? g_orig_setupdi_enum_dev_info(DeviceInfoSet, MemberIndex, DeviceInfoData)
                  : SetupDiEnumDeviceInfo(DeviceInfoSet, MemberIndex, DeviceInfoData);
    static std::atomic<int> log_cnt{0};
    if (MemberIndex == 0 && log_cnt.fetch_add(1, std::memory_order_relaxed) < 6) {
        log_remote(BPDS_LOG_HID, "SetupDiEnumDeviceInfo(%p, idx=0) -> %d", DeviceInfoSet, ok ? 1 : 0);
    }
    return ok;
}

HRESULT WINAPI hooked_DirectInput8Create(HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID* ppvOut, void* punkOuter) {
    HRESULT hr = g_orig_dinput8_create ? g_orig_dinput8_create(hinst, dwVersion, riidltf, ppvOut, punkOuter) : E_FAIL;
    log_remote(BPDS_LOG_HID, "DirectInput8Create(ver=0x%lx) -> hr=0x%08lx", static_cast<unsigned long>(dwVersion), static_cast<unsigned long>(hr));
    return hr;
}

BOOL WINAPI hooked_RegisterRawInputDevices(const RAWINPUTDEVICE* pRawInputDevices, UINT uiNumDevices, UINT cbSize) {
    BOOL ok = g_orig_reg_raw_input
                  ? g_orig_reg_raw_input(pRawInputDevices, uiNumDevices, cbSize)
                  : RegisterRawInputDevices(pRawInputDevices, uiNumDevices, cbSize);
    for (UINT i = 0; i < uiNumDevices && i < 8 && pRawInputDevices; ++i) {
        log_remote(BPDS_LOG_HID, "RegisterRawInputDevices[%u]: UP=0x%04x U=0x%04x flags=0x%lx -> %d",
                   i, pRawInputDevices[i].usUsagePage, pRawInputDevices[i].usUsage,
                   static_cast<unsigned long>(pRawInputDevices[i].dwFlags), ok ? 1 : 0);
    }
    return ok;
}

HDEVINFO WINAPI hooked_SetupDiGetClassDevsA(const GUID* ClassGuid, PCSTR Enumerator, HWND hwndParent, DWORD Flags) {
    HDEVINFO h = g_orig_setupdi_get_class_devs_a
                     ? g_orig_setupdi_get_class_devs_a(ClassGuid, Enumerator, hwndParent, Flags)
                     : SetupDiGetClassDevsA(ClassGuid, Enumerator, hwndParent, Flags);
    VirtualUsbHid::instance().track_hdevinfo(h, ClassGuid);
    return h;
}

BOOL WINAPI hooked_SetupDiDestroyDeviceInfoList(HDEVINFO DeviceInfoSet) {
    VirtualUsbHid::instance().untrack_hdevinfo(DeviceInfoSet);
    return g_orig_setupdi_destroy
               ? g_orig_setupdi_destroy(DeviceInfoSet)
               : SetupDiDestroyDeviceInfoList(DeviceInfoSet);
}

BOOL WINAPI hooked_SetupDiEnumDeviceInterfaces(
    HDEVINFO DeviceInfoSet, PSP_DEVINFO_DATA DeviceInfoData, const GUID* InterfaceClassGuid,
    DWORD MemberIndex, PSP_DEVICE_INTERFACE_DATA DeviceInterfaceData)
{
    auto call_orig = [&](DWORD idx) -> BOOL {
        return g_orig_setupdi_enum_if
                   ? g_orig_setupdi_enum_if(DeviceInfoSet, DeviceInfoData, InterfaceClassGuid, idx, DeviceInterfaceData)
                   : SetupDiEnumDeviceInterfaces(DeviceInfoSet, DeviceInfoData, InterfaceClassGuid, idx, DeviceInterfaceData);
    };

    if (!InterfaceClassGuid || !IsEqualGUID(*InterfaceClassGuid, kGuidDevInterfaceHid) ||
        !VirtualUsbHid::instance().is_active()) {
        return call_orig(MemberIndex);
    }

    VirtualEnumState st{};
    if (!VirtualUsbHid::instance().get_enum_state(DeviceInfoSet, &st)) {
        st.is_hid_class = true;
    }
    if (MemberIndex == 0) {
        st.real_index_cursor = 0;
        st.virtual_emitted = false;
        st.last_caller_index = 0;
    }

    // Enumerate real HID devices while skipping Wine's broken 054c:0ce6 / 0df2 duplicates
    while (!st.virtual_emitted) {
        BOOL ok = call_orig(st.real_index_cursor);
        if (!ok) {
            // Reached end of real HID list -> emit our clean Virtual USB DualSense!
            if (DeviceInterfaceData) {
                DeviceInterfaceData->cbSize = sizeof(SP_DEVICE_INTERFACE_DATA);
                DeviceInterfaceData->InterfaceClassGuid = kGuidDevInterfaceHid;
                DeviceInterfaceData->Flags = SPINT_ACTIVE;
                DeviceInterfaceData->Reserved = kVirtualIfMarker;
            }
            st.virtual_emitted = true;
            VirtualUsbHid::instance().set_enum_state(DeviceInfoSet, st);
            log_remote(BPDS_LOG_HID, "SetupDiEnumDeviceInterfaces emitted Virtual USB DualSense (idx=%lu)", static_cast<unsigned long>(MemberIndex));
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
        st.real_index_cursor++;
        // Probe device path to check if it's a duplicate Wine DualSense
        bool skip_dup = false;
        if (DeviceInterfaceData) {
            uint8_t buf[1024]{};
            auto* det = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(buf);
            det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            BOOL dok = g_orig_setupdi_detail_w
                           ? g_orig_setupdi_detail_w(DeviceInfoSet, DeviceInterfaceData, det, sizeof(buf), nullptr, nullptr)
                           : SetupDiGetDeviceInterfaceDetailW(DeviceInfoSet, DeviceInterfaceData, det, sizeof(buf), nullptr, nullptr);
            if (dok && VirtualUsbHid::is_real_wine_dualsense_path_w(det->DevicePath)) {
                skip_dup = true;
            }
        }
        if (!skip_dup) {
            VirtualUsbHid::instance().set_enum_state(DeviceInfoSet, st);
            return TRUE;
        }
    }

    SetLastError(ERROR_NO_MORE_ITEMS);
    return FALSE;
}

BOOL WINAPI hooked_SetupDiGetDeviceInterfaceDetailW(
    HDEVINFO DeviceInfoSet, PSP_DEVICE_INTERFACE_DATA DeviceInterfaceData,
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W DeviceInterfaceDetailData, DWORD DeviceInterfaceDetailDataSize,
    PDWORD RequiredSize, PSP_DEVINFO_DATA DeviceInfoData)
{
    if (DeviceInterfaceData && DeviceInterfaceData->Reserved == kVirtualIfMarker) {
        std::wstring path = VirtualUsbHid::instance().device_path_w();
        DWORD needed = static_cast<DWORD>(offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath) +
                                          (path.size() + 1) * sizeof(wchar_t));
        if (RequiredSize) *RequiredSize = needed;
        if (DeviceInfoData && DeviceInfoData->cbSize >= sizeof(SP_DEVINFO_DATA)) {
            DeviceInfoData->ClassGuid = kGuidDevInterfaceHid;
            DeviceInfoData->DevInst = kVirtualDevInst;
            DeviceInfoData->Reserved = kVirtualIfMarker;
        }
        if (!DeviceInterfaceDetailData || DeviceInterfaceDetailDataSize < needed) {
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        std::memcpy(DeviceInterfaceDetailData->DevicePath, path.c_str(), (path.size() + 1) * sizeof(wchar_t));
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    return g_orig_setupdi_detail_w
               ? g_orig_setupdi_detail_w(DeviceInfoSet, DeviceInterfaceData, DeviceInterfaceDetailData,
                                         DeviceInterfaceDetailDataSize, RequiredSize, DeviceInfoData)
               : SetupDiGetDeviceInterfaceDetailW(DeviceInfoSet, DeviceInterfaceData, DeviceInterfaceDetailData,
                                                  DeviceInterfaceDetailDataSize, RequiredSize, DeviceInfoData);
}

BOOL WINAPI hooked_SetupDiGetDeviceInterfaceDetailA(
    HDEVINFO DeviceInfoSet, PSP_DEVICE_INTERFACE_DATA DeviceInterfaceData,
    PSP_DEVICE_INTERFACE_DETAIL_DATA_A DeviceInterfaceDetailData, DWORD DeviceInterfaceDetailDataSize,
    PDWORD RequiredSize, PSP_DEVINFO_DATA DeviceInfoData)
{
    if (DeviceInterfaceData && DeviceInterfaceData->Reserved == kVirtualIfMarker) {
        std::string path = VirtualUsbHid::instance().device_path_a();
        DWORD needed = static_cast<DWORD>(offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_A, DevicePath) +
                                          path.size() + 1);
        if (RequiredSize) *RequiredSize = needed;
        if (DeviceInfoData && DeviceInfoData->cbSize >= sizeof(SP_DEVINFO_DATA)) {
            DeviceInfoData->ClassGuid = kGuidDevInterfaceHid;
            DeviceInfoData->DevInst = kVirtualDevInst;
            DeviceInfoData->Reserved = kVirtualIfMarker;
        }
        if (!DeviceInterfaceDetailData || DeviceInterfaceDetailDataSize < needed) {
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        std::memcpy(DeviceInterfaceDetailData->DevicePath, path.c_str(), path.size() + 1);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    return g_orig_setupdi_detail_a
               ? g_orig_setupdi_detail_a(DeviceInfoSet, DeviceInterfaceData, DeviceInterfaceDetailData,
                                         DeviceInterfaceDetailDataSize, RequiredSize, DeviceInfoData)
               : SetupDiGetDeviceInterfaceDetailA(DeviceInfoSet, DeviceInterfaceData, DeviceInterfaceDetailData,
                                                  DeviceInterfaceDetailDataSize, RequiredSize, DeviceInfoData);
}

BOOL WINAPI hooked_SetupDiGetDevicePropertyW(
    HDEVINFO DeviceInfoSet, PSP_DEVINFO_DATA DeviceInfoData, const void* PropertyKey,
    ULONG* PropertyType, PBYTE PropertyBuffer, DWORD PropertyBufferSize, PDWORD RequiredSize, DWORD Flags)
{
    if (DeviceInfoData && DeviceInfoData->DevInst == kVirtualDevInst && PropertyKey) {
        auto* pk = reinterpret_cast<const BPDS_DEVPROPKEY*>(PropertyKey);
        if (IsEqualGUID(pk->fmtid, kDevPropFmtidContainerId) && pk->pid == 2u) {
            if (PropertyType) *PropertyType = 13u; // DEVPROP_TYPE_GUID
            if (RequiredSize) *RequiredSize = sizeof(GUID);
            if (!PropertyBuffer || PropertyBufferSize < sizeof(GUID)) {
                SetLastError(ERROR_INSUFFICIENT_BUFFER);
                return FALSE;
            }
            GUID g{};
            get_container_guid(&g);
            std::memcpy(PropertyBuffer, &g, sizeof(GUID));
            log_remote(BPDS_LOG_HID, "SetupDiGetDevicePropertyW(ContainerId) -> Virtual GUID");
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
        log_remote(BPDS_LOG_HID, "SetupDiGetDevicePropertyW(virtual, pid=%lu) unhandled", static_cast<unsigned long>(pk->pid));
    }
    if (g_orig_setupdi_get_prop_w) {
        return g_orig_setupdi_get_prop_w(DeviceInfoSet, DeviceInfoData, PropertyKey, PropertyType,
                                         PropertyBuffer, PropertyBufferSize, RequiredSize, Flags);
    }
    SetLastError(ERROR_NOT_FOUND);
    return FALSE;
}

BOOL WINAPI hooked_SetupDiGetDeviceInstanceIdW(
    HDEVINFO DeviceInfoSet, PSP_DEVINFO_DATA DeviceInfoData,
    PWSTR DeviceInstanceId, DWORD DeviceInstanceIdSize, PDWORD RequiredSize)
{
    if (DeviceInfoData && DeviceInfoData->DevInst == kVirtualDevInst) {
        const wchar_t* inst = VirtualUsbHid::instance().is_edge()
                                  ? L"HID\\VID_054C&PID_0DF2&MI_03\\7&BPDS0001&0&0000"
                                  : L"HID\\VID_054C&PID_0CE6&MI_03\\7&BPDS0001&0&0000";
        DWORD need = static_cast<DWORD>(std::wcslen(inst) + 1);
        if (RequiredSize) *RequiredSize = need;
        if (!DeviceInstanceId || DeviceInstanceIdSize < need) {
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return FALSE;
        }
        std::memcpy(DeviceInstanceId, inst, need * sizeof(wchar_t));
        log_remote(BPDS_LOG_HID, "SetupDiGetDeviceInstanceIdW(virtual) -> %ls", inst);
        SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    return g_orig_setupdi_get_inst_id_w
               ? g_orig_setupdi_get_inst_id_w(DeviceInfoSet, DeviceInfoData, DeviceInstanceId, DeviceInstanceIdSize, RequiredSize)
               : SetupDiGetDeviceInstanceIdW(DeviceInfoSet, DeviceInfoData, DeviceInstanceId, DeviceInstanceIdSize, RequiredSize);
}

BOOL WINAPI hooked_SetupDiGetDeviceRegistryPropertyW(
    HDEVINFO DeviceInfoSet, PSP_DEVINFO_DATA DeviceInfoData, DWORD Property,
    PDWORD PropertyRegDataType, PBYTE PropertyBuffer, DWORD PropertyBufferSize, PDWORD RequiredSize)
{
    if (DeviceInfoData && DeviceInfoData->DevInst == kVirtualDevInst) {
        const wchar_t* val = nullptr;
        DWORD reg_type = REG_SZ;
        DWORD bytes = 0;
        if (Property == SPDRP_HARDWAREID) {
            val = VirtualUsbHid::instance().is_edge()
                      ? L"HID\\VID_054C&PID_0DF2&REV_0100&MI_03\0HID\\VID_054C&PID_0DF2&MI_03\0"
                      : L"HID\\VID_054C&PID_0CE6&REV_0100&MI_03\0HID\\VID_054C&PID_0CE6&MI_03\0";
            reg_type = REG_MULTI_SZ;
            // Count double-NUL terminated length
            const wchar_t* p = val;
            while (*p) p += std::wcslen(p) + 1;
            bytes = static_cast<DWORD>((p - val + 1) * sizeof(wchar_t));
        } else if (Property == SPDRP_DEVICEDESC || Property == SPDRP_FRIENDLYNAME) {
            val = VirtualUsbHid::instance().is_edge() ? L"DualSense Edge Wireless Controller"
                                                      : L"DualSense Wireless Controller";
            bytes = static_cast<DWORD>((std::wcslen(val) + 1) * sizeof(wchar_t));
        } else if (Property == SPDRP_MFG) {
            val = L"Sony Interactive Entertainment";
            bytes = static_cast<DWORD>((std::wcslen(val) + 1) * sizeof(wchar_t));
        } else if (Property == SPDRP_SERVICE) {
            val = L"hidusb";
            bytes = static_cast<DWORD>((std::wcslen(val) + 1) * sizeof(wchar_t));
        } else if (Property == SPDRP_ENUMERATOR_NAME) {
            val = L"HID";
            bytes = static_cast<DWORD>((std::wcslen(val) + 1) * sizeof(wchar_t));
        }
        if (val) {
            if (PropertyRegDataType) *PropertyRegDataType = reg_type;
            if (RequiredSize) *RequiredSize = bytes;
            if (!PropertyBuffer || PropertyBufferSize < bytes) {
                SetLastError(ERROR_INSUFFICIENT_BUFFER);
                return FALSE;
            }
            std::memcpy(PropertyBuffer, val, bytes);
            log_remote(BPDS_LOG_HID, "SetupDiGetDeviceRegistryPropertyW(virtual, prop=%lu) -> OK", static_cast<unsigned long>(Property));
            SetLastError(ERROR_SUCCESS);
            return TRUE;
        }
        log_remote(BPDS_LOG_HID, "SetupDiGetDeviceRegistryPropertyW(virtual, prop=%lu) -> NOT_FOUND", static_cast<unsigned long>(Property));
        SetLastError(ERROR_INVALID_DATA);
        return FALSE;
    }
    return g_orig_setupdi_get_reg_prop_w
               ? g_orig_setupdi_get_reg_prop_w(DeviceInfoSet, DeviceInfoData, Property, PropertyRegDataType,
                                               PropertyBuffer, PropertyBufferSize, RequiredSize)
               : SetupDiGetDeviceRegistryPropertyW(DeviceInfoSet, DeviceInfoData, Property, PropertyRegDataType,
                                                   PropertyBuffer, PropertyBufferSize, RequiredSize);
}

HANDLE WINAPI hooked_CreateFileW(
    LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode, LPSECURITY_ATTRIBUTES lpSec,
    DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes, HANDLE hTemplateFile)
{
    if (VirtualUsbHid::is_virtual_path_w(lpFileName) ||
        (VirtualUsbHid::instance().is_active() && VirtualUsbHid::is_real_wine_dualsense_path_w(lpFileName))) {
        log_remote(BPDS_LOG_HID, "Intercepted CreateFileW DualSense path -> Virtual USB DualSense");
        return VirtualUsbHid::instance().open_virtual_handle();
    }
    return g_orig_create_file_w
               ? g_orig_create_file_w(lpFileName, dwDesiredAccess, dwShareMode, lpSec,
                                      dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile)
               : CreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSec,
                             dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

HANDLE WINAPI hooked_CreateFileA(
    LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode, LPSECURITY_ATTRIBUTES lpSec,
    DWORD dwCreationDisposition, DWORD dwFlagsAndAttributes, HANDLE hTemplateFile)
{
    if (VirtualUsbHid::is_virtual_path_a(lpFileName) ||
        (VirtualUsbHid::instance().is_active() && lpFileName &&
         (std::strstr(lpFileName, "054c") || std::strstr(lpFileName, "054C")) &&
         (std::strstr(lpFileName, "0ce6") || std::strstr(lpFileName, "0CE6") ||
          std::strstr(lpFileName, "0df2") || std::strstr(lpFileName, "0DF2")))) {
        log_remote(BPDS_LOG_HID, "Intercepted CreateFileA DualSense path -> Virtual USB DualSense");
        return VirtualUsbHid::instance().open_virtual_handle();
    }
    return g_orig_create_file_a
               ? g_orig_create_file_a(lpFileName, dwDesiredAccess, dwShareMode, lpSec,
                                      dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile)
               : CreateFileA(lpFileName, dwDesiredAccess, dwShareMode, lpSec,
                             dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

BOOL WINAPI hooked_ReadFile(
    HANDLE hFile, LPVOID lpBuffer, DWORD nNumberOfBytesToRead, LPDWORD lpNumberOfBytesRead, LPOVERLAPPED lpOverlapped)
{
    if (VirtualUsbHid::instance().is_virtual_handle(hFile)) {
        return VirtualUsbHid::instance().read_input(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped);
    }
    return g_orig_read_file
               ? g_orig_read_file(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped)
               : ReadFile(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped);
}

BOOL WINAPI hooked_GetOverlappedResult(
    HANDLE hFile, LPOVERLAPPED lpOverlapped, LPDWORD lpNumberOfBytesTransferred, BOOL bWait)
{
    if (VirtualUsbHid::instance().is_virtual_handle(hFile)) {
        return VirtualUsbHid::instance().get_overlapped_result(hFile, lpOverlapped, lpNumberOfBytesTransferred);
    }
    return g_orig_get_overlapped
               ? g_orig_get_overlapped(hFile, lpOverlapped, lpNumberOfBytesTransferred, bWait)
               : GetOverlappedResult(hFile, lpOverlapped, lpNumberOfBytesTransferred, bWait);
}

BOOL WINAPI hooked_CancelIo(HANDLE hFile) {
    if (VirtualUsbHid::instance().is_virtual_handle(hFile)) return TRUE;
    return g_orig_cancel_io ? g_orig_cancel_io(hFile) : CancelIo(hFile);
}

BOOL WINAPI hooked_CancelIoEx(HANDLE hFile, LPOVERLAPPED lpOv) {
    if (VirtualUsbHid::instance().is_virtual_handle(hFile)) return TRUE;
    return g_orig_cancel_io_ex ? g_orig_cancel_io_ex(hFile, lpOv) : CancelIoEx(hFile, lpOv);
}

void patch_module_vhid_hooks(HMODULE mod, const wchar_t* label) {
    if (!mod) return;
    int cnt = 0;
    cnt += patch_iat(mod, nullptr, "SetupDiGetClassDevsW", reinterpret_cast<void*>(&hooked_SetupDiGetClassDevsW), reinterpret_cast<void**>(&g_orig_setupdi_get_class_devs_w)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "SetupDiGetClassDevsA", reinterpret_cast<void*>(&hooked_SetupDiGetClassDevsA), reinterpret_cast<void**>(&g_orig_setupdi_get_class_devs_a)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "SetupDiEnumDeviceInterfaces", reinterpret_cast<void*>(&hooked_SetupDiEnumDeviceInterfaces), reinterpret_cast<void**>(&g_orig_setupdi_enum_if)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "SetupDiGetDeviceInterfaceDetailW", reinterpret_cast<void*>(&hooked_SetupDiGetDeviceInterfaceDetailW), reinterpret_cast<void**>(&g_orig_setupdi_detail_w)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "SetupDiGetDeviceInterfaceDetailA", reinterpret_cast<void*>(&hooked_SetupDiGetDeviceInterfaceDetailA), reinterpret_cast<void**>(&g_orig_setupdi_detail_a)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "SetupDiGetDevicePropertyW", reinterpret_cast<void*>(&hooked_SetupDiGetDevicePropertyW), reinterpret_cast<void**>(&g_orig_setupdi_get_prop_w)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "SetupDiGetDeviceInstanceIdW", reinterpret_cast<void*>(&hooked_SetupDiGetDeviceInstanceIdW), reinterpret_cast<void**>(&g_orig_setupdi_get_inst_id_w)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "SetupDiGetDeviceRegistryPropertyW", reinterpret_cast<void*>(&hooked_SetupDiGetDeviceRegistryPropertyW), reinterpret_cast<void**>(&g_orig_setupdi_get_reg_prop_w)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "SetupDiEnumDeviceInfo", reinterpret_cast<void*>(&hooked_SetupDiEnumDeviceInfo), reinterpret_cast<void**>(&g_orig_setupdi_enum_dev_info)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "DirectInput8Create", reinterpret_cast<void*>(&hooked_DirectInput8Create), reinterpret_cast<void**>(&g_orig_dinput8_create)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "RegisterRawInputDevices", reinterpret_cast<void*>(&hooked_RegisterRawInputDevices), reinterpret_cast<void**>(&g_orig_reg_raw_input)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "RoGetActivationFactory", reinterpret_cast<void*>(&hooked_RoGetActivationFactory), reinterpret_cast<void**>(&g_orig_ro_get_act_factory)) ? 1 : 0;
    cnt += patch_iat_ordinal(mod, "XINPUT1_4.dll", 2, reinterpret_cast<void*>(&hooked_XInputGetState), reinterpret_cast<void**>(&g_orig_xinput_get_state)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "SetupDiDestroyDeviceInfoList", reinterpret_cast<void*>(&hooked_SetupDiDestroyDeviceInfoList), reinterpret_cast<void**>(&g_orig_setupdi_destroy)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "CreateFileW", reinterpret_cast<void*>(&hooked_CreateFileW), reinterpret_cast<void**>(&g_orig_create_file_w)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "CreateFileA", reinterpret_cast<void*>(&hooked_CreateFileA), reinterpret_cast<void**>(&g_orig_create_file_a)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "ReadFile", reinterpret_cast<void*>(&hooked_ReadFile), reinterpret_cast<void**>(&g_orig_read_file)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "GetOverlappedResult", reinterpret_cast<void*>(&hooked_GetOverlappedResult), reinterpret_cast<void**>(&g_orig_get_overlapped)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "CancelIo", reinterpret_cast<void*>(&hooked_CancelIo), reinterpret_cast<void**>(&g_orig_cancel_io)) ? 1 : 0;
    cnt += patch_iat(mod, nullptr, "CancelIoEx", reinterpret_cast<void*>(&hooked_CancelIoEx), reinterpret_cast<void**>(&g_orig_cancel_io_ex)) ? 1 : 0;
    if (cnt > 0) {
        log_remote(BPDS_LOG_HID, "Patched Virtual USB HID IAT in %ls (%d hooks)", label ? label : L"module", cnt);
    }
}

void patch_module_com_hooks(HMODULE mod, const wchar_t* label) {
    if (!mod) return;
    bool c1 = patch_iat(mod, nullptr, "CoCreateInstance",
                        reinterpret_cast<void*>(&hooked_CoCreateInstance),
                        reinterpret_cast<void**>(&g_orig_cocreate));
    bool c2 = patch_iat(mod, nullptr, "CoCreateInstanceEx",
                        reinterpret_cast<void*>(&hooked_CoCreateInstanceEx),
                        reinterpret_cast<void**>(&g_orig_cocreate_ex));
    if (c1 || c2) {
        log_remote(BPDS_LOG_WASAPI, "Patched COM IAT in %ls (CoCreateInstance=%d Ex=%d)",
                   label ? label : L"module", c1 ? 1 : 0, c2 ? 1 : 0);
    }
}

// ---------------------------------------------------------------------------
// ntdll!LdrRegisterDllNotification for late-loaded libScePad / SDL / plugin DLLs
// ---------------------------------------------------------------------------
struct LDR_UNICODE_STRING { USHORT Length; USHORT MaximumLength; PWSTR Buffer; };
struct LDR_DLL_LOADED_NOTIFICATION_DATA {
    ULONG Flags;
    const LDR_UNICODE_STRING* FullDllName;
    const LDR_UNICODE_STRING* BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
};
using FnLdrDllNotification = void(CALLBACK*)(ULONG Reason, const void* Data, PVOID Context);
using FnLdrRegisterDllNotification = LONG(NTAPI*)(ULONG Flags, FnLdrDllNotification Fn, PVOID Context, PVOID* Cookie);

PVOID g_ldr_cookie = nullptr;

void CALLBACK on_dll_loaded(ULONG reason, const void* data, PVOID) {
    if (reason != 1 /* LDR_DLL_NOTIFICATION_REASON_LOADED */ || !data) return;
    auto* info = reinterpret_cast<const LDR_DLL_LOADED_NOTIFICATION_DATA*>(data);
    if (!info->BaseDllName || !info->BaseDllName->Buffer || !info->DllBase) return;

    std::wstring name(info->BaseDllName->Buffer, info->BaseDllName->Length / sizeof(wchar_t));
    HMODULE mod = reinterpret_cast<HMODULE>(info->DllBase);

    if (_wcsicmp(name.c_str(), L"libScePad.dll") == 0) {
        hook_lib_sce_pad(mod);
    } else if (_wcsicmp(name.c_str(), L"SDL2.dll") == 0 || _wcsicmp(name.c_str(), L"SDL3.dll") == 0) {
        patch_iat(mod, nullptr, "WriteFile",
                  reinterpret_cast<void*>(&hooked_GenericWriteFile),
                  reinterpret_cast<void**>(&g_orig_exe_writefile));
        patch_iat(mod, nullptr, "CloseHandle",
                  reinterpret_cast<void*>(&hooked_CloseHandle),
                  reinterpret_cast<void**>(&g_orig_close_handle));
        log_remote(BPDS_LOG_HID, "Hooked %ls WriteFile/CloseHandle IAT for raw DualSense HID", name.c_str());
    }
    if (info->FullDllName && info->FullDllName->Buffer) {
        std::wstring full(info->FullDllName->Buffer, info->FullDllName->Length / sizeof(wchar_t));
        if (!is_system_dll_path(full.c_str()) && _wcsicmp(name.c_str(), L"bpds_core.dll") != 0) {
            patch_module_com_hooks(mod, name.c_str());
            patch_module_vhid_hooks(mod, name.c_str());
        }
    }
}

void install_core_hooks() {
    if (is_excluded_process()) return;

    g_pid = GetCurrentProcessId();
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    const wchar_t* s1 = std::wcsrchr(path, L'\\');
    const wchar_t* s2 = std::wcsrchr(path, L'/');
    const wchar_t* wname = (s1 > s2 ? s1 : s2);
    wname = wname ? (wname + 1) : path;
    WideCharToMultiByte(CP_UTF8, 0, wname, -1, g_exe_name, sizeof(g_exe_name), nullptr, nullptr);

    query_hello_sync();
    log_remote(BPDS_LOG_IPC, "bpds_core attached to %s (PID %u, connected=%d, transport=%u, wgi=%p, di8=%p, xi=%p)",
               g_exe_name, g_pid, g_connected.load() ? 1 : 0, g_transport.load(),
               GetModuleHandleW(L"windows.gaming.input.dll"),
               GetModuleHandleW(L"dinput8.dll"),
               GetModuleHandleW(L"xinput1_4.dll"));

    HMODULE exe = GetModuleHandleW(nullptr);
    patch_iat(exe, nullptr, "GetProcAddress",
              reinterpret_cast<void*>(&hooked_GetProcAddress),
              reinterpret_cast<void**>(&g_orig_get_proc_address));
    patch_iat(exe, nullptr, "WriteFile",
              reinterpret_cast<void*>(&hooked_GenericWriteFile),
              reinterpret_cast<void**>(&g_orig_exe_writefile));
    patch_iat(exe, nullptr, "CloseHandle",
              reinterpret_cast<void*>(&hooked_CloseHandle),
              reinterpret_cast<void**>(&g_orig_close_handle));
    patch_module_com_hooks(exe, L"main-exe");
    patch_module_vhid_hooks(exe, L"main-exe");

    // Also patch already-loaded libScePad.dll if present
    if (HMODULE sce = GetModuleHandleW(L"libScePad.dll")) {
        hook_lib_sce_pad(sce);
    }
    steam_input::try_hook();
    if (HMODULE sdl2 = GetModuleHandleW(L"SDL2.dll")) {
        patch_iat(sdl2, nullptr, "WriteFile",
                  reinterpret_cast<void*>(&hooked_GenericWriteFile),
                  reinterpret_cast<void**>(&g_orig_exe_writefile));
    }
    if (HMODULE sdl3 = GetModuleHandleW(L"SDL3.dll")) {
        patch_iat(sdl3, nullptr, "WriteFile",
                  reinterpret_cast<void*>(&hooked_GenericWriteFile),
                  reinterpret_cast<void**>(&g_orig_exe_writefile));
    }

    // Register dynamic DLL load notifications so late-loaded libScePad / SDL get hooked automatically
    if (HMODULE ntdll = GetModuleHandleA("ntdll.dll")) {
        auto reg = reinterpret_cast<FnLdrRegisterDllNotification>(GetProcAddress(ntdll, "LdrRegisterDllNotification"));
        if (reg) {
            reg(0, &on_dll_loaded, nullptr, &g_ldr_cookie);
        }
    }

    // Background 400ms heartbeat: keeps controller/jack/transport state + live debug_logging mask in sync!
    std::thread([]() {
        while (true) {
            Sleep(400);
            query_hello_sync();
            steam_input::try_hook();
        }
    }).detach();
}

std::once_flag g_init_once;

} // namespace

// ---------------------------------------------------------------------------
// Internal bridge functions called by wasapi_virtual_device.hpp
// ---------------------------------------------------------------------------
void log_remote(uint32_t category, const char* fmt, ...) {
    if (!g_log_enabled.load(std::memory_order_relaxed)) return;
    if ((g_log_mask.load(std::memory_order_relaxed) & category) == 0u) return;

    BpdsMsgLogEvent ev{};
    ev.hdr.magic = BPDS_IPC_MAGIC;
    ev.hdr.version = BPDS_IPC_VERSION;
    ev.hdr.type = BPDS_MSG_LOG_EVENT;
    ev.hdr.payload_size = sizeof(BpdsMsgLogEvent) - sizeof(BpdsHeader);
    ev.hdr.seq = g_seq.fetch_add(1, std::memory_order_relaxed);
    ev.pid = g_pid;
    ev.category = category;
    std::strncpy(ev.exe_name, g_exe_name, sizeof(ev.exe_name) - 1);

    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(ev.message, sizeof(ev.message), fmt, ap);
    va_end(ap);
    send_udp(&ev, sizeof(ev));
}

bool is_controller_connected()   { return g_connected.load(std::memory_order_acquire); }
bool is_usb_audio_managed()      { return g_usb_audio_managed.load(std::memory_order_acquire); }
bool is_usb_direct_passthrough() { return g_usb_direct_passthrough.load(std::memory_order_acquire); }
uint8_t get_virtual_hid_mode()   { return g_virtual_hid_mode.load(std::memory_order_acquire); }
bool is_lib_sce_pad_loaded()     { return g_lib_sce_pad_loaded.load(std::memory_order_acquire); }
void send_hid_output(const void* buf, ULONG len, uint8_t source_api) {
    send_hid_output_udp(buf, static_cast<size_t>(len), source_api);
}

void get_container_guid(GUID* out_guid) {
    if (!out_guid) return;
    std::lock_guard<std::mutex> lk(g_guid_mu);
    *out_guid = g_container_guid;
}

void send_audio_4ch(const int16_t* pcm4ch, uint16_t frames, uint8_t ch_flags, uint16_t epoch) {
    constexpr uint16_t kMaxChunk = 240;
    uint16_t off = 0;
    uint8_t pkt[sizeof(BpdsMsgAudio4ch) + kMaxChunk * 4 * sizeof(int16_t)];
    while (off < frames) {
        uint16_t n = std::min<uint16_t>(kMaxChunk, frames - off);
        auto* msg = reinterpret_cast<BpdsMsgAudio4ch*>(pkt);
        msg->hdr.magic = BPDS_IPC_MAGIC;
        msg->hdr.version = BPDS_IPC_VERSION;
        msg->hdr.type = BPDS_MSG_AUDIO_4CH;
        msg->hdr.flags = ch_flags;
        msg->hdr.payload_size = static_cast<uint16_t>(4 + n * 4 * sizeof(int16_t));
        msg->hdr.seq = g_seq.fetch_add(1, std::memory_order_relaxed);
        msg->frame_count = n;
        msg->client_epoch = epoch;
        std::memcpy(pkt + sizeof(BpdsMsgAudio4ch), pcm4ch + off * 4, n * 4 * sizeof(int16_t));
        send_udp(pkt, static_cast<int>(sizeof(BpdsMsgAudio4ch) + n * 4 * sizeof(int16_t)));
        off += n;
    }
}

void send_audio_ctrl(uint8_t path, uint8_t spk_vol, uint8_t hp_vol, uint8_t hap_vol) {
    BpdsMsgAudioCtrl msg{};
    msg.hdr.magic = BPDS_IPC_MAGIC;
    msg.hdr.version = BPDS_IPC_VERSION;
    msg.hdr.type = BPDS_MSG_AUDIO_CTRL;
    msg.hdr.payload_size = sizeof(BpdsMsgAudioCtrl) - sizeof(BpdsHeader);
    msg.hdr.seq = g_seq.fetch_add(1, std::memory_order_relaxed);
    msg.audio_out_path = path;
    msg.speaker_vol = spk_vol;
    msg.headphone_vol = hp_vol;
    msg.haptics_vol = hap_vol;
    send_udp(&msg, sizeof(msg));
}

} // namespace bpds_win

// ---------------------------------------------------------------------------
// Exported C API called by hid.dll & mmdevapi.dll proxies
// ---------------------------------------------------------------------------
extern "C" {

void WINAPI bpds_core_ensure_init(void) {
    std::call_once(bpds_win::g_init_once, []() { bpds_win::install_core_hooks(); });
}

void WINAPI bpds_core_on_hid_get_attributes(HANDLE hid_handle, uint16_t vid, uint16_t pid) {
    bpds_core_ensure_init();
    if (vid == DS5_VENDOR_ID && (pid == DS5_PRODUCT_ID || pid == DS5_EDGE_PRODUCT_ID)) {
        bpds_win::prune_stale_hid_handles();
        std::lock_guard<std::mutex> lk(bpds_win::g_hid_handles_mu);
        if (bpds_win::g_ds5_hid_handles.insert(hid_handle).second) {
            bpds_win::log_remote(BPDS_LOG_HID, "Tracked DualSense HID handle %p (VID=%04x PID=%04x)",
                                 hid_handle, vid, pid);
        }
        bpds_win::VirtualUsbHid::instance().adopt_handle(hid_handle, pid == DS5_EDGE_PRODUCT_ID);
    } else {
        // Handle was closed & reused by Wine for a non-DualSense device (e.g. Mouse/Keyboard) -> unadopt!
        bpds_win::VirtualUsbHid::instance().unadopt_handle(hid_handle);
        std::lock_guard<std::mutex> lk(bpds_win::g_hid_handles_mu);
        bpds_win::g_ds5_hid_handles.erase(hid_handle);
    }
}

BOOL WINAPI bpds_core_on_hid_set_output_report(HANDLE hid_handle, const void* buf, ULONG len) {
    bpds_core_ensure_init();
    if (bpds_win::VirtualUsbHid::instance().is_virtual_handle(hid_handle)) {
        bpds_win::send_hid_output(buf, len, 2 /* Virtual USB HidD_SetOutputReport */);
        return TRUE;
    }
    if (!bpds_win::g_connected.load(std::memory_order_acquire)) return FALSE;
    if (!bpds_win::is_dualsense_output_report(buf, len)) return FALSE;
    // In wired direct 0-hop mode, let USB 0x02 pass straight through real HidD_SetOutputReport!
    if (bpds_win::g_usb_direct_passthrough.load(std::memory_order_acquire) &&
        len == DS5_USB_REPORT_SIZE && reinterpret_cast<const uint8_t*>(buf)[0] == DS5_USB_REPORT_ID) {
        return FALSE;
    }
    bool tracked = false;
    {
        std::lock_guard<std::mutex> lk(bpds_win::g_hid_handles_mu);
        tracked = (bpds_win::g_ds5_hid_handles.find(hid_handle) != bpds_win::g_ds5_hid_handles.end());
    }
    if (tracked) {
        bpds_win::send_hid_output(buf, len, 2 /* HidD_SetOutputReport */);
        return TRUE;
    }
    return FALSE;
}

HRESULT WINAPI bpds_core_wrap_mmdev_enumerator(void* raw_enum, void** out_wrapped) {
    bpds_core_ensure_init();
    if (!raw_enum || !out_wrapped) return E_POINTER;
    auto* real_e = reinterpret_cast<IMMDeviceEnumerator*>(raw_enum);
    *out_wrapped = static_cast<IMMDeviceEnumerator*>(new bpds_win::WrappedMMDeviceEnumerator(real_e));
    bpds_win::log_remote(BPDS_LOG_WASAPI, "Wrapped MMDeviceEnumerator (%p) via mmdevapi!DllGetClassObject", raw_enum);
    return S_OK;
}

BOOL WINAPI bpds_core_vhid_is_handle(HANDLE hid_handle) {
    bpds_core_ensure_init();
    return bpds_win::VirtualUsbHid::instance().is_virtual_handle(hid_handle) ? TRUE : FALSE;
}

BOOL WINAPI bpds_core_vhid_is_preparsed(void* ppd) {
    return bpds_win::VirtualUsbHid::instance().is_virtual_preparsed(ppd) ? TRUE : FALSE;
}

BOOLEAN WINAPI bpds_core_vhid_get_attributes(HANDLE hid_handle, void* out_attr) {
    return bpds_win::VirtualUsbHid::instance().get_attributes(
        hid_handle, reinterpret_cast<bpds_win::BPDS_HIDD_ATTRIBUTES*>(out_attr));
}

BOOLEAN WINAPI bpds_core_vhid_get_preparsed(HANDLE hid_handle, void** out_ppd) {
    return bpds_win::VirtualUsbHid::instance().get_preparsed_data(hid_handle, out_ppd);
}

BOOLEAN WINAPI bpds_core_vhid_free_preparsed(void* ppd) {
    return bpds_win::VirtualUsbHid::instance().free_preparsed_data(ppd);
}

LONG WINAPI bpds_core_vhid_get_caps(void* ppd, void* out_caps) {
    return bpds_win::VirtualUsbHid::instance().get_caps(
        ppd, reinterpret_cast<bpds_win::BPDS_HIDP_CAPS*>(out_caps));
}

BOOLEAN WINAPI bpds_core_vhid_get_feature(HANDLE hid_handle, PVOID buf, ULONG len) {
    return bpds_win::VirtualUsbHid::instance().get_feature(hid_handle, buf, len);
}

BOOLEAN WINAPI bpds_core_vhid_set_feature(HANDLE hid_handle, PVOID buf, ULONG len) {
    return bpds_win::VirtualUsbHid::instance().set_feature(hid_handle, buf, len);
}

BOOLEAN WINAPI bpds_core_vhid_get_input_report(HANDLE hid_handle, PVOID buf, ULONG len) {
    return bpds_win::VirtualUsbHid::instance().get_input_report(hid_handle, buf, len);
}

BOOLEAN WINAPI bpds_core_vhid_get_string(HANDLE hid_handle, int kind, PVOID buf, ULONG len) {
    if (kind == 0) return bpds_win::VirtualUsbHid::instance().get_manufacturer_string(hid_handle, buf, len);
    if (kind == 1) return bpds_win::VirtualUsbHid::instance().get_product_string(hid_handle, buf, len);
    return bpds_win::VirtualUsbHid::instance().get_serial_string(hid_handle, buf, len);
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
    } else if (reason == DLL_PROCESS_DETACH) {
        BpdsHeader bye{};
        bye.magic = BPDS_IPC_MAGIC;
        bye.version = BPDS_IPC_VERSION;
        bye.type = BPDS_MSG_GOODBYE;
        bpds_win::send_udp(&bye, sizeof(bye));
    }
    return TRUE;
}

} // extern "C"
