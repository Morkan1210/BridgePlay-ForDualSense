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

using FnCoreInit        = void(WINAPI*)();
using FnCoreHidAttr     = void(WINAPI*)(HANDLE, uint16_t, uint16_t);
using FnCoreHidSetOut   = BOOL(WINAPI*)(HANDLE, const void*, ULONG);
using FnHidGetAttr      = BOOLEAN(WINAPI*)(HANDLE, HIDD_ATTRIBUTES_MIN*);
using FnHidSetOutReport = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);

HMODULE g_real_hid = nullptr;
HMODULE g_core_mod = nullptr;
FnCoreInit g_core_init = nullptr;
FnCoreHidAttr g_core_hid_attr = nullptr;
FnCoreHidSetOut g_core_hid_set_out = nullptr;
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
            g_core_init = reinterpret_cast<FnCoreInit>(GetProcAddress(g_core_mod, "bpds_core_ensure_init"));
            g_core_hid_attr = reinterpret_cast<FnCoreHidAttr>(GetProcAddress(g_core_mod, "bpds_core_on_hid_get_attributes"));
            g_core_hid_set_out = reinterpret_cast<FnCoreHidSetOut>(GetProcAddress(g_core_mod, "bpds_core_on_hid_set_output_report"));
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

// Wrapped HidD_GetAttributes (index 2): registers DualSense / Edge HID handles with bpds_core
BOOLEAN WINAPI proxy_HidD_GetAttributes(HANDLE HidDeviceObject, HIDD_ATTRIBUTES_MIN* Attributes) {
    bpds_resolve_real_hid();
    auto orig = reinterpret_cast<FnHidGetAttr>(g_hid_real_fns[2]);
    BOOLEAN ok = orig ? orig(HidDeviceObject, Attributes) : FALSE;
    if (ok && Attributes && g_core_hid_attr) {
        g_core_hid_attr(HidDeviceObject, Attributes->VendorID, Attributes->ProductID);
    }
    return ok;
}

// Wrapped HidD_SetOutputReport (index 19): forwards DualSense 0x02/0x31 output reports via bpds_core
BOOLEAN WINAPI proxy_HidD_SetOutputReport(HANDLE HidDeviceObject, PVOID ReportBuffer, ULONG ReportBufferLength) {
    bpds_resolve_real_hid();
    if (g_core_hid_set_out && g_core_hid_set_out(HidDeviceObject, ReportBuffer, ReportBufferLength)) {
        return TRUE;
    }
    auto orig = reinterpret_cast<FnHidSetOutReport>(g_hid_real_fns[19]);
    return orig ? orig(HidDeviceObject, ReportBuffer, ReportBufferLength) : FALSE;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self_mod = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}

} // extern "C"

// Pure x86_64 Win64 ABI-preserving lazy tail-jump forwarder thunks for the other 42 hid.dll exports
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

DEFINE_HID_THUNK(HidD_FlushQueue, 0)
DEFINE_HID_THUNK(HidD_FreePreparsedData, 1)
DEFINE_HID_THUNK(HidD_GetConfiguration, 3)
DEFINE_HID_THUNK(HidD_GetFeature, 4)
DEFINE_HID_THUNK(HidD_GetHidGuid, 5)
DEFINE_HID_THUNK(HidD_GetIndexedString, 6)
DEFINE_HID_THUNK(HidD_GetInputReport, 7)
DEFINE_HID_THUNK(HidD_GetManufacturerString, 8)
DEFINE_HID_THUNK(HidD_GetMsGenreDescriptor, 9)
DEFINE_HID_THUNK(HidD_GetNumInputBuffers, 10)
DEFINE_HID_THUNK(HidD_GetPhysicalDescriptor, 11)
DEFINE_HID_THUNK(HidD_GetPreparsedData, 12)
DEFINE_HID_THUNK(HidD_GetProductString, 13)
DEFINE_HID_THUNK(HidD_GetSerialNumberString, 14)
DEFINE_HID_THUNK(HidD_Hello, 15)
DEFINE_HID_THUNK(HidD_SetConfiguration, 16)
DEFINE_HID_THUNK(HidD_SetFeature, 17)
DEFINE_HID_THUNK(HidD_SetNumInputBuffers, 18)
DEFINE_HID_THUNK(HidP_GetButtonCaps, 20)
DEFINE_HID_THUNK(HidP_GetCaps, 21)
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
