#include <windows.h>
#include <cstdint>
#include <mutex>
#include <string>

#include "win64/bpds_core_api.h"

namespace {

struct HIDD_ATTRIBUTES_MIN {
    ULONG  Size;
    USHORT VendorID;
    USHORT ProductID;
    USHORT VersionNumber;
};

using FnCoreInit            = void(WINAPI*)();
using FnCoreHidAttr         = void(WINAPI*)(HANDLE, uint16_t, uint16_t);
using FnCoreHidSetOut       = BOOL(WINAPI*)(HANDLE, const void*, ULONG);
using FnCoreVhidIsHandle    = BOOL(WINAPI*)(HANDLE);
using FnCoreVhidIsPpd       = BOOL(WINAPI*)(void*);
using FnCoreVhidGetAttr     = BOOLEAN(WINAPI*)(HANDLE, void*);
using FnCoreVhidGetPpd      = BOOLEAN(WINAPI*)(HANDLE, void**);
using FnCoreVhidFreePpd     = BOOLEAN(WINAPI*)(void*);
using FnCoreVhidGetCaps     = LONG(WINAPI*)(void*, void*);
using FnCoreVhidGetFeat     = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using FnCoreVhidSetFeat     = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using FnCoreVhidGetInRep    = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using FnCoreVhidGetStr      = BOOLEAN(WINAPI*)(HANDLE, int, PVOID, ULONG);

using FnHidFlushQueue       = BOOLEAN(WINAPI*)(HANDLE);
using FnHidFreePpd          = BOOLEAN(WINAPI*)(void*);
using FnHidGetAttr          = BOOLEAN(WINAPI*)(HANDLE, HIDD_ATTRIBUTES_MIN*);
using FnHidGetFeat          = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using FnHidGetInRep         = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using FnHidGetStr           = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using FnHidGetPpd           = BOOLEAN(WINAPI*)(HANDLE, void**);
using FnHidSetFeat          = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using FnHidSetNumBuf        = BOOLEAN(WINAPI*)(HANDLE, ULONG);
using FnHidSetOutReport     = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using FnHidPGetCaps         = LONG(WINAPI*)(void*, void*);

HMODULE g_real_hid = nullptr;
HMODULE g_core_mod = nullptr;
FnCoreInit         g_core_init = nullptr;
FnCoreHidAttr      g_core_hid_attr = nullptr;
FnCoreHidSetOut    g_core_hid_set_out = nullptr;
FnCoreVhidIsHandle g_vhid_is_handle = nullptr;
FnCoreVhidIsPpd    g_vhid_is_ppd = nullptr;
FnCoreVhidGetAttr  g_vhid_get_attr = nullptr;
FnCoreVhidGetPpd   g_vhid_get_ppd = nullptr;
FnCoreVhidFreePpd  g_vhid_free_ppd = nullptr;
FnCoreVhidGetCaps  g_vhid_get_caps = nullptr;
FnCoreVhidGetFeat  g_vhid_get_feat = nullptr;
FnCoreVhidSetFeat  g_vhid_set_feat = nullptr;
FnCoreVhidGetInRep g_vhid_get_in_rep = nullptr;
FnCoreVhidGetStr   g_vhid_get_str = nullptr;

std::once_flag g_hid_once;
std::once_flag g_core_once;

constexpr const char* kHidExportNames[44] = {
    "HidD_FlushQueue", "HidD_FreePreparsedData", "HidD_GetAttributes", "HidD_GetConfiguration",
    "HidD_GetFeature", "HidD_GetHidGuid", "HidD_GetIndexedString", "HidD_GetInputReport",
    "HidD_GetManufacturerString", "HidD_GetMsGenreDescriptor", "HidD_GetNumInputBuffers",
    "HidD_GetPhysicalDescriptor", "HidD_GetPreparsedData", "HidD_GetProductString",
    "HidD_GetSerialNumberString", "HidD_Hello", "HidD_SetConfiguration", "HidD_SetFeature",
    "HidD_SetNumInputBuffers", "HidD_SetOutputReport", "HidP_GetButtonCaps", "HidP_GetCaps",
    "HidP_GetData", "HidP_GetExtendedAttributes", "HidP_GetLinkCollectionNodes",
    "HidP_GetScaledUsageValue", "HidP_GetSpecificButtonCaps", "HidP_GetSpecificValueCaps",
    "HidP_GetUsageValue", "HidP_GetUsageValueArray", "HidP_GetUsages", "HidP_GetUsagesEx",
    "HidP_GetValueCaps", "HidP_InitializeReportForID", "HidP_MaxDataListLength",
    "HidP_MaxUsageListLength", "HidP_SetData", "HidP_SetScaledUsageValue",
    "HidP_SetUsageValue", "HidP_SetUsageValueArray", "HidP_SetUsages",
    "HidP_TranslateUsagesToI8042ScanCodes", "HidP_UnsetUsages", "HidP_UsageListDifference"
};

HMODULE g_self_mod = nullptr;

void load_core_once() {
    std::call_once(g_core_once, []() {
        wchar_t dir[MAX_PATH]{};
        GetModuleFileNameW(g_self_mod, dir, MAX_PATH);
        std::wstring path(dir);
        size_t sl = path.find_last_of(L"\\/");
        if (sl != std::wstring::npos) path.resize(sl + 1);
        else path.clear();
        path += L"bpds_core.dll";
        g_core_mod = LoadLibraryW(path.c_str());
        if (g_core_mod) {
            g_core_init       = reinterpret_cast<FnCoreInit>(GetProcAddress(g_core_mod, "bpds_core_ensure_init"));
            g_core_hid_attr   = reinterpret_cast<FnCoreHidAttr>(GetProcAddress(g_core_mod, "bpds_core_on_hid_get_attributes"));
            g_core_hid_set_out= reinterpret_cast<FnCoreHidSetOut>(GetProcAddress(g_core_mod, "bpds_core_on_hid_set_output_report"));
            g_vhid_is_handle  = reinterpret_cast<FnCoreVhidIsHandle>(GetProcAddress(g_core_mod, "bpds_core_vhid_is_handle"));
            g_vhid_is_ppd     = reinterpret_cast<FnCoreVhidIsPpd>(GetProcAddress(g_core_mod, "bpds_core_vhid_is_preparsed"));
            g_vhid_get_attr   = reinterpret_cast<FnCoreVhidGetAttr>(GetProcAddress(g_core_mod, "bpds_core_vhid_get_attributes"));
            g_vhid_get_ppd    = reinterpret_cast<FnCoreVhidGetPpd>(GetProcAddress(g_core_mod, "bpds_core_vhid_get_preparsed"));
            g_vhid_free_ppd   = reinterpret_cast<FnCoreVhidFreePpd>(GetProcAddress(g_core_mod, "bpds_core_vhid_free_preparsed"));
            g_vhid_get_caps   = reinterpret_cast<FnCoreVhidGetCaps>(GetProcAddress(g_core_mod, "bpds_core_vhid_get_caps"));
            g_vhid_get_feat   = reinterpret_cast<FnCoreVhidGetFeat>(GetProcAddress(g_core_mod, "bpds_core_vhid_get_feature"));
            g_vhid_set_feat   = reinterpret_cast<FnCoreVhidSetFeat>(GetProcAddress(g_core_mod, "bpds_core_vhid_set_feature"));
            g_vhid_get_in_rep = reinterpret_cast<FnCoreVhidGetInRep>(GetProcAddress(g_core_mod, "bpds_core_vhid_get_input_report"));
            g_vhid_get_str    = reinterpret_cast<FnCoreVhidGetStr>(GetProcAddress(g_core_mod, "bpds_core_vhid_get_string"));
            if (g_core_init) g_core_init();
        }
    });
}

} // namespace

