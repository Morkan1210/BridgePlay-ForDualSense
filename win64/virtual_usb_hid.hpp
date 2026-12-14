#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <setupapi.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "protocol/bpds_hid_shm.h"
#include "protocol/bpds_ipc.h"
#include "protocol/ds5_hid_protocol.h"

namespace bpds_win {

// Defined in bpds_core.cpp
void log_remote(uint32_t category, const char* fmt, ...);
bool is_controller_connected();
void get_container_guid(GUID* out_guid);
void send_hid_output(const void* buf, ULONG len, uint8_t source_api);
uint8_t get_virtual_hid_mode();
bool is_lib_sce_pad_loaded();

// Minimal Win32 HID structures (avoiding DDK header dependency under MinGW)
struct BPDS_HIDD_ATTRIBUTES {
    ULONG  Size;
    USHORT VendorID;
    USHORT ProductID;
    USHORT VersionNumber;
};

struct BPDS_HIDP_CAPS {
    USHORT Usage;
    USHORT UsagePage;
    USHORT InputReportByteLength;
    USHORT OutputReportByteLength;
    USHORT FeatureReportByteLength;
    USHORT Reserved[17];
    USHORT NumberLinkCollectionNodes;
    USHORT NumberInputButtonCaps;
    USHORT NumberInputValueCaps;
    USHORT NumberInputDataIndices;
    USHORT NumberOutputButtonCaps;
    USHORT NumberOutputValueCaps;
    USHORT NumberOutputDataIndices;
    USHORT NumberFeatureButtonCaps;
    USHORT NumberFeatureValueCaps;
    USHORT NumberFeatureDataIndices;
};

// GUID_DEVINTERFACE_HID = {4D1E55B2-F16F-11CF-88CB-001111000030}
inline constexpr GUID kGuidDevInterfaceHid = {
    0x4D1E55B2, 0xF16F, 0x11CF, {0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}
};

// DEVPKEY_Device_ContainerId = {8C7ED206-3F8A-4827-B3AB-AE9E1FAEFC6C}, pid=2
struct BPDS_DEVPROPKEY {
    GUID  fmtid;
    ULONG pid;
};
inline constexpr GUID kDevPropFmtidContainerId = {
    0x8C7ED206, 0x3F8A, 0x4827, {0xB3, 0xAB, 0xAE, 0x9E, 0x1F, 0xAE, 0xFC, 0x6C}
};

inline constexpr ULONG_PTR kVirtualIfMarker   = 0x4250445356484944ULL; // "BPDSVHID"
inline constexpr DWORD     kVirtualDevInst    = 0x42504453u;
inline constexpr uint32_t  kVirtualPreparsedMagic = 0x50504453u;

struct VirtualPreparsedData {
    uint32_t magic;
    uint16_t pid;
};

struct VirtualHandleState {
    uint32_t last_input_counter = 0;
    bool     is_edge = false;
    bool     adopted = false; // true if real Wine handle adopted via HidD_GetAttributes
    DWORD    last_read_bytes = 0;
};

struct VirtualEnumState {
    bool  is_hid_class = false;
    bool  virtual_emitted = false;
    DWORD real_index_cursor = 0;
    DWORD last_caller_index = 0;
};

class VirtualUsbHid {
public:
    static VirtualUsbHid& instance() {
        static VirtualUsbHid inst;
        return inst;
    }

    bool is_active() {
        uint8_t mode = get_virtual_hid_mode();
        if (mode == BPDS_VHID_OFF) return false;
        if (mode == BPDS_VHID_AUTO && is_lib_sce_pad_loaded()) return false;
        ensure_shm_mapped();
        if (!shm_) return false;
        if (__atomic_load_n(&shm_->magic, __ATOMIC_ACQUIRE) != BPDS_HID_SHM_MAGIC) return false;
        return (__atomic_load_n(&shm_->connected, __ATOMIC_ACQUIRE) != 0) || is_controller_connected();
    }

    bool is_edge() {
        ensure_shm_mapped();
        if (!shm_) return false;
        return __atomic_load_n(&shm_->is_edge, __ATOMIC_ACQUIRE) != 0;
    }

    std::wstring device_path_w() {
        if (is_edge()) {
            return L"\\\\?\\hid#vid_054c&pid_0df2&mi_03#7&bpds0001&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}";
        }
        return L"\\\\?\\hid#vid_054c&pid_0ce6&mi_03#7&bpds0001&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}";
    }

