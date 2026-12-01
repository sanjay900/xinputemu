#define COBJMACROS
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <dinput.h>
#include <stdbool.h>
#include <stdlib.h>

typedef HRESULT(WINAPI *DirectInput8Create_t)(HINSTANCE, DWORD, REFIID, LPVOID *, LPUNKNOWN);
typedef HRESULT(WINAPI *DllCanUnloadNow_t)(void);
typedef HRESULT(WINAPI *DllGetClassObject_t)(REFCLSID, REFIID, LPVOID *);
typedef HRESULT(WINAPI *DllRegisterServer_t)(void);
typedef HRESULT(WINAPI *DllUnregisterServer_t)(void);
typedef LPCDIDATAFORMAT(WINAPI *GetdfDIJoystick_t)(void);

static HMODULE real_dinput8 = NULL;
static DirectInput8Create_t real_DirectInput8Create = NULL;
static DllCanUnloadNow_t real_DllCanUnloadNow = NULL;
static DllGetClassObject_t real_DllGetClassObject = NULL;
static DllRegisterServer_t real_DllRegisterServer = NULL;
static DllUnregisterServer_t real_DllUnregisterServer = NULL;
static GetdfDIJoystick_t real_GetdfDIJoystick = NULL;

static bool load_real_dinput8(void)
{
    if (real_dinput8)
        return true;

    WCHAR path[MAX_PATH];
    UINT len = GetSystemDirectoryW(path, MAX_PATH - 16);
    if (!len || len >= MAX_PATH - 16)
        return false;
    lstrcatW(path, L"\\dinput8.dll");

    HMODULE mod = LoadLibraryW(path);
    if (!mod)
        return false;

    real_DirectInput8Create = (DirectInput8Create_t)GetProcAddress(mod, "DirectInput8Create");
    real_DllCanUnloadNow = (DllCanUnloadNow_t)GetProcAddress(mod, "DllCanUnloadNow");
    real_DllGetClassObject = (DllGetClassObject_t)GetProcAddress(mod, "DllGetClassObject");
    real_DllRegisterServer = (DllRegisterServer_t)GetProcAddress(mod, "DllRegisterServer");
    real_DllUnregisterServer = (DllUnregisterServer_t)GetProcAddress(mod, "DllUnregisterServer");
    real_GetdfDIJoystick = (GetdfDIJoystick_t)GetProcAddress(mod, "GetdfDIJoystick");
    real_dinput8 = mod;
    return real_DirectInput8Create != NULL;
}

static bool is_allowed_devtype(DWORD dev_type)
{
    BYTE primary = GET_DIDEVICE_TYPE(dev_type);
    return primary == DI8DEVTYPE_KEYBOARD || primary == DI8DEVTYPE_MOUSE;
}

static bool is_builtin_kb_or_mouse_guid(REFGUID rguid)
{
    return IsEqualGUID(rguid, &GUID_SysKeyboard) ||
           IsEqualGUID(rguid, &GUID_SysKeyboardEm) ||
           IsEqualGUID(rguid, &GUID_SysKeyboardEm2) ||
           IsEqualGUID(rguid, &GUID_SysMouse) ||
           IsEqualGUID(rguid, &GUID_SysMouseEm) ||
           IsEqualGUID(rguid, &GUID_SysMouseEm2);
}

#define MAX_ALLOWED_GUIDS 64

typedef struct
{
    IDirectInput8A iface;
    IDirectInput8A *real;
    LONG ref;
    GUID allowed_guids[MAX_ALLOWED_GUIDS];
    int allowed_count;
} ProxyDI8A;

typedef struct
{
    IDirectInput8W iface;
    IDirectInput8W *real;
    LONG ref;
    GUID allowed_guids[MAX_ALLOWED_GUIDS];
    int allowed_count;
} ProxyDI8W;