extern "C" {

void* g_hid_real_fns[44]{};

void bpds_resolve_real_hid(void) {
    std::call_once(g_hid_once, []() {
        wchar_t sys[MAX_PATH]{};
        UINT n = GetSystemDirectoryW(sys, MAX_PATH);
        std::wstring real = (n > 0 && n < MAX_PATH) ? (std::wstring(sys, n) + L"\\hid.dll")
                                                    : L"C:\\Windows\\System32\\hid.dll";
        g_real_hid = LoadLibraryW(real.c_str());
        if (g_real_hid) {
            for (int i = 0; i < 44; ++i) {
                g_hid_real_fns[i] = reinterpret_cast<void*>(GetProcAddress(g_real_hid, kHidExportNames[i]));
            }
        }
    });
    load_core_once();
}

// 0: HidD_FlushQueue
BOOLEAN WINAPI proxy_HidD_FlushQueue(HANDLE h) {
    bpds_resolve_real_hid();
    if (g_vhid_is_handle && g_vhid_is_handle(h)) return TRUE;
    auto orig = reinterpret_cast<FnHidFlushQueue>(g_hid_real_fns[0]);
    return orig ? orig(h) : FALSE;
}

// 1: HidD_FreePreparsedData
BOOLEAN WINAPI proxy_HidD_FreePreparsedData(void* ppd) {
    bpds_resolve_real_hid();
    if (g_vhid_is_ppd && g_vhid_is_ppd(ppd) && g_vhid_free_ppd) {
        g_vhid_free_ppd(ppd);
    }
    auto orig = reinterpret_cast<FnHidFreePpd>(g_hid_real_fns[1]);
    return orig ? orig(ppd) : FALSE;
}

// 2: HidD_GetAttributes
BOOLEAN WINAPI proxy_HidD_GetAttributes(HANDLE HidDeviceObject, HIDD_ATTRIBUTES_MIN* Attributes) {
    bpds_resolve_real_hid();
    auto orig = reinterpret_cast<FnHidGetAttr>(g_hid_real_fns[2]);
    BOOLEAN ok = orig ? orig(HidDeviceObject, Attributes) : FALSE;
    if (ok && Attributes && g_core_hid_attr) {
        g_core_hid_attr(HidDeviceObject, Attributes->VendorID, Attributes->ProductID);
    }
    if (g_vhid_is_handle && g_vhid_is_handle(HidDeviceObject) && g_vhid_get_attr) {
        return g_vhid_get_attr(HidDeviceObject, Attributes);
    }
    return ok;
}

// 4: HidD_GetFeature
BOOLEAN WINAPI proxy_HidD_GetFeature(HANDLE h, PVOID buf, ULONG len) {
    bpds_resolve_real_hid();
    if (g_vhid_is_handle && g_vhid_is_handle(h) && g_vhid_get_feat) {
        return g_vhid_get_feat(h, buf, len);
    }
    auto orig = reinterpret_cast<FnHidGetFeat>(g_hid_real_fns[4]);
    return orig ? orig(h, buf, len) : FALSE;
}

// 7: HidD_GetInputReport
BOOLEAN WINAPI proxy_HidD_GetInputReport(HANDLE h, PVOID buf, ULONG len) {
    bpds_resolve_real_hid();
    if (g_vhid_is_handle && g_vhid_is_handle(h) && g_vhid_get_in_rep) {
        return g_vhid_get_in_rep(h, buf, len);
    }
    auto orig = reinterpret_cast<FnHidGetInRep>(g_hid_real_fns[7]);
    return orig ? orig(h, buf, len) : FALSE;
}

// 8: HidD_GetManufacturerString
BOOLEAN WINAPI proxy_HidD_GetManufacturerString(HANDLE h, PVOID buf, ULONG len) {
    bpds_resolve_real_hid();
    if (g_vhid_is_handle && g_vhid_is_handle(h) && g_vhid_get_str) {
        return g_vhid_get_str(h, 0, buf, len);
    }
    auto orig = reinterpret_cast<FnHidGetStr>(g_hid_real_fns[8]);
    return orig ? orig(h, buf, len) : FALSE;
}

// 12: HidD_GetPreparsedData
BOOLEAN WINAPI proxy_HidD_GetPreparsedData(HANDLE h, void** out_ppd) {
    bpds_resolve_real_hid();
    auto orig = reinterpret_cast<FnHidGetPpd>(g_hid_real_fns[12]);
    if (g_vhid_is_handle && g_vhid_is_handle(h)) {
        // Prefer real Wine preparsed data (so HidP_GetButtonCaps/ValueCaps work!) and tag it in bpds_core
        BOOLEAN ok = orig ? orig(h, out_ppd) : FALSE;
        if (ok && out_ppd && *out_ppd && g_vhid_get_ppd) {
            g_vhid_get_ppd(h, out_ppd); // tags *out_ppd as virtual DualSense ppd
            return TRUE;
        }
        if (g_vhid_get_ppd) return g_vhid_get_ppd(h, out_ppd);
    }
    return orig ? orig(h, out_ppd) : FALSE;
}

// 13: HidD_GetProductString
BOOLEAN WINAPI proxy_HidD_GetProductString(HANDLE h, PVOID buf, ULONG len) {
    bpds_resolve_real_hid();
    if (g_vhid_is_handle && g_vhid_is_handle(h) && g_vhid_get_str) {
        return g_vhid_get_str(h, 1, buf, len);
    }
    auto orig = reinterpret_cast<FnHidGetStr>(g_hid_real_fns[13]);
    return orig ? orig(h, buf, len) : FALSE;
}

// 14: HidD_GetSerialNumberString
BOOLEAN WINAPI proxy_HidD_GetSerialNumberString(HANDLE h, PVOID buf, ULONG len) {
    bpds_resolve_real_hid();
    if (g_vhid_is_handle && g_vhid_is_handle(h) && g_vhid_get_str) {
        return g_vhid_get_str(h, 2, buf, len);
    }
    auto orig = reinterpret_cast<FnHidGetStr>(g_hid_real_fns[14]);
    return orig ? orig(h, buf, len) : FALSE;
}

// 17: HidD_SetFeature
BOOLEAN WINAPI proxy_HidD_SetFeature(HANDLE h, PVOID buf, ULONG len) {
    bpds_resolve_real_hid();
    if (g_vhid_is_handle && g_vhid_is_handle(h) && g_vhid_set_feat) {
        return g_vhid_set_feat(h, buf, len);
    }
    auto orig = reinterpret_cast<FnHidSetFeat>(g_hid_real_fns[17]);
    return orig ? orig(h, buf, len) : FALSE;
}

// 18: HidD_SetNumInputBuffers
BOOLEAN WINAPI proxy_HidD_SetNumInputBuffers(HANDLE h, ULONG n) {
    bpds_resolve_real_hid();
    if (g_vhid_is_handle && g_vhid_is_handle(h)) return TRUE;
    auto orig = reinterpret_cast<FnHidSetNumBuf>(g_hid_real_fns[18]);
    return orig ? orig(h, n) : FALSE;
}

// 19: HidD_SetOutputReport
BOOLEAN WINAPI proxy_HidD_SetOutputReport(HANDLE HidDeviceObject, PVOID ReportBuffer, ULONG ReportBufferLength) {
    bpds_resolve_real_hid();
    if (g_core_hid_set_out && g_core_hid_set_out(HidDeviceObject, ReportBuffer, ReportBufferLength)) {
        return TRUE;
    }
    auto orig = reinterpret_cast<FnHidSetOutReport>(g_hid_real_fns[19]);
    return orig ? orig(HidDeviceObject, ReportBuffer, ReportBufferLength) : FALSE;
}

// 21: HidP_GetCaps
LONG WINAPI proxy_HidP_GetCaps(void* ppd, void* caps) {
    bpds_resolve_real_hid();
    auto orig = reinterpret_cast<FnHidPGetCaps>(g_hid_real_fns[21]);
    LONG rc = orig ? orig(ppd, caps) : static_cast<LONG>(0xC0110001u);
    if (g_vhid_is_ppd && g_vhid_is_ppd(ppd) && g_vhid_get_caps) {
        return g_vhid_get_caps(ppd, caps);
    }
    return rc;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self_mod = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}

} // extern "C"

