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

#ifdef __cplusplus
}
#endif
