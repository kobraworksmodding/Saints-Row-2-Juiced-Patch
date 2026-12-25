#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <d3d9.h>
#include <safetyhook.hpp>
#include "../FileLogger.h"
#include "d3d9_hook.h"
#include "../GameConfig.h"
#include <fstream>
#include <string>

typedef IDirect3D9* (WINAPI* Direct3DCreate9_t)(UINT SDKVersion);
SafetyHookInline g_create_device_hook;

HRESULT STDMETHODCALLTYPE hooked_CreateDevice(
    IDirect3D9* pThis,
    UINT Adapter,
    D3DDEVTYPE DeviceType,
    HWND hFocusWindow,
    DWORD BehaviorFlags,
    D3DPRESENT_PARAMETERS* pPresentationParameters,
    IDirect3DDevice9** ppReturnedDeviceInterface
) {

    HRESULT result = g_create_device_hook.unsafe_stdcall<HRESULT>(
        pThis, Adapter, DeviceType, hFocusWindow,
        BehaviorFlags, pPresentationParameters, ppReturnedDeviceInterface
    );
    if (SUCCEEDED(result)) {
        Logger::TypedLog("D3D9", "CreateDevice succeeded - {}x{}, {}\n", pPresentationParameters->BackBufferWidth,
            pPresentationParameters->BackBufferHeight, pPresentationParameters->Windowed ? "windowed" : "exclusive fullscreen");
    }
    if (!SUCCEEDED(result) || !ppReturnedDeviceInterface || !*ppReturnedDeviceInterface) {
        Logger::TypedLog("D3D9", "CreateDevice Failed, Force Windowed mode!\n");
        pPresentationParameters->Windowed = true;
        // Has to be 0 in windowed mode, otherwise the retry fails with D3DERR_INVALIDCALL too.
        pPresentationParameters->FullScreen_RefreshRateInHz = 0;
        result = g_create_device_hook.unsafe_stdcall<HRESULT>(
            pThis, Adapter, DeviceType, hFocusWindow,
            BehaviorFlags, pPresentationParameters, ppReturnedDeviceInterface
        );
    }
    return result;
}

// true when dxvk.conf already has its own (uncommented) line for this option
static bool dxvk_conf_has(const std::string& option) {
    char path[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableA("DXVK_CONFIG_FILE", path, MAX_PATH);
    std::ifstream file(len && len < MAX_PATH ? path : "dxvk.conf");
    for (std::string line; std::getline(file, line);) {
        const size_t start = line.find_first_not_of(" \t");
        if (start != std::string::npos && line.compare(start, option.size(), option) == 0)
            return true;
    }
    return false;
}

void D3D9Hook::configure_dxvk() {
    HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
    wchar_t path[MAX_PATH]{}, windows[MAX_PATH]{};
    if (!d3d9 || !GetModuleFileNameW(d3d9, path, MAX_PATH))
        return;
    const UINT len = GetWindowsDirectoryW(windows, MAX_PATH);
    if (!len || len >= MAX_PATH || _wcsnicmp(path, windows, len) == 0)
        return; // Windows' own d3d9, nothing to configure

    if (!GameConfig::GetValue("Graphics", "DXVKExclusiveFullscreen", 1,
        "Only matters with DXVK. Lets it use real exclusive fullscreen, without it some NVIDIA drivers hold every frame for ~36 ms (stuck at 26 fps with an idle GPU)."))
        return;

    std::string config(1024, '\0');
    const DWORD size = GetEnvironmentVariableA("DXVK_CONFIG", config.data(), (DWORD)config.size());
    if (size >= config.size())
        return;
    config.resize(size);
    // the environment wins over dxvk.conf, so leave it alone if the player already chose
    if (config.find("dxvk.allowFse") != std::string::npos || dxvk_conf_has("dxvk.allowFse")) {
        Logger::TypedLog("D3D9", "DXVK: keeping the player's own dxvk.allowFse.\n");
        return;
    }
    if (!config.empty())
        config += ';';
    config += "dxvk.allowFse = True";
    if (SetEnvironmentVariableA("DXVK_CONFIG", config.c_str()))
        Logger::TypedLog("D3D9", "DXVK: exclusive fullscreen allowed.\n");
}

bool D3D9Hook::initialize() {
    HMODULE hD3D9 = GetModuleHandleW(L"d3d9.dll");
    if (!hD3D9) {
        hD3D9 = LoadLibraryW(L"d3d9.dll");
        if (!hD3D9) {
            return false;
        }
    }
    Direct3DCreate9_t pDirect3DCreate9 = reinterpret_cast<Direct3DCreate9_t>(
        GetProcAddress(hD3D9, "Direct3DCreate9")
        );
    if (!pDirect3DCreate9) {
        return false;
    }
    IDirect3D9* pD3D = pDirect3DCreate9(0x20);
    if (!pD3D) {
        return false;
    }
    void** vtable = *reinterpret_cast<void***>(pD3D);
    void* createDeviceAddr = vtable[16];
    pD3D->Release();
    g_create_device_hook = safetyhook::create_inline(createDeviceAddr, hooked_CreateDevice);
    return g_create_device_hook.enabled();
}