static void record_allowed_guid(GUID *list, int *count, REFGUID guid)
{
    for (int i = 0; i < *count; i++)
    {
        if (IsEqualGUID(&list[i], guid))
            return;
    }
    if (*count < MAX_ALLOWED_GUIDS)
        list[(*count)++] = *guid;
}

static bool is_allowed_guid(const GUID *list, int count, REFGUID guid)
{
    if (is_builtin_kb_or_mouse_guid(guid))
        return true;
    for (int i = 0; i < count; i++)
    {
        if (IsEqualGUID(&list[i], guid))
            return true;
    }
    return false;
}

static ProxyDI8A *wrap_di8a(IDirectInput8A *real);
static ProxyDI8W *wrap_di8w(IDirectInput8W *real);

/* ============================ IDirectInput8A ============================== */

typedef struct
{
    ProxyDI8A *proxy;
    LPDIENUMDEVICESCALLBACKA cb;
    LPVOID ref;
} EnumCtxA;

static BOOL CALLBACK filter_enum_a(LPCDIDEVICEINSTANCEA lpddi, LPVOID pvRef)
{
    EnumCtxA *ctx = (EnumCtxA *)pvRef;
    if (!is_allowed_devtype(lpddi->dwDevType))
        return DIENUM_CONTINUE;
    record_allowed_guid(ctx->proxy->allowed_guids, &ctx->proxy->allowed_count, &lpddi->guidInstance);
    return ctx->cb(lpddi, ctx->ref);
}

typedef struct
{
    ProxyDI8A *proxy;
    LPDIENUMDEVICESBYSEMANTICSCBA cb;
    LPVOID ref;
} SemCtxA;

static BOOL CALLBACK filter_sem_a(LPCDIDEVICEINSTANCEA lpddi, LPDIRECTINPUTDEVICE8A lpdid, DWORD dwFlags, DWORD dwRemaining, LPVOID pvRef)
{
    SemCtxA *ctx = (SemCtxA *)pvRef;
    if (!is_allowed_devtype(lpddi->dwDevType))
        return DIENUM_CONTINUE;
    record_allowed_guid(ctx->proxy->allowed_guids, &ctx->proxy->allowed_count, &lpddi->guidInstance);
    return ctx->cb(lpddi, lpdid, dwFlags, dwRemaining, ctx->ref);
}

static HRESULT WINAPI di8a_QueryInterface(IDirectInput8A *iface, REFIID riid, void **ppv)
{
    ProxyDI8A *self = (ProxyDI8A *)iface;
    if (!ppv)
        return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDirectInput8A))
    {
        *ppv = iface;
        iface->lpVtbl->AddRef(iface);
        return S_OK;
    }
    if (IsEqualIID(riid, &IID_IDirectInput8W))
    {
        IDirectInput8W *real_w = NULL;
        HRESULT hr = self->real->lpVtbl->QueryInterface(self->real, riid, (void **)&real_w);
        if (FAILED(hr))
            return hr;
        ProxyDI8W *wrapped = wrap_di8w(real_w);
        if (!wrapped)
        {
            real_w->lpVtbl->Release(real_w);
            return E_OUTOFMEMORY;
        }
        *ppv = &wrapped->iface;
        return S_OK;
    }
    return self->real->lpVtbl->QueryInterface(self->real, riid, ppv);
}

static ULONG WINAPI di8a_AddRef(IDirectInput8A *iface)
{
    ProxyDI8A *self = (ProxyDI8A *)iface;
    return (ULONG)InterlockedIncrement(&self->ref);
}

static ULONG WINAPI di8a_Release(IDirectInput8A *iface)
{
    ProxyDI8A *self = (ProxyDI8A *)iface;
    ULONG refs = (ULONG)InterlockedDecrement(&self->ref);
    if (refs == 0)
    {
        self->real->lpVtbl->Release(self->real);
        free(self);
    }
    return refs;
}

