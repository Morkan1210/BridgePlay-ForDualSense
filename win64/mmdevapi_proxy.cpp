#include <windows.h>
#include <unknwn.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

#include "win64/bpds_core_api.h"

namespace {

inline constexpr GUID kClsidMMDeviceEnumerator = {0xBCDE0395u, 0xE52Fu, 0x467Cu, {0x8Eu, 0x3Du, 0xC4u, 0x57u, 0x92u, 0x91u, 0x69u, 0x2Eu}};
inline constexpr GUID kIidIMMDeviceEnumerator  = {0xA95664D2u, 0x9614u, 0x4F35u, {0xA7u, 0x46u, 0xDEu, 0x8Du, 0xB6u, 0x36u, 0x17u, 0xE6u}};

using FnDllGetClassObject = HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*);
using FnCoreInit          = void(WINAPI*)();
using FnCoreWrapEnum      = HRESULT(WINAPI*)(void*, void**);

HMODULE g_self_mod = nullptr;
HMODULE g_real_mmdev = nullptr;
HMODULE g_core_mod = nullptr;
FnCoreInit g_core_init = nullptr;
FnCoreWrapEnum g_core_wrap_enum = nullptr;
std::once_flag g_mmdev_once;
std::once_flag g_core_once;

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
            g_core_wrap_enum = reinterpret_cast<FnCoreWrapEnum>(GetProcAddress(g_core_mod, "bpds_core_wrap_mmdev_enumerator"));
            if (g_core_init) g_core_init();
        }
    });
}

class WrappedClassFactory final : public IClassFactory {
public:
    explicit WrappedClassFactory(IClassFactory* inner) : inner_(inner) {}
    ~WrappedClassFactory() { if (inner_) inner_->Release(); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = static_cast<IClassFactory*>(this);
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
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (!inner_) return E_FAIL;
        HRESULT hr = inner_->CreateInstance(pUnkOuter, riid, ppv);
        if (SUCCEEDED(hr) && ppv && *ppv && pUnkOuter == nullptr &&
            (IsEqualGUID(riid, kIidIMMDeviceEnumerator) || IsEqualGUID(riid, IID_IUnknown)) &&
            g_core_wrap_enum) {
            void* wrapped = nullptr;
            if (SUCCEEDED(g_core_wrap_enum(*ppv, &wrapped)) && wrapped) {
                *ppv = wrapped;
            }
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        return inner_ ? inner_->LockServer(fLock) : E_FAIL;
    }

private:
    std::atomic<ULONG> ref_{1};
    IClassFactory* inner_;
};

} // namespace

extern "C" {

// Indices 0..23 correspond to Wine mmdevapi.dll ordinals @2..@25
void* g_mmdev_real_fns[24]{};

void bpds_resolve_real_mmdevapi(void) {
    std::call_once(g_mmdev_once, []() {
        wchar_t sys[MAX_PATH]{};
        UINT n = GetSystemDirectoryW(sys, MAX_PATH);
        std::wstring real = (n > 0 && n < MAX_PATH) ? (std::wstring(sys, n) + L"\\mmdevapi.dll")
                                                    : L"C:\\Windows\\System32\\mmdevapi.dll";
        g_real_mmdev = LoadLibraryW(real.c_str());
        if (g_real_mmdev) {
            // Ordinals @2..@16 -> indices 0..14
            for (int ord = 2; ord <= 16; ++ord) {
                g_mmdev_real_fns[ord - 2] = reinterpret_cast<void*>(
                    GetProcAddress(g_real_mmdev, MAKEINTRESOURCEA(ord)));
            }
            // Named exports @17..@25 -> indices 15..23
            static constexpr const char* kNamed[9] = {
                "ActivateAudioInterfaceAsync", "DllCanUnloadNow", "DllGetClassObject",
                "DllRegisterServer", "DllUnregisterServer", "DriverProc",
                "auxMessage", "midMessage", "modMessage"
            };
            for (int i = 0; i < 9; ++i) {
                g_mmdev_real_fns[15 + i] = reinterpret_cast<void*>(GetProcAddress(g_real_mmdev, kNamed[i]));
            }
        }
    });
    load_core_once();
}

// Wrapped DllGetClassObject (@19 -> index 17): wraps CLSID_MMDeviceEnumerator for ALL modules in process!
HRESULT WINAPI proxy_DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    bpds_resolve_real_mmdevapi();
    auto orig = reinterpret_cast<FnDllGetClassObject>(g_mmdev_real_fns[17]);
    if (!orig) return CLASS_E_CLASSNOTAVAILABLE;
    HRESULT hr = orig(rclsid, riid, ppv);
    if (SUCCEEDED(hr) && ppv && *ppv &&
        IsEqualGUID(rclsid, kClsidMMDeviceEnumerator) &&
        IsEqualGUID(riid, IID_IClassFactory)) {
        auto* real_cf = reinterpret_cast<IClassFactory*>(*ppv);
        *ppv = static_cast<IClassFactory*>(new WrappedClassFactory(real_cf));
    }
    return hr;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self_mod = hinst;
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}

} // extern "C"

