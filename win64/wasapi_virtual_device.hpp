#pragma once

#include <winsock2.h>
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <propidl.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <thread>
#include <vector>

#include "protocol/bpds_ipc.h"

namespace bpds_win {

// Implemented in bpds_core.cpp
void log_remote(uint32_t category, const char* fmt, ...);
bool is_controller_connected();
bool is_usb_audio_managed();
bool is_usb_direct_passthrough();
void get_container_guid(GUID* out_guid);
void send_audio_4ch(const int16_t* pcm4ch, uint16_t frames, uint8_t ch_flags, uint16_t epoch);
void send_audio_ctrl(uint8_t path, uint8_t spk_vol, uint8_t hp_vol, uint8_t hap_vol);

inline constexpr const wchar_t* kVirtualDs5EndpointId = L"{0.0.0.00000000}.{d5b70001-504e-5900-4453-35415544494f}";

// Inline GUIDs / PROPERTYKEYs to avoid missing MinGW link symbols
inline constexpr GUID kClsidMMDeviceEnumerator = {0xBCDE0395u, 0xE52Fu, 0x467Cu, {0x8Eu, 0x3Du, 0xC4u, 0x57u, 0x92u, 0x91u, 0x69u, 0x2Eu}};
inline constexpr GUID kIidIMMDeviceEnumerator  = {0xA95664D2u, 0x9614u, 0x4F35u, {0xA7u, 0x46u, 0xDEu, 0x8Du, 0xB6u, 0x36u, 0x17u, 0xE6u}};
inline constexpr GUID kIidIMMDeviceCollection  = {0x0BD7A1BEu, 0x7A1Au, 0x44DBu, {0x83u, 0x97u, 0xCCu, 0x53u, 0x92u, 0x38u, 0x7Bu, 0x5Eu}};
inline constexpr GUID kIidIMMDevice            = {0xD666063Fu, 0x1587u, 0x4E43u, {0x81u, 0xF1u, 0xB9u, 0x48u, 0xE8u, 0x07u, 0x36u, 0x3Fu}};
inline constexpr GUID kIidIPropertyStore       = {0x886D8EEBu, 0x8CF2u, 0x4446u, {0x8Du, 0x02u, 0xCDu, 0xBAu, 0x1Du, 0xBDu, 0xCFu, 0x99u}};
inline constexpr GUID kIidIAudioClient         = {0x1CB9AD4Cu, 0xDBFAu, 0x4C32u, {0xB1u, 0x78u, 0xC2u, 0xF5u, 0x68u, 0xA7u, 0x03u, 0xB2u}};
inline constexpr GUID kIidIAudioRenderClient   = {0xF294ACFCu, 0x3146u, 0x4483u, {0xA7u, 0xBFu, 0xADu, 0xDCu, 0xA7u, 0xC2u, 0x60u, 0xE2u}};
inline constexpr GUID kIidIAudioClock          = {0xCD63314Fu, 0x3FBAu, 0x4A1Bu, {0x81u, 0x2Cu, 0xEFu, 0x96u, 0x35u, 0x87u, 0x28u, 0xE7u}};
inline constexpr GUID kIidISimpleAudioVolume   = {0x87CE5498u, 0x68D6u, 0x44E5u, {0x92u, 0x15u, 0x6Du, 0xA4u, 0x7Eu, 0xF8u, 0x83u, 0xD8u}};

inline constexpr GUID kSubFormatFloat = {0x00000003u, 0x0000u, 0x0010u, {0x80u, 0x00u, 0x00u, 0xAAu, 0x00u, 0x38u, 0x9Bu, 0x71u}};

inline constexpr PROPERTYKEY kPkeyContainerId  = {{0x8C7ED206u, 0x3F8Au, 0x4827u, {0xB3u, 0xABu, 0xAEu, 0x9Eu, 0x1Fu, 0xAEu, 0xFCu, 0x6Cu}}, 2};
inline constexpr PROPERTYKEY kPkeyFriendlyName = {{0xA45C254Eu, 0xDF1Cu, 0x4EFDu, {0x80u, 0x20u, 0x67u, 0xD1u, 0x46u, 0xA8u, 0x50u, 0xE0u}}, 14};
inline constexpr PROPERTYKEY kPkeyIfaceName    = {{0x026E516Eu, 0xB814u, 0x414Bu, {0x83u, 0xCDu, 0x85u, 0x6Du, 0x6Fu, 0xEFu, 0x48u, 0x22u}}, 2};
inline constexpr PROPERTYKEY kPkeyFormFactor   = {{0x1DA5D803u, 0xD492u, 0x4EDDu, {0x8Cu, 0x23u, 0xE0u, 0xC0u, 0xFFu, 0xEEu, 0x7Fu, 0x0Eu}}, 0};
inline constexpr PROPERTYKEY kPkeyDeviceFormat = {{0xF19F064Du, 0x082Cu, 0x4E27u, {0xBCu, 0x73u, 0x68u, 0x82u, 0xA1u, 0xBBu, 0x8Eu, 0x4Cu}}, 0};

inline std::mutex g_notify_mutex;
inline std::vector<IMMNotificationClient*> g_notify_clients;
inline std::atomic<uint16_t> g_client_epoch{1};

inline void notify_hotplug(bool connected) {
    std::vector<IMMNotificationClient*> snap;
    {
        std::lock_guard<std::mutex> lk(g_notify_mutex);
        snap.reserve(g_notify_clients.size());
        for (IMMNotificationClient* c : g_notify_clients) {
            if (c) { c->AddRef(); snap.push_back(c); }
        }
    }
    if (!snap.empty()) {
        log_remote(BPDS_LOG_WASAPI, "Hotplug notify: DualSense connected=%d (%zu clients)", connected ? 1 : 0, snap.size());
    }
    for (IMMNotificationClient* c : snap) {
        if (connected) {
            c->OnDeviceAdded(kVirtualDs5EndpointId);
            c->OnDeviceStateChanged(kVirtualDs5EndpointId, DEVICE_STATE_ACTIVE);
        } else {
            c->OnDeviceStateChanged(kVirtualDs5EndpointId, DEVICE_STATE_UNPLUGGED);
        }
        c->Release();
    }
}

inline void notify_default_output_changed() {
    // Query Wine's updated default eRender endpoint ID and broadcast OnDefaultDeviceChanged
    // so running games switch live to/from AirPods when macOS Default Output changes!
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&en))) || !en) {
        return;
    }
    IMMDevice* def_dev = nullptr;
    LPWSTR dev_id = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def_dev)) && def_dev) {
        def_dev->GetId(&dev_id);
        def_dev->Release();
    }
    en->Release();
    if (!dev_id) return;

    std::vector<IMMNotificationClient*> snap;
    {
        std::lock_guard<std::mutex> lk(g_notify_mutex);
        snap.reserve(g_notify_clients.size());
        for (IMMNotificationClient* c : g_notify_clients) {
            if (c) { c->AddRef(); snap.push_back(c); }
        }
    }
    if (!snap.empty()) {
        log_remote(BPDS_LOG_WASAPI, "Broadcast OnDefaultDeviceChanged -> %ls (%zu clients)", dev_id, snap.size());
    }
    for (IMMNotificationClient* c : snap) {
        c->OnDefaultDeviceChanged(eRender, eConsole, dev_id);
        c->OnDefaultDeviceChanged(eRender, eMultimedia, dev_id);
        c->Release();
    }
    CoTaskMemFree(dev_id);
}

