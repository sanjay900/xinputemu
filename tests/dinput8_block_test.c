#define COBJMACROS
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <dinput.h>
#include <assert.h>
#include <stdio.h>

typedef HRESULT(WINAPI *DirectInput8Create_t)(HINSTANCE, DWORD, REFIID, LPVOID *, LPUNKNOWN);

static int kb_count = 0;
static int mouse_count = 0;
static int ctrl_count = 0;

static BOOL CALLBACK count_devices(LPCDIDEVICEINSTANCEA lpddi, LPVOID pvRef)
{
    (void)pvRef;
    BYTE type = GET_DIDEVICE_TYPE(lpddi->dwDevType);
    if (type == DI8DEVTYPE_KEYBOARD)
        kb_count++;
    else if (type == DI8DEVTYPE_MOUSE)
        mouse_count++;
    else
        ctrl_count++;
    return DIENUM_CONTINUE;
}

static BOOL CALLBACK count_devices_w(LPCDIDEVICEINSTANCEW lpddi, LPVOID pvRef)
{
    (void)pvRef;
    BYTE type = GET_DIDEVICE_TYPE(lpddi->dwDevType);
    if (type == DI8DEVTYPE_KEYBOARD)
        kb_count++;
    else if (type == DI8DEVTYPE_MOUSE)
        mouse_count++;
    else
        ctrl_count++;
    return DIENUM_CONTINUE;
}

int main(void)
{
    HMODULE mod = LoadLibraryA("build/64/dinput8.dll");
    assert(mod != NULL);
    DirectInput8Create_t create = (DirectInput8Create_t)GetProcAddress(mod, "DirectInput8Create");
    assert(create != NULL);

    IDirectInput8A *di = NULL;
    HRESULT hr = create(GetModuleHandleA(NULL), DIRECTINPUT_VERSION, &IID_IDirectInput8A, (void **)&di, NULL);
    assert(SUCCEEDED(hr) && di != NULL);

    // Game controllers must be completely blocked
    ctrl_count = 0;
    hr = di->lpVtbl->EnumDevices(di, DI8DEVCLASS_GAMECTRL, count_devices, NULL, DIEDFL_ATTACHEDONLY);
    assert(hr == DI_OK && ctrl_count == 0);

    // Enumerating ALL devices must still expose keyboard/mouse and zero controllers
    kb_count = mouse_count = ctrl_count = 0;
    hr = di->lpVtbl->EnumDevices(di, DI8DEVCLASS_ALL, count_devices, NULL, DIEDFL_ATTACHEDONLY);
    assert(hr == DI_OK);
    assert(kb_count >= 1);
    assert(mouse_count >= 1);
    assert(ctrl_count == 0);

    // Keyboard & mouse CreateDevice must succeed
    IDirectInputDevice8A *dev = NULL;
    hr = di->lpVtbl->CreateDevice(di, &GUID_SysKeyboard, &dev, NULL);
    assert(SUCCEEDED(hr) && dev != NULL);
    dev->lpVtbl->Release(dev);

    dev = NULL;
    hr = di->lpVtbl->CreateDevice(di, &GUID_SysMouse, &dev, NULL);
    assert(SUCCEEDED(hr) && dev != NULL);
    dev->lpVtbl->Release(dev);

    // Arbitrary controller GUID must be blocked in CreateDevice and GetDeviceStatus
    const GUID fake_ctrl = {0x12345678, 0x1234, 0x1234, {1, 2, 3, 4, 5, 6, 7, 8}};
    dev = (IDirectInputDevice8A *)0x1;
    hr = di->lpVtbl->CreateDevice(di, &fake_ctrl, &dev, NULL);
    assert(hr == DIERR_DEVICENOTREG && dev == NULL);
    hr = di->lpVtbl->GetDeviceStatus(di, &fake_ctrl);
    assert(hr == DI_NOTATTACHED);

    // Also verify IDirectInput8W via QueryInterface
    IDirectInput8W *diw = NULL;
    hr = di->lpVtbl->QueryInterface(di, &IID_IDirectInput8W, (void **)&diw);
    assert(SUCCEEDED(hr) && diw != NULL);
    kb_count = mouse_count = ctrl_count = 0;
    hr = diw->lpVtbl->EnumDevices(diw, DI8DEVCLASS_ALL, count_devices_w, NULL, DIEDFL_ATTACHEDONLY);
    assert(hr == DI_OK && kb_count >= 1 && mouse_count >= 1 && ctrl_count == 0);
    IDirectInputDevice8W *devw = (IDirectInputDevice8W *)0x1;
    hr = diw->lpVtbl->CreateDevice(diw, &fake_ctrl, &devw, NULL);
    assert(hr == DIERR_DEVICENOTREG && devw == NULL);
    diw->lpVtbl->Release(diw);

    di->lpVtbl->Release(di);
    puts("dinput8 controller blocking tests passed");
    return 0;
}