static HRESULT WINAPI di8a_CreateDevice(IDirectInput8A *iface, REFGUID rguid, LPDIRECTINPUTDEVICE8A *lplpDirectInputDevice, LPUNKNOWN pUnkOuter)
{
    ProxyDI8A *self = (ProxyDI8A *)iface;
    if (!rguid || !is_allowed_guid(self->allowed_guids, self->allowed_count, rguid))
    {
        if (lplpDirectInputDevice)
            *lplpDirectInputDevice = NULL;
        return DIERR_DEVICENOTREG;
    }
    return self->real->lpVtbl->CreateDevice(self->real, rguid, lplpDirectInputDevice, pUnkOuter);
}

static HRESULT WINAPI di8a_EnumDevices(IDirectInput8A *iface, DWORD dwDevType, LPDIENUMDEVICESCALLBACKA lpCallback, LPVOID pvRef, DWORD dwFlags)
{
    ProxyDI8A *self = (ProxyDI8A *)iface;
    if (!lpCallback)
        return E_POINTER;
    if (dwDevType == DI8DEVCLASS_GAMECTRL)
        return DI_OK;
    if (dwDevType != DI8DEVCLASS_ALL && dwDevType != DI8DEVCLASS_DEVICE &&
        dwDevType != DI8DEVCLASS_KEYBOARD && dwDevType != DI8DEVCLASS_POINTER &&
        !is_allowed_devtype(dwDevType))
        return DI_OK;

    EnumCtxA ctx = {self, lpCallback, pvRef};
    return self->real->lpVtbl->EnumDevices(self->real, dwDevType, filter_enum_a, &ctx, dwFlags);
}

static HRESULT WINAPI di8a_GetDeviceStatus(IDirectInput8A *iface, REFGUID rguidInstance)
{
    ProxyDI8A *self = (ProxyDI8A *)iface;
    if (!rguidInstance || !is_allowed_guid(self->allowed_guids, self->allowed_count, rguidInstance))
        return DI_NOTATTACHED;
    return self->real->lpVtbl->GetDeviceStatus(self->real, rguidInstance);
}

static HRESULT WINAPI di8a_RunControlPanel(IDirectInput8A *iface, HWND hwndOwner, DWORD dwFlags)
{
    ProxyDI8A *self = (ProxyDI8A *)iface;
    return self->real->lpVtbl->RunControlPanel(self->real, hwndOwner, dwFlags);
}

static HRESULT WINAPI di8a_Initialize(IDirectInput8A *iface, HINSTANCE hinst, DWORD dwVersion)
{
    ProxyDI8A *self = (ProxyDI8A *)iface;
    return self->real->lpVtbl->Initialize(self->real, hinst, dwVersion);
}

static HRESULT WINAPI di8a_FindDevice(IDirectInput8A *iface, REFGUID rguid, LPCSTR pszName, LPGUID pguidInstance)
{
    ProxyDI8A *self = (ProxyDI8A *)iface;
    return self->real->lpVtbl->FindDevice(self->real, rguid, pszName, pguidInstance);
}

static HRESULT WINAPI di8a_EnumDevicesBySemantics(IDirectInput8A *iface, LPCSTR ptszUserName, LPDIACTIONFORMATA lpdiActionFormat, LPDIENUMDEVICESBYSEMANTICSCBA lpCallback, LPVOID pvRef, DWORD dwFlags)
{
    ProxyDI8A *self = (ProxyDI8A *)iface;
    if (!lpCallback)
        return E_POINTER;
    SemCtxA ctx = {self, lpCallback, pvRef};
    return self->real->lpVtbl->EnumDevicesBySemantics(self->real, ptszUserName, lpdiActionFormat, filter_sem_a, &ctx, dwFlags);
}

static HRESULT WINAPI di8a_ConfigureDevices(IDirectInput8A *iface, LPDICONFIGUREDEVICESCALLBACK lpdiCallback, LPDICONFIGUREDEVICESPARAMSA lpdiCDParams, DWORD dwFlags, LPVOID pvRefData)
{
    ProxyDI8A *self = (ProxyDI8A *)iface;
    return self->real->lpVtbl->ConfigureDevices(self->real, lpdiCallback, lpdiCDParams, dwFlags, pvRefData);
}