#define DEFINE_MMDEV_THUNK(sym, idx) \
    __asm__( \
        ".text\n" \
        ".globl " #sym "\n" \
        #sym ":\n" \
        "  movq g_mmdev_real_fns+" #idx "*8(%rip), %rax\n" \
        "  testq %rax, %rax\n" \
        "  jnz 1f\n" \
        "  subq $104, %rsp\n" \
        "  movq %rcx, 32(%rsp)\n" \
        "  movq %rdx, 40(%rsp)\n" \
        "  movq %r8,  48(%rsp)\n" \
        "  movq %r9,  56(%rsp)\n" \
        "  movdqu %xmm0, 64(%rsp)\n" \
        "  movdqu %xmm1, 80(%rsp)\n" \
        "  call bpds_resolve_real_mmdevapi\n" \
        "  movdqu 80(%rsp), %xmm1\n" \
        "  movdqu 64(%rsp), %xmm0\n" \
        "  movq 56(%rsp), %r9\n" \
        "  movq 48(%rsp), %r8\n" \
        "  movq 40(%rsp), %rdx\n" \
        "  movq 32(%rsp), %rcx\n" \
        "  addq $104, %rsp\n" \
        "  movq g_mmdev_real_fns+" #idx "*8(%rip), %rax\n" \
        "  testq %rax, %rax\n" \
        "  jz 2f\n" \
        "1: jmpq *%rax\n" \
        "2: xorl %eax, %eax\n" \
        "  retq\n" \
    );

DEFINE_MMDEV_THUNK(proxy_ord2, 0)
DEFINE_MMDEV_THUNK(proxy_ord3, 1)
DEFINE_MMDEV_THUNK(proxy_ord4, 2)
DEFINE_MMDEV_THUNK(proxy_ord5, 3)
DEFINE_MMDEV_THUNK(proxy_ord6, 4)
DEFINE_MMDEV_THUNK(proxy_ord7, 5)
DEFINE_MMDEV_THUNK(proxy_ord8, 6)
DEFINE_MMDEV_THUNK(proxy_ord9, 7)
DEFINE_MMDEV_THUNK(proxy_ord10, 8)
DEFINE_MMDEV_THUNK(proxy_ord11, 9)
DEFINE_MMDEV_THUNK(proxy_ord12, 10)
DEFINE_MMDEV_THUNK(proxy_ord13, 11)
DEFINE_MMDEV_THUNK(proxy_ord14, 12)
DEFINE_MMDEV_THUNK(proxy_ord15, 13)
DEFINE_MMDEV_THUNK(proxy_ord16, 14)
DEFINE_MMDEV_THUNK(proxy_ActivateAudioInterfaceAsync, 15)
DEFINE_MMDEV_THUNK(proxy_DllCanUnloadNow, 16)
DEFINE_MMDEV_THUNK(proxy_DllRegisterServer, 18)
DEFINE_MMDEV_THUNK(proxy_DllUnregisterServer, 19)
DEFINE_MMDEV_THUNK(proxy_DriverProc, 20)
DEFINE_MMDEV_THUNK(proxy_auxMessage, 21)
DEFINE_MMDEV_THUNK(proxy_midMessage, 22)
DEFINE_MMDEV_THUNK(proxy_modMessage, 23)