    std::string device_path_a() {
        if (is_edge()) {
            return "\\\\?\\hid#vid_054c&pid_0df2&mi_03#7&bpds0001&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}";
        }
        return "\\\\?\\hid#vid_054c&pid_0ce6&mi_03#7&bpds0001&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}";
    }

    static bool is_virtual_path_w(const wchar_t* p) {
        if (!p) return false;
        std::wstring low(p);
        for (auto& c : low) c = static_cast<wchar_t>(std::towlower(c));
        return low.find(L"bpds0001") != std::wstring::npos;
    }

    static bool is_virtual_path_a(const char* p) {
        if (!p) return false;
        std::string low(p);
        for (auto& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return low.find("bpds0001") != std::string::npos;
    }

    static bool is_real_wine_dualsense_path_w(const wchar_t* p) {
        if (!p) return false;
        std::wstring low(p);
        for (auto& c : low) c = static_cast<wchar_t>(std::towlower(c));
        if (low.find(L"bpds0001") != std::wstring::npos) return false;
        return low.find(L"vid_054c&pid_0ce6") != std::wstring::npos ||
               low.find(L"vid_054c&pid_0df2") != std::wstring::npos;
    }

    // Track HDEVINFO sets created for HID interface enumeration
    void track_hdevinfo(HDEVINFO h, const GUID* class_guid) {
        if (!h || h == INVALID_HANDLE_VALUE) return;
        bool is_hid = (class_guid == nullptr) || IsEqualGUID(*class_guid, kGuidDevInterfaceHid);
        if (!is_hid) return;
        std::lock_guard<std::mutex> lk(mu_);
        VirtualEnumState st{};
        st.is_hid_class = true;
        enums_[h] = st;
    }

    void untrack_hdevinfo(HDEVINFO h) {
        std::lock_guard<std::mutex> lk(mu_);
        enums_.erase(h);
    }

    bool get_enum_state(HDEVINFO h, VirtualEnumState* out) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = enums_.find(h);
        if (it == enums_.end()) return false;
        if (out) *out = it->second;
        return true;
    }

    void set_enum_state(HDEVINFO h, const VirtualEnumState& st) {
        std::lock_guard<std::mutex> lk(mu_);
        enums_[h] = st;
    }

    HANDLE open_virtual_handle() {
        ensure_shm_mapped();
        HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!h) return INVALID_HANDLE_VALUE;
        VirtualHandleState st{};
        st.is_edge = is_edge();
        {
            std::lock_guard<std::mutex> lk(mu_);
            handles_[h] = st;
        }
        log_remote(BPDS_LOG_HID, "Opened Virtual USB DualSense handle %p (PID=%04x, shm=%d)",
                   h, st.is_edge ? DS5_EDGE_PRODUCT_ID : DS5_PRODUCT_ID, shm_ ? 1 : 0);
        return h;
    }

    void adopt_handle(HANDLE h, bool edge) {
        if (!h || h == INVALID_HANDLE_VALUE) return;
        ensure_shm_mapped();
        bool active = is_active();
        if (!active) {
            log_remote(BPDS_LOG_HID, "VirtualUsbHid NOT active on adopt %p (mode=%u sce=%d shm=%d)",
                       h, get_virtual_hid_mode(), is_lib_sce_pad_loaded() ? 1 : 0, shm_ ? 1 : 0);
            return;
        }
        VirtualHandleState st{};
        st.is_edge = edge;
        st.adopted = true;
        {
            std::lock_guard<std::mutex> lk(mu_);
            handles_[h] = st;
        }
        log_remote(BPDS_LOG_HID, "Adopted DualSense handle %p -> Virtual USB DualSense (PID=%04x, shm=%d)",
                   h, edge ? DS5_EDGE_PRODUCT_ID : DS5_PRODUCT_ID, shm_ ? 1 : 0);
    }