static IDirectInput8AVtbl di8a_vtbl = {
    di8a_QueryInterface,
    di8a_AddRef,
    di8a_Release,
    di8a_CreateDevice,
    di8a_EnumDevices,
    di8a_GetDeviceStatus,
    di8a_RunControlPanel,
    di8a_Initialize,
    di8a_FindDevice,
    di8a_EnumDevicesBySemantics,
    di8a_ConfigureDevices,
};

static ProxyDI8A *wrap_di8a(IDirectInput8A *real)
{
    ProxyDI8A *proxy = (ProxyDI8A *)calloc(1, sizeof(*proxy));
    if (!proxy)
        return NULL;
    proxy->iface.lpVtbl = &di8a_vtbl;
    proxy->real = real;
    proxy->ref = 1;
    return proxy;
}

/* ============================ IDirectInput8W ============================== */

typedef struct
{
    ProxyDI8W *proxy;
    LPDIENUMDEVICESCALLBACKW cb;
    LPVOID ref;
} EnumCtxW;

static BOOL CALLBACK filter_enum_w(LPCDIDEVICEINSTANCEW lpddi, LPVOID pvRef)
{
    EnumCtxW *ctx = (EnumCtxW *)pvRef;
    if (!is_allowed_devtype(lpddi->dwDevType))
        return DIENUM_CONTINUE;
    record_allowed_guid(ctx->proxy->allowed_guids, &ctx->proxy->allowed_count, &lpddi->guidInstance);
    return ctx->cb(lpddi, ctx->ref);
}

typedef struct
{
    ProxyDI8W *proxy;
    LPDIENUMDEVICESBYSEMANTICSCBW cb;
    LPVOID ref;
} SemCtxW;

static BOOL CALLBACK filter_sem_w(LPCDIDEVICEINSTANCEW lpddi, LPDIRECTINPUTDEVICE8W lpdid, DWORD dwFlags, DWORD dwRemaining, LPVOID pvRef)
{
    SemCtxW *ctx = (SemCtxW *)pvRef;
    if (!is_allowed_devtype(lpddi->dwDevType))
        return DIENUM_CONTINUE;
    record_allowed_guid(ctx->proxy->allowed_guids, &ctx->proxy->allowed_count, &lpddi->guidInstance);
    return ctx->cb(lpddi, lpdid, dwFlags, dwRemaining, ctx->ref);
}

static HRESULT WINAPI di8w_QueryInterface(IDirectInput8W *iface, REFIID riid, void **ppv)
{
    ProxyDI8W *self = (ProxyDI8W *)iface;
    if (!ppv)
        return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDirectInput8W))
    {
        *ppv = iface;
        iface->lpVtbl->AddRef(iface);
        return S_OK;
    }
    if (IsEqualIID(riid, &IID_IDirectInput8A))
    {
        IDirectInput8A *real_a = NULL;
        HRESULT hr = self->real->lpVtbl->QueryInterface(self->real, riid, (void **)&real_a);
        if (FAILED(hr))
            return hr;
        ProxyDI8A *wrapped = wrap_di8a(real_a);
        if (!wrapped)
        {
            real_a->lpVtbl->Release(real_a);
            return E_OUTOFMEMORY;
        }
        *ppv = &wrapped->iface;
        return S_OK;
    }
    return self->real->lpVtbl->QueryInterface(self->real, riid, ppv);
}

static ULONG WINAPI di8w_AddRef(IDirectInput8W *iface)
{
    ProxyDI8W *self = (ProxyDI8W *)iface;
    return (ULONG)InterlockedIncrement(&self->ref);
}

