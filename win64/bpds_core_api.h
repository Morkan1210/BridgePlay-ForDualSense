#pragma once

#include <windows.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Exported by bpds_core.dll and called by hid.dll & mmdevapi.dll thin proxies
void WINAPI bpds_core_ensure_init(void);
void WINAPI bpds_core_on_hid_get_attributes(HANDLE hid_handle, uint16_t vid, uint16_t pid);
BOOL WINAPI bpds_core_on_hid_set_output_report(HANDLE hid_handle, const void* buf, ULONG len);
HRESULT WINAPI bpds_core_wrap_mmdev_enumerator(void* raw_enum, void** out_wrapped);

// v1.1 Virtual USB DualSense Raw HID bridge exports (called by hid.dll proxy)
BOOL WINAPI bpds_core_vhid_is_handle(HANDLE hid_handle);
BOOL WINAPI bpds_core_vhid_is_preparsed(void* ppd);
BOOLEAN WINAPI bpds_core_vhid_get_attributes(HANDLE hid_handle, void* out_attr);
BOOLEAN WINAPI bpds_core_vhid_get_preparsed(HANDLE hid_handle, void** out_ppd);
BOOLEAN WINAPI bpds_core_vhid_free_preparsed(void* ppd);
LONG WINAPI bpds_core_vhid_get_caps(void* ppd, void* out_caps);
BOOLEAN WINAPI bpds_core_vhid_get_feature(HANDLE hid_handle, PVOID buf, ULONG len);
BOOLEAN WINAPI bpds_core_vhid_set_feature(HANDLE hid_handle, PVOID buf, ULONG len);
BOOLEAN WINAPI bpds_core_vhid_get_input_report(HANDLE hid_handle, PVOID buf, ULONG len);
BOOLEAN WINAPI bpds_core_vhid_get_string(HANDLE hid_handle, int kind, PVOID buf, ULONG len);

#ifdef __cplusplus
}
#endif