    void unadopt_handle(HANDLE h) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = handles_.find(h);
        if (it != handles_.end() && it->second.adopted) {
            handles_.erase(it);
        }
    }

    bool is_virtual_handle(HANDLE h) {
        if (!h || h == INVALID_HANDLE_VALUE) return false;
        std::lock_guard<std::mutex> lk(mu_);
        return handles_.find(h) != handles_.end();
    }

    bool close_virtual_handle(HANDLE h) {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = handles_.find(h);
        if (it == handles_.end()) return false;
        bool adopted = it->second.adopted;
        handles_.erase(it);
        if (!adopted) {
            CloseHandle(h);
            return true; // synthetic handle fully closed
        }
        return false; // adopted real handle: let original CloseHandle close it
    }

    // ReadFile for Virtual USB DualSense: returns canonical 64B USB 0x01 input report
    BOOL read_input(HANDLE h, LPVOID lpBuffer, DWORD nBytes, LPDWORD lpRead, LPOVERLAPPED lpOv) {
        if (!lpBuffer || nBytes == 0) {
            SetLastError(ERROR_INVALID_PARAMETER);
            return FALSE;
        }
        ensure_shm_mapped();
        uint32_t prev_cnt = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = handles_.find(h);
            if (it == handles_.end()) return FALSE;
            prev_cnt = it->second.last_input_counter;
        }

        uint8_t usb64[64]{};
        usb64[0] = 0x01u;
        usb64[1] = 0x80u; usb64[2] = 0x80u; usb64[3] = 0x80u; usb64[4] = 0x80u;
        usb64[8] = 0x08u; // neutral d-pad

        uint32_t cur_cnt = prev_cnt;
        uint8_t conn = 0;
        uint8_t edge = 0;
        if (shm_) {
            // Wait up to 4 ms for a fresh report so tight polling threads don't busy-spin
            for (int spin = 0; spin < 4; ++spin) {
                if (bpds_hid_shm_read_input(shm_, usb64, &cur_cnt, &conn, &edge)) {
                    if (cur_cnt != prev_cnt || prev_cnt == 0) break;
                }
                Sleep(1);
            }
        }

        DWORD copy_len = (nBytes < 64u) ? nBytes : 64u;
        std::memcpy(lpBuffer, usb64, copy_len);

        static std::atomic<int> logged_reads{0};
        if (logged_reads.fetch_add(1, std::memory_order_relaxed) < 3) {
            log_remote(BPDS_LOG_HID, "Virtual ReadFile(%p, req=%lu) -> %luB (cnt=%u, LX=%02x LY=%02x btn=%02x)",
                       h, static_cast<unsigned long>(nBytes), static_cast<unsigned long>(copy_len),
                       cur_cnt, usb64[1], usb64[2], usb64[8]);
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = handles_.find(h);
            if (it != handles_.end()) {
                it->second.last_input_counter = cur_cnt;
                it->second.last_read_bytes = copy_len;
            }
        }

        if (lpRead) *lpRead = copy_len;
        if (lpOv) {
            lpOv->Internal = 0;
            lpOv->InternalHigh = copy_len;
            if (lpOv->hEvent) SetEvent(lpOv->hEvent);
        }
        return TRUE;
    }

    BOOL write_output(HANDLE h, LPCVOID lpBuffer, DWORD nBytes, LPDWORD lpWritten, LPOVERLAPPED lpOv) {
        static std::atomic<int> logged_writes{0};
        if (logged_writes.fetch_add(1, std::memory_order_relaxed) < 5 && lpBuffer && nBytes > 0) {
            auto* b = reinterpret_cast<const uint8_t*>(lpBuffer);
            log_remote(BPDS_LOG_HID, "Virtual WriteFile(%p, len=%lu, id=0x%02x)",
                       h, static_cast<unsigned long>(nBytes), b[0]);
        }
        if (lpBuffer && nBytes > 0) {
            send_hid_output(lpBuffer, nBytes, 2 /* Virtual USB HID WriteFile */);
        }
        if (lpWritten) *lpWritten = nBytes;
        if (lpOv) {
            lpOv->Internal = 0;
            lpOv->InternalHigh = nBytes;
            if (lpOv->hEvent) SetEvent(lpOv->hEvent);
        }
        return TRUE;
    }

    BOOL get_overlapped_result(HANDLE h, LPOVERLAPPED lpOv, LPDWORD lpTransferred) {
        DWORD bytes = 64u;
        if (lpOv && lpOv->InternalHigh > 0) {
            bytes = static_cast<DWORD>(lpOv->InternalHigh);
        } else {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = handles_.find(h);
            if (it != handles_.end() && it->second.last_read_bytes > 0) {
                bytes = it->second.last_read_bytes;
            }
        }
        if (lpTransferred) *lpTransferred = bytes;
        return TRUE;
    }

    // HID.DLL virtual handlers
    BOOLEAN get_attributes(HANDLE h, BPDS_HIDD_ATTRIBUTES* attr) {
        if (!attr || !is_virtual_handle(h)) return FALSE;
        attr->Size = sizeof(BPDS_HIDD_ATTRIBUTES);
        attr->VendorID = DS5_VENDOR_ID;
        attr->ProductID = is_edge() ? DS5_EDGE_PRODUCT_ID : DS5_PRODUCT_ID;
        attr->VersionNumber = 0x0100;
        return TRUE;
    }

    BOOLEAN get_preparsed_data(HANDLE h, void** out_ppd) {
        if (!out_ppd || !is_virtual_handle(h)) return FALSE;
        if (*out_ppd) {
            std::lock_guard<std::mutex> lk(mu_);
            tagged_ppds_.insert(*out_ppd);
            log_remote(BPDS_LOG_HID, "Tagged real Wine preparsed data %p for Virtual USB DualSense", *out_ppd);
            return TRUE;
        }
        auto* ppd = new VirtualPreparsedData();
        ppd->magic = kVirtualPreparsedMagic;
        ppd->pid = is_edge() ? DS5_EDGE_PRODUCT_ID : DS5_PRODUCT_ID;
        *out_ppd = ppd;
        return TRUE;
    }

    bool is_virtual_preparsed(void* ppd) {
        if (!ppd) return false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (tagged_ppds_.find(ppd) != tagged_ppds_.end()) return true;
        }
        auto* v = reinterpret_cast<const VirtualPreparsedData*>(ppd);
        return v->magic == kVirtualPreparsedMagic;
    }

    BOOLEAN free_preparsed_data(void* ppd) {
        if (!ppd) return FALSE;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (tagged_ppds_.erase(ppd) > 0) return TRUE;
        }
        auto* v = reinterpret_cast<const VirtualPreparsedData*>(ppd);
        if (v->magic == kVirtualPreparsedMagic) {
            delete v;
            return TRUE;
        }
        return FALSE;
    }

    LONG get_caps(void* ppd, BPDS_HIDP_CAPS* caps) {
        if (!caps || !is_virtual_preparsed(ppd)) return static_cast<LONG>(0xC0110001u);
        USHORT orig_up = caps->UsagePage;
        USHORT orig_u  = caps->Usage;
        USHORT orig_in = caps->InputReportByteLength;
        USHORT orig_out = caps->OutputReportByteLength;
        USHORT orig_feat = caps->FeatureReportByteLength;
        // Guard against Wine handle reuse (e.g. dinput8 closed adopted DualSense handle and reopened Mouse/Keyboard)
        auto* v = reinterpret_cast<const VirtualPreparsedData*>(ppd);
        if (v->magic != kVirtualPreparsedMagic && orig_up == 0x0001 && (orig_u == 0x0002 || orig_u == 0x0006)) {
            log_remote(BPDS_LOG_HID, "HidP_GetCaps(%p): skipping mouse/kbd handle-reuse UP=0x%04x U=0x%04x", ppd, orig_up, orig_u);
            return 0x00110000L;
        }
        caps->UsagePage = 0x0001; // Generic Desktop Controls
        caps->Usage     = 0x0005; // Game Pad
        caps->InputReportByteLength = 64;
        caps->OutputReportByteLength = 48;
        caps->FeatureReportByteLength = 64;
        if (caps->NumberLinkCollectionNodes == 0) caps->NumberLinkCollectionNodes = 1;
        if (caps->NumberInputButtonCaps == 0) caps->NumberInputButtonCaps = 1;
        if (caps->NumberInputValueCaps == 0) caps->NumberInputValueCaps = 7;
        log_remote(BPDS_LOG_HID,
                   "Virtual HidP_GetCaps(%p): UP=0x%04x U=0x%04x len=%u/%u/%u -> UP=0x0001 U=0x0005 len=64/48/64",
                   ppd, orig_up, orig_u, orig_in, orig_out, orig_feat);
        return 0x00110000L; // HIDP_STATUS_SUCCESS
    }

    BOOLEAN get_feature(HANDLE h, PVOID buf, ULONG len) {
        if (!buf || len == 0 || !is_virtual_handle(h)) return FALSE;
        ensure_shm_mapped();
        auto* bytes = reinterpret_cast<uint8_t*>(buf);
        uint8_t report_id = bytes[0];
        size_t got = 0;
        if (shm_ && bpds_hid_shm_read_feature(shm_, report_id, bytes, len, &got)) {
            log_remote(BPDS_LOG_HID, "Virtual HidD_GetFeature(0x%02x, len=%lu) -> cached %zuB",
                       report_id, static_cast<unsigned long>(len), got);
            return TRUE;
        }
        // Safe fallback for uncached optional feature reports (0x05/0x09/0x20)
        std::memset(bytes + 1, 0, len - 1);
        if (report_id == 0x09u && len >= 20u) {
            // Canonical MAC fallback
            bytes[1] = 0x7Au; bytes[2] = 0x77u; bytes[3] = 0xF0u;
            bytes[4] = 0x49u; bytes[5] = 0x18u; bytes[6] = 0x10u;
        }
        log_remote(BPDS_LOG_HID, "Virtual HidD_GetFeature(0x%02x, len=%lu) -> synthetic fallback",
                   report_id, static_cast<unsigned long>(len));
        return TRUE;
    }

    BOOLEAN set_feature(HANDLE h, PVOID /*buf*/, ULONG /*len*/) {
        return is_virtual_handle(h) ? TRUE : FALSE;
    }

    BOOLEAN get_input_report(HANDLE h, PVOID buf, ULONG len) {
        DWORD read = 0;
        return read_input(h, buf, len, &read, nullptr) ? TRUE : FALSE;
    }

    static BOOLEAN write_wstr_buf(PVOID buf, ULONG len, const wchar_t* s) {
        if (!buf || len < sizeof(wchar_t)) return FALSE;
        size_t max_chars = (len / sizeof(wchar_t)) - 1;
        size_t n = std::wcslen(s);
        if (n > max_chars) n = max_chars;
        std::memcpy(buf, s, n * sizeof(wchar_t));
        reinterpret_cast<wchar_t*>(buf)[n] = L'\0';
        return TRUE;
    }

    BOOLEAN get_manufacturer_string(HANDLE h, PVOID buf, ULONG len) {
        if (!is_virtual_handle(h)) return FALSE;
        log_remote(BPDS_LOG_HID, "Virtual HidD_GetManufacturerString(%p)", h);
        return write_wstr_buf(buf, len, L"Sony Interactive Entertainment");
    }

    BOOLEAN get_product_string(HANDLE h, PVOID buf, ULONG len) {
        if (!is_virtual_handle(h)) return FALSE;
        log_remote(BPDS_LOG_HID, "Virtual HidD_GetProductString(%p)", h);
        return write_wstr_buf(buf, len, is_edge() ? L"DualSense Edge Wireless Controller"
                                                  : L"DualSense Wireless Controller");
    }

    BOOLEAN get_serial_string(HANDLE h, PVOID buf, ULONG len) {
        if (!is_virtual_handle(h)) return FALSE;
        log_remote(BPDS_LOG_HID, "Virtual HidD_GetSerialNumberString(%p)", h);
        return write_wstr_buf(buf, len, L"101849F0777A");
    }