static ULONG WINAPI di8w_Release(IDirectInput8W *iface)
{
    ProxyDI8W *self = (ProxyDI8W *)iface;
    ULONG refs = (ULONG)InterlockedDecrement(&self->ref);
    if (refs == 0)
    {
        self->real->lpVtbl->Release(self->real);
        free(self);
    }
    return refs;
}

static HRESULT WINAPI di8w_CreateDevice(IDirectInput8W *iface, REFGUID rguid, LPDIRECTINPUTDEVICE8W *lplpDirectInputDevice, LPUNKNOWN pUnkOuter)
{
    ProxyDI8W *self = (ProxyDI8W *)iface;
    if (!rguid || !is_allowed_guid(self->allowed_guids, self->allowed_count, rguid))
    {
        if (lplpDirectInputDevice)
            *lplpDirectInputDevice = NULL;
        return DIERR_DEVICENOTREG;
    }
    return self->real->lpVtbl->CreateDevice(self->real, rguid, lplpDirectInputDevice, pUnkOuter);
}

static HRESULT WINAPI di8w_EnumDevices(IDirectInput8W *iface, DWORD dwDevType, LPDIENUMDEVICESCALLBACKW lpCallback, LPVOID pvRef, DWORD dwFlags)
{
    ProxyDI8W *self = (ProxyDI8W *)iface;
    if (!lpCallback)
        return E_POINTER;
    if (dwDevType == DI8DEVCLASS_GAMECTRL)
        return DI_OK;
    if (dwDevType != DI8DEVCLASS_ALL && dwDevType != DI8DEVCLASS_DEVICE &&
        dwDevType != DI8DEVCLASS_KEYBOARD && dwDevType != DI8DEVCLASS_POINTER &&
        !is_allowed_devtype(dwDevType))
        return DI_OK;

    EnumCtxW ctx = {self, lpCallback, pvRef};
    return self->real->lpVtbl->EnumDevices(self->real, dwDevType, filter_enum_w, &ctx, dwFlags);
}

static HRESULT WINAPI di8w_GetDeviceStatus(IDirectInput8W *iface, REFGUID rguidInstance)
{
    ProxyDI8W *self = (ProxyDI8W *)iface;
    if (!rguidInstance || !is_allowed_guid(self->allowed_guids, self->allowed_count, rguidInstance))
        return DI_NOTATTACHED;
    return self->real->lpVtbl->GetDeviceStatus(self->real, rguidInstance);
}

static HRESULT WINAPI di8w_RunControlPanel(IDirectInput8W *iface, HWND hwndOwner, DWORD dwFlags)
{
    ProxyDI8W *self = (ProxyDI8W *)iface;
    return self->real->lpVtbl->RunControlPanel(self->real, hwndOwner, dwFlags);
}

static HRESULT WINAPI di8w_Initialize(IDirectInput8W *iface, HINSTANCE hinst, DWORD dwVersion)
{
    ProxyDI8W *self = (ProxyDI8W *)iface;
    return self->real->lpVtbl->Initialize(self->real, hinst, dwVersion);
}

static HRESULT WINAPI di8w_FindDevice(IDirectInput8W *iface, REFGUID rguid, LPCWSTR pszName, LPGUID pguidInstance)
{
    ProxyDI8W *self = (ProxyDI8W *)iface;
    return self->real->lpVtbl->FindDevice(self->real, rguid, pszName, pguidInstance);
}

static HRESULT WINAPI di8w_EnumDevicesBySemantics(IDirectInput8W *iface, LPCWSTR ptszUserName, LPDIACTIONFORMATW lpdiActionFormat, LPDIENUMDEVICESBYSEMANTICSCBW lpCallback, LPVOID pvRef, DWORD dwFlags)
{
    ProxyDI8W *self = (ProxyDI8W *)iface;
    if (!lpCallback)
        return E_POINTER;
    SemCtxW ctx = {self, lpCallback, pvRef};
    return self->real->lpVtbl->EnumDevicesBySemantics(self->real, ptszUserName, lpdiActionFormat, filter_sem_w, &ctx, dwFlags);
}