inline WAVEFORMATEXTENSIBLE* alloc_ds5_4ch_format() {
    auto* wf = static_cast<WAVEFORMATEXTENSIBLE*>(CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE)));
    if (!wf) return nullptr;
    std::memset(wf, 0, sizeof(*wf));
    wf->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf->Format.nChannels = 4;
    wf->Format.nSamplesPerSec = 48000;
    wf->Format.wBitsPerSample = 32;
    wf->Format.nBlockAlign = 16;
    wf->Format.nAvgBytesPerSec = 48000 * 16;
    wf->Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf->Samples.wValidBitsPerSample = 32;
    wf->dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
    wf->SubFormat = kSubFormatFloat;
    return wf;
}

inline bool is_wine_raw_dualsense_device(IMMDevice* dev) {
    if (!dev) return false;
    IPropertyStore* ps = nullptr;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &ps)) || !ps) return false;
    PROPVARIANT pv{};
    PropVariantInit(&pv);
    bool match = false;
    if (SUCCEEDED(ps->GetValue(kPkeyFriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        if (std::wcsstr(pv.pwszVal, L"DualSense") != nullptr ||
            std::wcsstr(pv.pwszVal, L"Wireless Controller") != nullptr) {
            match = true;
        }
    }
    PropVariantClear(&pv);
    ps->Release();
    return match;
}

// Wraps real USB DualSense Microphone capture device so DEVPKEY_Device_ContainerId returns VT_CLSID!
class ContainerIdPropertyStore final : public IPropertyStore {
public:
    explicit ContainerIdPropertyStore(IPropertyStore* inner) : inner_(inner) {}
    ~ContainerIdPropertyStore() { if (inner_) inner_->Release(); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == kIidIPropertyStore) {
            *ppv = static_cast<IPropertyStore*>(this);
            AddRef();
            return S_OK;
        }
        return inner_ ? inner_->QueryInterface(riid, ppv) : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE GetCount(DWORD* cProps) override {
        return inner_ ? inner_->GetCount(cProps) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetAt(DWORD iProp, PROPERTYKEY* pkey) override {
        return inner_ ? inner_->GetAt(iProp, pkey) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetValue(REFPROPERTYKEY key, PROPVARIANT* pv) override {
        if (!pv) return E_POINTER;
        if (IsEqualGUID(key.fmtid, kPkeyContainerId.fmtid) && key.pid == kPkeyContainerId.pid) {
            PropVariantInit(pv);
            auto* g = static_cast<GUID*>(CoTaskMemAlloc(sizeof(GUID)));
            if (!g) return E_OUTOFMEMORY;
            get_container_guid(g);
            pv->vt = VT_CLSID;
            pv->puuid = g;
            return S_OK;
        }
        if (IsEqualGUID(key.fmtid, kPkeyDeviceFormat.fmtid) && key.pid == kPkeyDeviceFormat.pid) {
            HRESULT hr = inner_ ? inner_->GetValue(key, pv) : E_FAIL;
            if (FAILED(hr) || pv->vt == VT_EMPTY) {
                PropVariantInit(pv);
                auto* wf = alloc_ds5_4ch_format();
                if (!wf) return E_OUTOFMEMORY;
                pv->vt = VT_BLOB;
                pv->blob.cbSize = sizeof(WAVEFORMATEXTENSIBLE);
                pv->blob.pBlobData = reinterpret_cast<BYTE*>(wf);
                return S_OK;
            }
            return hr;
        }
        return inner_ ? inner_->GetValue(key, pv) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE SetValue(REFPROPERTYKEY k, REFPROPVARIANT v) override {
        return inner_ ? inner_->SetValue(k, v) : STG_E_ACCESSDENIED;
    }
    HRESULT STDMETHODCALLTYPE Commit() override {
        return inner_ ? inner_->Commit() : STG_E_ACCESSDENIED;
    }

private:
    std::atomic<ULONG> ref_{1};
    IPropertyStore* inner_;
};

class WrappedPhysicalDevice final : public IMMDevice {
public:
    explicit WrappedPhysicalDevice(IMMDevice* inner) : inner_(inner) {}
    ~WrappedPhysicalDevice() { if (inner_) inner_->Release(); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == kIidIMMDevice) {
            *ppv = static_cast<IMMDevice*>(this);
            AddRef();
            return S_OK;
        }
        return inner_ ? inner_->QueryInterface(riid, ppv) : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Activate(REFIID iid, DWORD ctx, PROPVARIANT* p, void** pp) override {
        if (!inner_) return E_FAIL;
        HRESULT hr = inner_->Activate(iid, ctx, p, pp);
        if (SUCCEEDED(hr) && pp && *pp && IsEqualGUID(iid, kIidIAudioClient)) {
            auto* ac = reinterpret_cast<IAudioClient*>(*pp);
            WAVEFORMATEX* mf = nullptr;
            if (SUCCEEDED(ac->GetMixFormat(&mf)) && mf) {
                log_remote(BPDS_LOG_USB, "Physical USB IMMDevice::Activate(IAudioClient) -> OK (Wine mixFormat ch=%u rate=%u bits=%u)",
                           mf->nChannels, mf->nSamplesPerSec, mf->wBitsPerSample);
                CoTaskMemFree(mf);
            } else {
                log_remote(BPDS_LOG_USB, "Physical USB IMMDevice::Activate(IAudioClient) -> OK (GetMixFormat failed)");
            }
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE OpenPropertyStore(DWORD access, IPropertyStore** pp) override {
        if (!inner_ || !pp) return E_POINTER;
        IPropertyStore* raw = nullptr;
        HRESULT hr = inner_->OpenPropertyStore(access, &raw);
        if (SUCCEEDED(hr) && raw) {
            *pp = static_cast<IPropertyStore*>(new ContainerIdPropertyStore(raw));
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetId(LPWSTR* pp) override { return inner_ ? inner_->GetId(pp) : E_FAIL; }
    HRESULT STDMETHODCALLTYPE GetState(DWORD* ps) override { return inner_ ? inner_->GetState(ps) : E_FAIL; }

private:
    std::atomic<ULONG> ref_{1};
    IMMDevice* inner_;
};

class VirtualAudioClient;

class VirtualAudioRenderClient final : public IAudioRenderClient {
public:
    explicit VirtualAudioRenderClient(VirtualAudioClient* owner) : owner_(owner) {}
    ~VirtualAudioRenderClient();
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT32 n, BYTE** pp) override;
    HRESULT STDMETHODCALLTYPE ReleaseBuffer(UINT32 n, DWORD f) override;
private:
    std::atomic<ULONG> ref_{1};
    VirtualAudioClient* owner_;
};

class VirtualAudioClock final : public IAudioClock {
public:
    explicit VirtualAudioClock(VirtualAudioClient* owner) : owner_(owner) {}
    ~VirtualAudioClock();
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE GetFrequency(UINT64* f) override {
        if (!f) return E_POINTER;
        *f = 48000;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPosition(UINT64* pos, UINT64* qpc) override;
    HRESULT STDMETHODCALLTYPE GetCharacteristics(DWORD* c) override {
        if (!c) return E_POINTER;
        *c = AUDIOCLOCK_CHARACTERISTIC_FIXED_FREQ;
        return S_OK;
    }
private:
    std::atomic<ULONG> ref_{1};
    VirtualAudioClient* owner_;
};

class VirtualSimpleAudioVolume final : public ISimpleAudioVolume {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == kIidISimpleAudioVolume) {
            *ppv = static_cast<ISimpleAudioVolume*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE SetMasterVolume(float lvl, LPCGUID) override {
        vol_ = std::clamp(lvl, 0.0f, 1.0f);
        send_audio_ctrl(3, static_cast<uint8_t>(std::lround(vol_ * 100.0f)), 0xFF, 0xFF);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMasterVolume(float* lvl) override {
        if (!lvl) return E_POINTER;
        *lvl = vol_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetMute(BOOL m, LPCGUID) override { muted_ = m; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetMute(BOOL* m) override {
        if (!m) return E_POINTER;
        *m = muted_;
        return S_OK;
    }
private:
    std::atomic<ULONG> ref_{1};
    float vol_{1.0f};
    BOOL muted_{FALSE};
};

class VirtualAudioClient final : public IAudioClient {
public:
    VirtualAudioClient() { QueryPerformanceFrequency(&qpc_freq_); }
    ~VirtualAudioClient() {
        Stop();
        std::lock_guard<std::mutex> lk(event_mutex_);
        if (dup_event_handle_) {
            CloseHandle(dup_event_handle_);
            dup_event_handle_ = nullptr;
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == kIidIAudioClient) {
            *ppv = static_cast<IAudioClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE Initialize(
        AUDCLNT_SHAREMODE mode, DWORD flags, REFERENCE_TIME dur, REFERENCE_TIME,
        const WAVEFORMATEX* fmt, LPCGUID) override {
        if (!fmt) return E_POINTER;
        channels_ = fmt->nChannels;
        sample_rate_ = fmt->nSamplesPerSec;
        bits_per_sample_ = fmt->wBitsPerSample;
        is_float_ = (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
        if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            auto* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
            is_float_ = (IsEqualGUID(wfe->SubFormat, kSubFormatFloat) != FALSE);
        }
        stream_flags_ = flags;
        UINT32 req = static_cast<UINT32>((dur * sample_rate_) / 10000000LL);
        buffer_frames_ = std::max<UINT32>(req, 4800u);
        staging_.resize(static_cast<size_t>(buffer_frames_) * channels_ * (bits_per_sample_ / 8));
        pcm4ch_.resize(static_cast<size_t>(buffer_frames_) * 4);
        initialized_ = true;
        log_remote(BPDS_LOG_WASAPI, "VirtualAudioClient::Initialize(mode=%d flags=0x%lx ch=%u rate=%u bits=%u float=%d buf=%u)",
                   (int)mode, flags, channels_, sample_rate_, bits_per_sample_, is_float_ ? 1 : 0, buffer_frames_);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetBufferSize(UINT32* n) override {
        if (!n) return E_POINTER;
        *n = initialized_ ? buffer_frames_ : 4800u;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamLatency(REFERENCE_TIME* lat) override {
        if (!lat) return E_POINTER;
        *lat = 100000;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentPadding(UINT32* pad_out) override {
        if (!pad_out) return E_POINTER;
        update_consumed();
        uint64_t w = written_frames_.load(std::memory_order_acquire);
        uint64_t c = consumed_frames_.load(std::memory_order_acquire);
        uint64_t pad = (w > c) ? (w - c) : 0;
        if (pad > buffer_frames_) pad = buffer_frames_;
        *pad_out = static_cast<UINT32>(pad);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE IsFormatSupported(AUDCLNT_SHAREMODE, const WAVEFORMATEX* fmt, WAVEFORMATEX** closest) override {
        if (!fmt) return E_POINTER;
        if (closest) *closest = nullptr;
        if ((fmt->nChannels == 4 || fmt->nChannels == 2 || fmt->nChannels == 1) &&
            fmt->nSamplesPerSec == 48000 &&
            (fmt->wBitsPerSample == 32 || fmt->wBitsPerSample == 16)) {
            return S_OK;
        }
        if (closest) *closest = reinterpret_cast<WAVEFORMATEX*>(alloc_ds5_4ch_format());
        return S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE GetMixFormat(WAVEFORMATEX** pp) override {
        if (!pp) return E_POINTER;
        *pp = reinterpret_cast<WAVEFORMATEX*>(alloc_ds5_4ch_format());
        return *pp ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE GetDevicePeriod(REFERENCE_TIME* def_p, REFERENCE_TIME* min_p) override {
        if (def_p) *def_p = 100000;
        if (min_p) *min_p = 100000;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Start() override {
        if (!initialized_) return AUDCLNT_E_NOT_INITIALIZED;
        if (started_.exchange(true)) {
            ensure_event_pump();
            return S_OK;
        }
        epoch_ = g_client_epoch.fetch_add(1, std::memory_order_relaxed);
        QueryPerformanceCounter(&qpc_start_);
        consumed_base_ = consumed_frames_.load(std::memory_order_relaxed);
        ensure_event_pump();
        log_remote(BPDS_LOG_WASAPI, "VirtualAudioClient::Start(ch=%u flags=0x%lx epoch=%u)", channels_, stream_flags_, epoch_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Stop() override {
        if (!started_.exchange(false)) return S_OK;
        std::lock_guard<std::mutex> lk(pump_mutex_);
        stop_thread_.store(true, std::memory_order_release);
        if (pump_thread_.joinable()) pump_thread_.join();
        pump_running_.store(false, std::memory_order_release);
        log_remote(BPDS_LOG_WASAPI, "VirtualAudioClient::Stop(epoch=%u)", epoch_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Reset() override {
        if (started_.load()) return AUDCLNT_E_NOT_STOPPED;
        written_frames_.store(0);
        consumed_frames_.store(0);
        consumed_base_ = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetEventHandle(HANDLE h) override {
        HANDLE dup = nullptr;
        if (h && h != INVALID_HANDLE_VALUE) {
            // DuplicateHandle decouples pump_thread_ ownership from the game's original HANDLE
            // so hot-swap CloseHandle() by the game can NEVER cause Bad file descriptor / invalid handle!
            if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup,
                                 0, FALSE, DUPLICATE_SAME_ACCESS)) {
                dup = nullptr;
            }
        }
        {
            std::lock_guard<std::mutex> lk(event_mutex_);
            if (dup_event_handle_) {
                CloseHandle(dup_event_handle_);
            }
            dup_event_handle_ = dup;
            if (dup_event_handle_) {
                SetEvent(dup_event_handle_);
            }
        }
        ensure_event_pump();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetService(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == kIidIAudioRenderClient) {
            auto* o = new VirtualAudioRenderClient(this);
            AddRef();
            *ppv = static_cast<IAudioRenderClient*>(o);
            return S_OK;
        }
        if (riid == kIidIAudioClock) {
            auto* o = new VirtualAudioClock(this);
            AddRef();
            *ppv = static_cast<IAudioClock*>(o);
            return S_OK;
        }
        if (riid == kIidISimpleAudioVolume) {
            *ppv = static_cast<ISimpleAudioVolume*>(new VirtualSimpleAudioVolume());
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT get_buffer(UINT32 frames, BYTE** ppData) {
        if (!ppData) return E_POINTER;
        size_t need = static_cast<size_t>(frames) * channels_ * (bits_per_sample_ / 8);
        if (need > staging_.size()) staging_.resize(need);
        *ppData = staging_.data();
        return S_OK;
    }

    HRESULT release_buffer(UINT32 frames, DWORD dwFlags) {
        written_frames_.fetch_add(frames, std::memory_order_release);
        if (frames == 0 || (dwFlags & AUDCLNT_BUFFERFLAGS_SILENT)) return S_OK;
        if (pcm4ch_.size() < static_cast<size_t>(frames) * 4) pcm4ch_.resize(static_cast<size_t>(frames) * 4);

        bool spk_nz = false, hap_nz = false;
        if (is_float_ && bits_per_sample_ == 32) {
            const float* in = reinterpret_cast<const float*>(staging_.data());
            for (UINT32 i = 0; i < frames; ++i) {
                if (channels_ == 1) {
                    float v = in[i];
                    if (std::fabs(v) > 1e-4f) spk_nz = true;
                    int16_t s = static_cast<int16_t>(std::lround(std::clamp(v * 32767.0f, -32768.0f, 32767.0f)));
                    pcm4ch_[i * 4 + 0] = s; pcm4ch_[i * 4 + 1] = s;
                    pcm4ch_[i * 4 + 2] = 0; pcm4ch_[i * 4 + 3] = 0;
                } else {
                    for (UINT32 ch = 0; ch < 4; ++ch) {
                        float v = (ch < channels_) ? in[i * channels_ + ch] : 0.0f;
                        if (std::fabs(v) > 1e-4f) {
                            if (ch < 2) spk_nz = true; else hap_nz = true;
                        }
                        pcm4ch_[i * 4 + ch] = static_cast<int16_t>(std::lround(std::clamp(v * 32767.0f, -32768.0f, 32767.0f)));
                    }
                }
            }
        } else if (bits_per_sample_ == 16) {
            const int16_t* in = reinterpret_cast<const int16_t*>(staging_.data());
            for (UINT32 i = 0; i < frames; ++i) {
                if (channels_ == 1) {
                    int16_t s = in[i];
                    if (s != 0) spk_nz = true;
                    pcm4ch_[i * 4 + 0] = s; pcm4ch_[i * 4 + 1] = s;
                    pcm4ch_[i * 4 + 2] = 0; pcm4ch_[i * 4 + 3] = 0;
                } else {
                    for (UINT32 ch = 0; ch < 4; ++ch) {
                        int16_t s = (ch < channels_) ? in[i * channels_ + ch] : 0;
                        if (s != 0) { if (ch < 2) spk_nz = true; else hap_nz = true; }
                        pcm4ch_[i * 4 + ch] = s;
                    }
                }
            }
        }

        const bool nz = spk_nz || hap_nz;
        ULONGLONG now = GetTickCount64();
        if (nz) last_nz_ms_ = now;
        if (nz || (now - last_nz_ms_) < 400) {
            uint8_t ch_flags = BPDS_AUDIO_BOTH;
            if (channels_ <= 2) ch_flags = BPDS_AUDIO_SPK_ONLY;
            else if ((stream_flags_ & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0) ch_flags = hap_nz ? BPDS_AUDIO_BOTH : BPDS_AUDIO_SPK_ONLY;
            else ch_flags = spk_nz ? BPDS_AUDIO_BOTH : BPDS_AUDIO_HAP_ONLY;

            if (spk_nz && !logged_first_spk_) {
                logged_first_spk_ = true;
                log_remote(BPDS_LOG_WASAPI, "First non-zero speaker PCM frame (ch=%u flags=0x%lx chFlags=0x%02x)",
                           channels_, stream_flags_, ch_flags);
            }
            if (hap_nz && !logged_first_hap_) {
                logged_first_hap_ = true;
                log_remote(BPDS_LOG_WASAPI, "First non-zero HD haptics PCM frame (ch=%u flags=0x%lx chFlags=0x%02x)",
                           channels_, stream_flags_, ch_flags);
            }
            send_audio_4ch(pcm4ch_.data(), static_cast<uint16_t>(frames), ch_flags, epoch_);
        }
        return S_OK;
    }

    uint64_t clock_position() {
        update_consumed();
        return consumed_frames_.load(std::memory_order_acquire);
    }

private:
    void ensure_event_pump() {
        if (!started_.load(std::memory_order_acquire)) return;
        if ((stream_flags_ & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) == 0) return;
        {
            std::lock_guard<std::mutex> elk(event_mutex_);
            if (!dup_event_handle_) return;
        }
        std::lock_guard<std::mutex> lk(pump_mutex_);
        if (pump_running_.load(std::memory_order_acquire)) return;
        if (pump_thread_.joinable()) pump_thread_.join();
        stop_thread_.store(false, std::memory_order_release);
        pump_running_.store(true, std::memory_order_release);
        pump_thread_ = std::thread([this]() {
            while (!stop_thread_.load(std::memory_order_acquire)) {
                {
                    std::lock_guard<std::mutex> elk(event_mutex_);
                    if (dup_event_handle_) SetEvent(dup_event_handle_);
                }
                Sleep(5);
            }
            pump_running_.store(false, std::memory_order_release);
        });
    }

    void update_consumed() {
        if (!started_.load(std::memory_order_acquire) || qpc_freq_.QuadPart == 0) return;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        double secs = static_cast<double>(now.QuadPart - qpc_start_.QuadPart) / static_cast<double>(qpc_freq_.QuadPart);
        if (secs < 0.0) secs = 0.0;
        uint64_t target = consumed_base_ + static_cast<uint64_t>(secs * static_cast<double>(sample_rate_));
        uint64_t w = written_frames_.load(std::memory_order_acquire);
        // 256-frame (~5.3 ms) DMA cushion prevents Wwise/FMOD GetCurrentPadding()==0 starvation tear-downs
        constexpr uint64_t kCushion = 256;
        uint64_t max_c = (w > kCushion) ? (w - kCushion) : 0;
        if (target > max_c) {
            target = max_c;
            qpc_start_ = now;
            consumed_base_ = target;
        }
        consumed_frames_.store(target, std::memory_order_release);
    }

    std::atomic<ULONG> ref_{1};
    bool initialized_{false};
    std::atomic<bool> started_{false};
    std::atomic<bool> stop_thread_{false};
    std::atomic<bool> pump_running_{false};
    std::mutex pump_mutex_;
    std::thread pump_thread_;
    std::mutex event_mutex_;
    HANDLE dup_event_handle_{nullptr};
    DWORD stream_flags_{0};
    UINT32 channels_{4}, sample_rate_{48000}, bits_per_sample_{32}, buffer_frames_{4800};
    bool is_float_{true};
    uint16_t epoch_{1};
    std::vector<uint8_t> staging_;
    std::vector<int16_t> pcm4ch_;
    std::atomic<uint64_t> written_frames_{0}, consumed_frames_{0};
    uint64_t consumed_base_{0};
    ULONGLONG last_nz_ms_{0};
    bool logged_first_spk_{false}, logged_first_hap_{false};
    LARGE_INTEGER qpc_start_{}, qpc_freq_{};
};

inline VirtualAudioRenderClient::~VirtualAudioRenderClient() {
    if (owner_) owner_->Release();
}
inline HRESULT STDMETHODCALLTYPE VirtualAudioRenderClient::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == kIidIAudioRenderClient) { *ppv = static_cast<IAudioRenderClient*>(this); AddRef(); return S_OK; }
    *ppv = nullptr;
    return E_NOINTERFACE;
}
inline HRESULT STDMETHODCALLTYPE VirtualAudioRenderClient::GetBuffer(UINT32 n, BYTE** pp) { return owner_->get_buffer(n, pp); }
inline HRESULT STDMETHODCALLTYPE VirtualAudioRenderClient::ReleaseBuffer(UINT32 n, DWORD f) { return owner_->release_buffer(n, f); }

inline VirtualAudioClock::~VirtualAudioClock() {
    if (owner_) owner_->Release();
}
inline HRESULT STDMETHODCALLTYPE VirtualAudioClock::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == kIidIAudioClock) { *ppv = static_cast<IAudioClock*>(this); AddRef(); return S_OK; }
    *ppv = nullptr;
    return E_NOINTERFACE;
}
inline HRESULT STDMETHODCALLTYPE VirtualAudioClock::GetPosition(UINT64* pos, UINT64* qpc) {
    if (pos) *pos = owner_->clock_position();
    if (qpc) { LARGE_INTEGER q{}; QueryPerformanceCounter(&q); *qpc = static_cast<UINT64>(q.QuadPart); }
    return S_OK;
}

class VirtualPropertyStore final : public IPropertyStore {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == kIidIPropertyStore) { *ppv = static_cast<IPropertyStore*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (r == 0) delete this; return r; }
    HRESULT STDMETHODCALLTYPE GetCount(DWORD* c) override { if (!c) return E_POINTER; *c = 4; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetAt(DWORD i, PROPERTYKEY* k) override {
        if (!k) return E_POINTER;
        static const PROPERTYKEY keys[4] = {kPkeyContainerId, kPkeyFriendlyName, kPkeyIfaceName, kPkeyFormFactor};
        if (i >= 4) return E_INVALIDARG;
        *k = keys[i];
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetValue(REFPROPERTYKEY key, PROPVARIANT* pv) override {
        if (!pv) return E_POINTER;
        PropVariantInit(pv);
        if (IsEqualGUID(key.fmtid, kPkeyContainerId.fmtid) && key.pid == kPkeyContainerId.pid) {
            auto* g = static_cast<GUID*>(CoTaskMemAlloc(sizeof(GUID)));
            if (!g) return E_OUTOFMEMORY;
            get_container_guid(g);
            pv->vt = VT_CLSID;
            pv->puuid = g;
            return S_OK;
        }
        if (IsEqualGUID(key.fmtid, kPkeyFriendlyName.fmtid) && key.pid == kPkeyFriendlyName.pid) {
            const wchar_t* s = L"Speakers (DualSense Wireless Controller)";
            size_t b = (std::wcslen(s) + 1) * sizeof(wchar_t);
            auto* p = static_cast<wchar_t*>(CoTaskMemAlloc(b));
            if (!p) return E_OUTOFMEMORY;
            std::memcpy(p, s, b);
            pv->vt = VT_LPWSTR;
            pv->pwszVal = p;
            return S_OK;
        }
        if (IsEqualGUID(key.fmtid, kPkeyIfaceName.fmtid) && key.pid == kPkeyIfaceName.pid) {
            const wchar_t* s = L"DualSense Wireless Controller";
            size_t b = (std::wcslen(s) + 1) * sizeof(wchar_t);
            auto* p = static_cast<wchar_t*>(CoTaskMemAlloc(b));
            if (!p) return E_OUTOFMEMORY;
            std::memcpy(p, s, b);
            pv->vt = VT_LPWSTR;
            pv->pwszVal = p;
            return S_OK;
        }
        if (IsEqualGUID(key.fmtid, kPkeyFormFactor.fmtid) && key.pid == kPkeyFormFactor.pid) {
            pv->vt = VT_UI4;
            pv->ulVal = 1; // Speakers
            return S_OK;
        }
        if (IsEqualGUID(key.fmtid, kPkeyDeviceFormat.fmtid) && key.pid == kPkeyDeviceFormat.pid) {
            auto* wf = alloc_ds5_4ch_format();
            if (!wf) return E_OUTOFMEMORY;
            pv->vt = VT_BLOB;
            pv->blob.cbSize = sizeof(WAVEFORMATEXTENSIBLE);
            pv->blob.pBlobData = reinterpret_cast<BYTE*>(wf);
            return S_OK;
        }
        // PKEY_Device_DeviceDesc ({A45C254E-DF1C-4EFD-8020-67D146A850E0}, 2)
        if (IsEqualGUID(key.fmtid, kPkeyFriendlyName.fmtid) && key.pid == 2u) {
            const wchar_t* s = L"DualSense Wireless Controller";
            size_t b = (std::wcslen(s) + 1) * sizeof(wchar_t);
            auto* p = static_cast<wchar_t*>(CoTaskMemAlloc(b));
            if (!p) return E_OUTOFMEMORY;
            std::memcpy(p, s, b);
            pv->vt = VT_LPWSTR;
            pv->pwszVal = p;
            return S_OK;
        }
        // PKEY_Device_HardwareIds ({A45C254E-DF1C-4EFD-8020-67D146A850E0}, 3)
        if (IsEqualGUID(key.fmtid, kPkeyFriendlyName.fmtid) && key.pid == 3u) {
            const wchar_t* s = L"USB\\VID_054C&PID_0CE6&MI_00";
            size_t b = (std::wcslen(s) + 1) * sizeof(wchar_t);
            auto* p = static_cast<wchar_t*>(CoTaskMemAlloc(b));
            if (!p) return E_OUTOFMEMORY;
            std::memcpy(p, s, b);
            pv->vt = VT_LPWSTR;
            pv->pwszVal = p;
            return S_OK;
        }
        // PKEY_Device_InstanceId ({78C34FC8-104A-4ACA-9EA4-524D52996E57}, 256)
        static constexpr GUID kFmtidInstanceId = {0x78C34FC8u, 0x104Au, 0x4ACAu, {0x9Eu, 0xA4u, 0x52u, 0x4Du, 0x52u, 0x99u, 0x6Eu, 0x57u}};
        if (IsEqualGUID(key.fmtid, kFmtidInstanceId) && key.pid == 256u) {
            const wchar_t* s = L"SWD\\MMDEVAPI\\{0.0.0.00000000}.{bpds-ds5-audio-0001}";
            size_t b = (std::wcslen(s) + 1) * sizeof(wchar_t);
            auto* p = static_cast<wchar_t*>(CoTaskMemAlloc(b));
            if (!p) return E_OUTOFMEMORY;
            std::memcpy(p, s, b);
            pv->vt = VT_LPWSTR;
            pv->pwszVal = p;
            return S_OK;
        }
        static std::atomic<int> unk_cnt{0};
        if (unk_cnt.fetch_add(1, std::memory_order_relaxed) < 8) {
            log_remote(BPDS_LOG_WASAPI, "VirtualPropertyStore::GetValue unhandled fmtid=%08lx pid=%lu",
                       static_cast<unsigned long>(key.fmtid.Data1), static_cast<unsigned long>(key.pid));
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetValue(REFPROPERTYKEY, REFPROPVARIANT) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE Commit() override { return STG_E_ACCESSDENIED; }
private:
    std::atomic<ULONG> ref_{1};
};

class VirtualMMDevice final : public IMMDevice {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == kIidIMMDevice) { *ppv = static_cast<IMMDevice*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (r == 0) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Activate(REFIID iid, DWORD, PROPVARIANT*, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (iid == kIidIAudioClient) {
            *ppv = static_cast<IAudioClient*>(new VirtualAudioClient());
            log_remote(BPDS_LOG_WASAPI, "VirtualMMDevice::Activate(IAudioClient) -> OK");
            return S_OK;
        }
        static std::atomic<int> unk_act{0};
        if (unk_act.fetch_add(1, std::memory_order_relaxed) < 5) {
            log_remote(BPDS_LOG_WASAPI, "VirtualMMDevice::Activate unhandled iid=%08lx-%04x-%04x",
                       static_cast<unsigned long>(iid.Data1), iid.Data2, iid.Data3);
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OpenPropertyStore(DWORD, IPropertyStore** pp) override {
        if (!pp) return E_POINTER;
        *pp = static_cast<IPropertyStore*>(new VirtualPropertyStore());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetId(LPWSTR* pp) override {
        if (!pp) return E_POINTER;
        size_t b = (std::wcslen(kVirtualDs5EndpointId) + 1) * sizeof(wchar_t);
        auto* p = static_cast<wchar_t*>(CoTaskMemAlloc(b));
        if (!p) return E_OUTOFMEMORY;
        std::memcpy(p, kVirtualDs5EndpointId, b);
        *pp = p;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetState(DWORD* ps) override {
        if (!ps) return E_POINTER;
        *ps = (is_controller_connected() && !is_usb_direct_passthrough())
                  ? DEVICE_STATE_ACTIVE
                  : DEVICE_STATE_UNPLUGGED;
        return S_OK;
    }
private:
    std::atomic<ULONG> ref_{1};
};

class FilteredMMDeviceCollection final : public IMMDeviceCollection {
public:
    FilteredMMDeviceCollection(IMMDeviceCollection* inner, EDataFlow flow, bool add_virtual, bool hide_usb_dup, bool direct_usb_render) {
        bool found_direct_usb_render = false;
        if (inner) {
            UINT cnt = 0;
            if (SUCCEEDED(inner->GetCount(&cnt))) {
                for (UINT i = 0; i < cnt; ++i) {
                    IMMDevice* d = nullptr;
                    if (SUCCEEDED(inner->Item(i, &d)) && d) {
                        bool is_ds5 = is_wine_raw_dualsense_device(d);
                        if (flow == eRender && is_ds5) {
                            if (direct_usb_render) {
                                // Zero-hop direct USB passthrough: wrap Wine's physical 4ch USB DualSense render
                                // IMMDevice with ContainerIdPropertyStore (fixes VT_LPWSTR -> VT_CLSID)!
                                items_.push_back(static_cast<IMMDevice*>(new WrappedPhysicalDevice(d)));
                                found_direct_usb_render = true;
                                continue;
                            }
                            if (hide_usb_dup) {
                                d->Release();
                                continue; // Daemon owns physical 4ch CoreAudio in daemon mode
                            }
                        }
                        if (flow == eCapture && is_ds5) {
                            items_.push_back(static_cast<IMMDevice*>(new WrappedPhysicalDevice(d)));
                        } else {
                            items_.push_back(d);
                        }
                    }
                }
            }
            inner->Release();
        }
        // Only add VirtualMMDevice when not already served directly by Wine's physical USB 4ch endpoint
        if (add_virtual && !found_direct_usb_render) {
            items_.push_back(static_cast<IMMDevice*>(new VirtualMMDevice()));
        }
        used_direct_usb_ = found_direct_usb_render;
    }
    bool used_direct_usb() const { return used_direct_usb_; }
    ~FilteredMMDeviceCollection() {
        for (IMMDevice* d : items_) if (d) d->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == kIidIMMDeviceCollection) {
            *ppv = static_cast<IMMDeviceCollection*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (r == 0) delete this; return r; }
    HRESULT STDMETHODCALLTYPE GetCount(UINT* pc) override {
        if (!pc) return E_POINTER;
        *pc = static_cast<UINT>(items_.size());
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Item(UINT idx, IMMDevice** pp) override {
        if (!pp) return E_POINTER;
        if (idx >= items_.size()) return E_INVALIDARG;
        items_[idx]->AddRef();
        *pp = items_[idx];
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
    std::vector<IMMDevice*> items_;
    bool used_direct_usb_{false};
};

class WrappedMMDeviceEnumerator final : public IMMDeviceEnumerator {
public:
    explicit WrappedMMDeviceEnumerator(IMMDeviceEnumerator* inner) : inner_(inner) {}
    ~WrappedMMDeviceEnumerator() { if (inner_) inner_->Release(); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == kIidIMMDeviceEnumerator) {
            *ppv = static_cast<IMMDeviceEnumerator*>(this);
            AddRef();
            return S_OK;
        }
        return inner_ ? inner_->QueryInterface(riid, ppv) : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (r == 0) delete this; return r; }

    HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(EDataFlow flow, DWORD stateMask, IMMDeviceCollection** ppDevices) override {
        if (!inner_ || !ppDevices) return E_POINTER;
        IMMDeviceCollection* raw = nullptr;
        HRESULT hr = inner_->EnumAudioEndpoints(flow, stateMask, &raw);
        if (FAILED(hr) || !raw) return hr;

        bool connected = is_controller_connected();
        bool direct_usb = connected && is_usb_direct_passthrough();
        bool add_virt = connected && (flow == eRender || flow == eAll) && ((stateMask & DEVICE_STATE_ACTIVE) != 0);
        bool hide_dup = connected && is_usb_audio_managed() && !direct_usb;
        if (add_virt || (connected && flow == eCapture)) {
            auto* col = new FilteredMMDeviceCollection(raw, flow, add_virt, hide_dup, direct_usb);
            *ppDevices = static_cast<IMMDeviceCollection*>(col);
            static std::atomic<int> last_mode{-1};
            int cur_mode = col->used_direct_usb() ? 2 : (add_virt ? 1 : 0);
            if (add_virt && last_mode.exchange(cur_mode, std::memory_order_relaxed) != cur_mode) {
                if (col->used_direct_usb()) {
                    log_remote(BPDS_LOG_WASAPI, "Direct 0-hop USB DualSense IMMDevice active (VT_CLSID stamped, zero UDP audio IPC)");
                } else {
                    log_remote(BPDS_LOG_WASAPI, "Exposed unified 4ch Virtual DualSense IMMDevice (VT_CLSID, hideUsbDup=%d, directReq=%d)",
                               hide_dup ? 1 : 0, direct_usb ? 1 : 0);
                }
            }
        } else {
            *ppDevices = raw;
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(EDataFlow flow, ERole role, IMMDevice** pp) override {
        return inner_ ? inner_->GetDefaultAudioEndpoint(flow, role, pp) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR pwstrId, IMMDevice** pp) override {
        if (pwstrId && _wcsicmp(pwstrId, kVirtualDs5EndpointId) == 0) {
            if (!is_controller_connected() || is_usb_direct_passthrough()) {
                if (pp) *pp = nullptr;
                return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
            }
            if (!pp) return E_POINTER;
            *pp = static_cast<IMMDevice*>(new VirtualMMDevice());
            return S_OK;
        }
        return inner_ ? inner_->GetDevice(pwstrId, pp) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE RegisterEndpointNotificationCallback(IMMNotificationClient* pClient) override {
        if (pClient) {
            std::lock_guard<std::mutex> lk(g_notify_mutex);
            if (std::find(g_notify_clients.begin(), g_notify_clients.end(), pClient) == g_notify_clients.end()) {
                pClient->AddRef();
                g_notify_clients.push_back(pClient);
            }
        }
        return inner_ ? inner_->RegisterEndpointNotificationCallback(pClient) : E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE UnregisterEndpointNotificationCallback(IMMNotificationClient* pClient) override {
        if (pClient) {
            std::lock_guard<std::mutex> lk(g_notify_mutex);
            auto it = std::find(g_notify_clients.begin(), g_notify_clients.end(), pClient);
            if (it != g_notify_clients.end()) { (*it)->Release(); g_notify_clients.erase(it); }
        }
        return inner_ ? inner_->UnregisterEndpointNotificationCallback(pClient) : E_FAIL;
    }

private:
    std::atomic<ULONG> ref_{1};
    IMMDeviceEnumerator* inner_;
};

} // namespace bpds_win