private:
    void ensure_shm_mapped() {
        if (shm_) return;
        std::lock_guard<std::mutex> lk(shm_mu_);
        if (shm_) return;
        HANDLE f = CreateFileW(BPDS_HID_SHM_WIN_PATH, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            log_remote(BPDS_LOG_HID, "Failed to open SHM %ls (err=%lu)", BPDS_HID_SHM_WIN_PATH, GetLastError());
            return;
        }
        HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, sizeof(BpdsHidShm), nullptr);
        if (!m) {
            log_remote(BPDS_LOG_HID, "Failed to map SHM (err=%lu)", GetLastError());
            CloseHandle(f);
            return;
        }
        void* view = MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(BpdsHidShm));
        if (!view) {
            log_remote(BPDS_LOG_HID, "Failed to MapViewOfFile SHM (err=%lu)", GetLastError());
            CloseHandle(m);
            CloseHandle(f);
            return;
        }
        shm_file_ = f;
        shm_map_ = m;
        shm_ = reinterpret_cast<const volatile BpdsHidShm*>(view);
        log_remote(BPDS_LOG_HID, "Mapped %ls OK (magic=0x%08x conn=%u)",
                   BPDS_HID_SHM_WIN_PATH,
                   __atomic_load_n(&shm_->magic, __ATOMIC_ACQUIRE),
                   __atomic_load_n(&shm_->connected, __ATOMIC_ACQUIRE));
    }

    std::mutex mu_;
    std::mutex shm_mu_;
    HANDLE shm_file_ = INVALID_HANDLE_VALUE;
    HANDLE shm_map_ = nullptr;
    const volatile BpdsHidShm* shm_ = nullptr;
    std::unordered_map<HANDLE, VirtualHandleState> handles_;
    std::unordered_map<HDEVINFO, VirtualEnumState> enums_;
    std::unordered_set<void*> tagged_ppds_;
};

} // namespace bpds_win