static HRESULT WINAPI di8w_ConfigureDevices(IDirectInput8W *iface, LPDICONFIGUREDEVICESCALLBACK lpdiCallback, LPDICONFIGUREDEVICESPARAMSW lpdiCDParams, DWORD dwFlags, LPVOID pvRefData)
{
    ProxyDI8W *self = (ProxyDI8W *)iface;
    return self->real->lpVtbl->ConfigureDevices(self->real, lpdiCallback, lpdiCDParams, dwFlags, pvRefData);
}

static IDirectInput8WVtbl di8w_vtbl = {
    di8w_QueryInterface,
    di8w_AddRef,
    di8w_Release,
    di8w_CreateDevice,
    di8w_EnumDevices,
    di8w_GetDeviceStatus,
    di8w_RunControlPanel,
    di8w_Initialize,
    di8w_FindDevice,
    di8w_EnumDevicesBySemantics,
    di8w_ConfigureDevices,
};

static ProxyDI8W *wrap_di8w(IDirectInput8W *real)
{
    ProxyDI8W *proxy = (ProxyDI8W *)calloc(1, sizeof(*proxy));
    if (!proxy)
        return NULL;
    proxy->iface.lpVtbl = &di8w_vtbl;
    proxy->real = real;
    proxy->ref = 1;
    return proxy;
}

/* ============================ DLL Exports ================================= */

HRESULT WINAPI DirectInput8Create(HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID *ppvOut, LPUNKNOWN punkOuter)
{
    if (!ppvOut)
        return E_POINTER;
    *ppvOut = NULL;
    if (!load_real_dinput8())
        return E_FAIL;

    void *real_iface = NULL;
    HRESULT hr = real_DirectInput8Create(hinst, dwVersion, riidltf, &real_iface, punkOuter);
    if (FAILED(hr) || !real_iface)
        return hr;

    if (IsEqualIID(riidltf, &IID_IDirectInput8A))
    {
        IDirectInput8A *real_a = (IDirectInput8A *)real_iface;
        ProxyDI8A *wrapped = wrap_di8a(real_a);
        if (!wrapped)
        {
            real_a->lpVtbl->Release(real_a);
            return E_OUTOFMEMORY;
        }
        *ppvOut = &wrapped->iface;
        return S_OK;
    }
    if (IsEqualIID(riidltf, &IID_IDirectInput8W))
    {
        IDirectInput8W *real_w = (IDirectInput8W *)real_iface;
        ProxyDI8W *wrapped = wrap_di8w(real_w);
        if (!wrapped)
        {
            real_w->lpVtbl->Release(real_w);
            return E_OUTOFMEMORY;
        }
        *ppvOut = &wrapped->iface;
        return S_OK;
    }

    *ppvOut = real_iface;
    return S_OK;
}

HRESULT WINAPI DllCanUnloadNow(void)
{
    if (load_real_dinput8() && real_DllCanUnloadNow)
        return real_DllCanUnloadNow();
    return S_FALSE;
}

HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID *ppv)
{
    if (load_real_dinput8() && real_DllGetClassObject)
        return real_DllGetClassObject(rclsid, riid, ppv);
    return CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI DllRegisterServer(void)
{
    if (load_real_dinput8() && real_DllRegisterServer)
        return real_DllRegisterServer();
    return E_FAIL;
}

HRESULT WINAPI DllUnregisterServer(void)
{
    if (load_real_dinput8() && real_DllUnregisterServer)
        return real_DllUnregisterServer();
    return E_FAIL;
}

LPCDIDATAFORMAT WINAPI GetdfDIJoystick(void)
{
    if (load_real_dinput8() && real_GetdfDIJoystick)
        return real_GetdfDIJoystick();
    return NULL;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved)
{
    if (fdwReason == DLL_PROCESS_ATTACH)
        DisableThreadLibraryCalls(hinstDLL);
    return TRUE;
}