// Pure x86_64 Win64 ABI-preserving lazy tail-jump forwarder thunks for the remaining hid.dll exports
#define DEFINE_HID_THUNK(name, idx) \
    __asm__( \
        ".text\n" \
        ".globl proxy_" #name "\n" \
        "proxy_" #name ":\n" \
        "  movq g_hid_real_fns+" #idx "*8(%rip), %rax\n" \
        "  testq %rax, %rax\n" \
        "  jnz 1f\n" \
        "  subq $104, %rsp\n" \
        "  movq %rcx, 32(%rsp)\n" \
        "  movq %rdx, 40(%rsp)\n" \
        "  movq %r8,  48(%rsp)\n" \
        "  movq %r9,  56(%rsp)\n" \
        "  movdqu %xmm0, 64(%rsp)\n" \
        "  movdqu %xmm1, 80(%rsp)\n" \
        "  call bpds_resolve_real_hid\n" \
        "  movdqu 80(%rsp), %xmm1\n" \
        "  movdqu 64(%rsp), %xmm0\n" \
        "  movq 56(%rsp), %r9\n" \
        "  movq 48(%rsp), %r8\n" \
        "  movq 40(%rsp), %rdx\n" \
        "  movq 32(%rsp), %rcx\n" \
        "  addq $104, %rsp\n" \
        "  movq g_hid_real_fns+" #idx "*8(%rip), %rax\n" \
        "  testq %rax, %rax\n" \
        "  jz 2f\n" \
        "1: jmpq *%rax\n" \
        "2: xorl %eax, %eax\n" \
        "  retq\n" \
    );

DEFINE_HID_THUNK(HidD_GetConfiguration, 3)
DEFINE_HID_THUNK(HidD_GetHidGuid, 5)
DEFINE_HID_THUNK(HidD_GetIndexedString, 6)
DEFINE_HID_THUNK(HidD_GetMsGenreDescriptor, 9)
DEFINE_HID_THUNK(HidD_GetNumInputBuffers, 10)
DEFINE_HID_THUNK(HidD_GetPhysicalDescriptor, 11)
DEFINE_HID_THUNK(HidD_Hello, 15)
DEFINE_HID_THUNK(HidD_SetConfiguration, 16)
DEFINE_HID_THUNK(HidP_GetButtonCaps, 20)
DEFINE_HID_THUNK(HidP_GetData, 22)
DEFINE_HID_THUNK(HidP_GetExtendedAttributes, 23)
DEFINE_HID_THUNK(HidP_GetLinkCollectionNodes, 24)
DEFINE_HID_THUNK(HidP_GetScaledUsageValue, 25)
DEFINE_HID_THUNK(HidP_GetSpecificButtonCaps, 26)
DEFINE_HID_THUNK(HidP_GetSpecificValueCaps, 27)
DEFINE_HID_THUNK(HidP_GetUsageValue, 28)
DEFINE_HID_THUNK(HidP_GetUsageValueArray, 29)
DEFINE_HID_THUNK(HidP_GetUsages, 30)
DEFINE_HID_THUNK(HidP_GetUsagesEx, 31)
DEFINE_HID_THUNK(HidP_GetValueCaps, 32)
DEFINE_HID_THUNK(HidP_InitializeReportForID, 33)
DEFINE_HID_THUNK(HidP_MaxDataListLength, 34)
DEFINE_HID_THUNK(HidP_MaxUsageListLength, 35)
DEFINE_HID_THUNK(HidP_SetData, 36)
DEFINE_HID_THUNK(HidP_SetScaledUsageValue, 37)
DEFINE_HID_THUNK(HidP_SetUsageValue, 38)
DEFINE_HID_THUNK(HidP_SetUsageValueArray, 39)
DEFINE_HID_THUNK(HidP_SetUsages, 40)
DEFINE_HID_THUNK(HidP_TranslateUsagesToI8042ScanCodes, 41)
DEFINE_HID_THUNK(HidP_UnsetUsages, 42)
DEFINE_HID_THUNK(HidP_UsageListDifference, 43)
