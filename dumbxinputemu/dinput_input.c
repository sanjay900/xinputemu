#include "windef.h"
#include "winbase.h"
#include "winerror.h"
#include "hidsdi.h"
#include "dumbxinputemu.h"
#include <cguid.h>
#include <time.h>
#include <stdio.h>
#include <stdarg.h>
#include <share.h>
#include <hidapi.h>
#include <hidapi_winapi.h>
#include "ps3.h"
#include "pc_reports.h"
#include "ps4.h"
#include "ps5.h"
#include "raphnet_reports.h"
#include <pthread.h>
#include <limits.h>
#include <math.h>
#include <winreg.h>
#include <cfgmgr32.h>
#include <winuser.h>
#include <setupapi.h>
typedef enum
{
    gamepad,
    gh_guitar,
    rb_guitar,
    gh_drum,
    rb_drum,
    live_guitar,
    pro_keys,
    pro_guitar_squire,
    pro_guitar_mustang,
    turntable,
    stage_kit,
} device_type_t;
typedef enum
{
    xinput,
    ps3,
    ps4,
    ps5,
    santroller,
    xbox360,
    santroller_2,
    linux_sdl,
    xbox_one,
    generic_hid,
    // a Wii remote extension read through hid-wiimote and Wine's SDL backend
    wii_linux,
    raphnet_wii,
    raphnet_ps2
} console_type_t;
#define DIRECTINPUT_VERSION 0x0800
#define DEBUG
#include "dinput.h"
#include "gip_reports.h"
static FILE *trace_log_file = NULL;
static BOOL trace_log_opened = FALSE;
static CRITICAL_SECTION trace_log_cs;
static volatile LONG trace_log_cs_state = 0;

static void trace_log_lock(void)
{
    if (trace_log_cs_state != 2)
    {
        if (InterlockedCompareExchange(&trace_log_cs_state, 1, 0) == 0)
        {
            InitializeCriticalSection(&trace_log_cs);
            InterlockedExchange(&trace_log_cs_state, 2);
        }
        else
        {
            while (trace_log_cs_state != 2)
                Sleep(0);
        }
    }
    EnterCriticalSection(&trace_log_cs);
}

static void trace_log_printf(const char *format, ...)
{
    va_list args, file_args;
    va_start(args, format);
    va_copy(file_args, args);

    trace_log_lock();
    if (!trace_log_opened)
    {
        trace_log_opened = TRUE;
        trace_log_file = _fsopen("xinputemu.log", "w", _SH_DENYNO);
    }
    vprintf(format, args);
    fflush(stdout);
    if (trace_log_file)
    {
        vfprintf(trace_log_file, format, file_args);
        fflush(trace_log_file);
    }
    LeaveCriticalSection(&trace_log_cs);

    va_end(file_args);
    va_end(args);
}

#ifndef TRACE
// Available only in Wine
#define TRACE(format, ...)                                              \
    do                                                                  \
    {                                                                   \
        trace_log_printf("TRACE[%d] " format, __LINE__, ##__VA_ARGS__); \
    } while (0)
#define DPRINT(format, ...)                                           \
    do                                                                \
    {                                                                 \
        trace_log_printf("ERR[%d] " format, __LINE__, ##__VA_ARGS__); \
    } while (0)
// #define TRACE(...) do { } while(0)
// #define DPRINT(...) do { } while(0)
#define FIXME(...) \
    do             \
    {              \
    } while (0)
#define WARN(...) \
    do            \
    {             \
    } while (0)
#define ERR(format, ...)                                              \
    do                                                                \
    {                                                                 \
        trace_log_printf("ERR[%d] " format, __LINE__, ##__VA_ARGS__); \
    } while (0)
#endif
#define UP 1 << 0
#define DOWN 1 << 1
#define LEFT 1 << 2
#define RIGHT 1 << 3
static const uint8_t dpad_bindings_reverse[] = {UP, UP | RIGHT, RIGHT, DOWN | RIGHT, DOWN, DOWN | LEFT, LEFT, UP | LEFT};
// Largest input report read from a HID device, generic gamepads are parsed using their descriptor so can be any size
#define GENERIC_HID_MAX_REPORT 512
#define GENERIC_HID_MAX_BUTTONS 32
// Not real XInput buttons, a digital trigger press for pads without analog triggers
#define GENERIC_BUTTON_LT 0x10000
#define GENERIC_BUTTON_RT 0x20000
// a digital tilt switch, pushes the right stick's Y axis all the way like an XInput guitar's tilt
#define GENERIC_BUTTON_TILT 0x40000
#define SHANWAN_VID 0x2563
#define SHANWAN_PS2_ADAPTER_PID 0x0523
#define PS2_ADAPTER_GAMEPAD_BUTTONS "y,b,a,x,lb,rb,lt,rt,back,start,ls,rs"
// a PS2 guitar's frets come through as R2 (green), circle (red), triangle (yellow), cross (blue) and square (orange),
// L1 is orange on some guitars, R1 is the star power pedal and L2 is tilt
#define PS2_ADAPTER_GUITAR_BUTTONS "y,b,x,lb,lb,back,tilt,a,back,start"
#ifndef HID_USAGE_SIMULATION_ACCELERATOR
#define HID_USAGE_SIMULATION_ACCELERATOR ((USAGE)0xC4)
#endif
#ifndef HID_USAGE_SIMULATION_BRAKE
#define HID_USAGE_SIMULATION_BRAKE ((USAGE)0xC5)
#endif

typedef enum
{
    generic_lx,
    generic_ly,
    generic_rx,
    generic_ry,
    generic_lt,
    generic_rt,
    // one axis for both triggers, like DirectInput gives Xbox 360 controllers
    generic_combined_triggers,
    generic_hat,
    generic_value_count
} generic_value_role_t;

typedef struct
{
    BOOL present;
    USAGE page, usage;
    LONG min, max;
    USHORT bits;
    // set from input_config.ini: use only one side of the axis from its centre (1 towards max, -1 towards min),
    // and flip the result
    int half;
    BOOL invert;
} generic_value_t;

struct GenericHid
{
    PHIDP_PREPARSED_DATA preparsed;
    USHORT report_length;
    // the input report holding the gamepad's controls, 0 when the device doesn't use report IDs
    UCHAR report_id;
    generic_value_t values[generic_value_count];
    uint32_t button_map[GENERIC_HID_MAX_BUTTONS];
    // what the hat's up, down, left and right turn into
    uint32_t hat_map[4];
    // a ShanWan PS2 to USB adapter, which can have a PS2 gamepad or guitar plugged in
    BOOL ps2_adapter;
    // a gamepad Wine built from an SDL game controller, see hid_device_add_gamepad in winebus.sys
    BOOL wine_gamepad;
};

struct CapsFlags
{
    BOOL wireless, jedi, pov, windows, macos, sdl, ps2needschecking, ps3thirdparty, dpad_as_buttons, y_axis_inverted;
    // a gamepad Wine built from an SDL game controller, in the layout its own XInput reads
    BOOL wine_gamepad;
    int axes, axis_bytes, buttons, hats, subtype;
    uint8_t input_report_id;
    uint16_t vid, pid;
    device_type_t device_type;
    console_type_t console_type;
};

static struct ControllerMap
{
    hid_device *device;
    int xinput_index;
    BOOL connected, acquired;
    struct CapsFlags caps;
    XINPUT_STATE state;
    XINPUT_VIBRATION vibration;
    BOOL vibration_dirty;
    time_t last_poke;
    uint64_t gip_device_id;
    uint8_t gip_last_sequence;
    struct GenericHid *generic;
    wchar_t serial[128];
    // tilt of a Wii guitar, from the remote's accelerometer
    volatile LONG wii_tilt;
} controllers[XUSER_MAX_COUNT];

static struct
{
    BOOL enabled;
    int mapped;
} dinput;

/* ========================= Internal functions ============================= */
typedef DWORD(WINAPI *_XInputGetCapabilities)(
    _In_ DWORD dwUserIndex,
    _In_ DWORD dwFlags,
    _Out_ XINPUT_CAPABILITIES *pCapabilities

);

typedef DWORD(WINAPI *_XInputGetCapabilitiesEx)(
    _In_ DWORD unk,
    _In_ DWORD dwUserIndex,
    _In_ DWORD dwFlags,
    _Out_ XINPUT_CAPABILITIES_EX *pCapabilities

);
typedef DWORD(WINAPI *_XInputGetState)(
    _In_ DWORD dwUserIndex,
    _Out_ XINPUT_STATE *pState

);
typedef DWORD(WINAPI *_XInputGetStateEx)(
    _In_ DWORD dwUserIndex,
    _Out_ XINPUT_STATE *pState);

_XInputGetState ProcXInputGetState;
_XInputGetStateEx ProcXInputGetStateEx;
_XInputGetCapabilities ProcXInputGetCapabilities;
_XInputGetCapabilitiesEx ProcXInputGetCapabilitiesEx;
static bool initialized = FALSE;
static bool override_rb = FALSE;
static bool override_wireless = FALSE;
static void dinput_start(void);
static bool dinput_update(int index);
static bool dirExists(LPCWSTR path)
{
    DWORD attrs = GetFileAttributesW(path);
    return (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY));
}

static bool OverrideRbWithGh()
{

    CHAR Buffer[MAX_PATH];
    GetCurrentDirectoryA(MAX_PATH, Buffer);
    strcat(Buffer, "\\input_config.ini");
    UINT force_gh_guitar = GetPrivateProfileIntA(
        "overrides",
        "force_gh_guitar",
        0,
        Buffer);
    if (force_gh_guitar)
    {
        trace_log_printf("Overidding RB guitar subtype with GH guitar subtype\n");
    }
    return force_gh_guitar;
}

static bool ShowConsole()
{

    CHAR Buffer[MAX_PATH];
    GetCurrentDirectoryA(MAX_PATH, Buffer);
    strcat(Buffer, "\\input_config.ini");
    UINT show_console = GetPrivateProfileIntA(
        "debug",
        "show_console",
        0,
        Buffer);
    return show_console;
}
static bool OverrideWireless()
{

    CHAR Buffer[MAX_PATH];
    GetCurrentDirectoryA(MAX_PATH, Buffer);
    strcat(Buffer, "\\input_config.ini");
    UINT override_wireless = GetPrivateProfileIntA(
        "overrides",
        "override_wireless",
        0,
        Buffer);
    if (override_wireless)
    {
        trace_log_printf("Overidding RB guitar subtype with GH guitar subtype\n");
    }
    return override_wireless;
}

// Turns a subtype name from input_config.ini into an XInput subtype, false (leaving the outputs alone) if it isn't one
static bool ParseSubtype(const char *SubtypeStr, int *out_subtype, device_type_t *out_device_type)
{
    static const struct
    {
        const char *name;
        int subtype;
        device_type_t device_type;
    } subtypes[] = {
        {"guitar", XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE, gh_guitar},
        {"gh_guitar", XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE, gh_guitar},
        {"guitar_alternate", XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE, gh_guitar},
        {"rb_guitar", XINPUT_DEVSUBTYPE_GUITAR, rb_guitar},
        {"rb_guitar_bass", XINPUT_DEVSUBTYPE_GUITAR_BASS, rb_guitar},
        {"drums", XINPUT_DEVSUBTYPE_DRUM_KIT, gh_drum},
        {"drum", XINPUT_DEVSUBTYPE_DRUM_KIT, gh_drum},
        {"gh_drum", XINPUT_DEVSUBTYPE_DRUM_KIT, gh_drum},
        {"rb_drum", XINPUT_DEVSUBTYPE_DRUM_KIT, rb_drum},
        {"rb_drums", XINPUT_DEVSUBTYPE_DRUM_KIT, rb_drum},
        {"gamepad", XINPUT_DEVSUBTYPE_GAMEPAD, gamepad},
        {"live_guitar", XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE, live_guitar},
        {"turntable", XINPUT_DEVSUBTYPE_TURNTABLE, turntable},
    };
    for (size_t i = 0; i < sizeof(subtypes) / sizeof(subtypes[0]); i++)
    {
        if (strcasecmp(SubtypeStr, subtypes[i].name) == 0)
        {
            *out_subtype = subtypes[i].subtype;
            *out_device_type = subtypes[i].device_type;
            return true;
        }
    }
    return false;
}

static bool IsMacos()
{
    LPCWSTR library = L"Z:\\Library";
    if (dirExists(library))
    {
        return true;
    }
    return false;
}

static bool IsWine(void)
{
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll != NULL && GetProcAddress(ntdll, "wine_get_version") != NULL;
}

static bool SDLEnabled(void)
{
    DWORD data;
    DWORD size = sizeof(data);
    LONG result = RegGetValueW(HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Services\\WineBus", L"Enable SDL", RRF_RT_DWORD, NULL, (LPBYTE)&data, &size);

    if (result == ERROR_SUCCESS)
    {
        return data != 0;
    }
    else
    {
        // SDL enabled by default
        return true;
    }
}

static bool IsVendorHidRaw(uint16_t vid)
{
    if (!IsWine())
        return true;
    if (!SDLEnabled())
        return true;

    // DisableHidraw wins over any per vendor setting, winebus checks it first
    DWORD disabled = 0;
    DWORD disabled_size = sizeof(disabled);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Services\\WineBus", L"DisableHidraw", RRF_RT_DWORD, NULL, (LPBYTE)&disabled, &disabled_size) == ERROR_SUCCESS && disabled)
        return false;

    wchar_t regKey[64];
    swprintf(regKey, sizeof(regKey) / sizeof(regKey[0]), L"System\\CurrentControlSet\\Services\\WineBus\\Devices\\%04x", vid);
    DWORD data = 0;
    DWORD size = sizeof(data);
    LONG result = RegGetValueW(HKEY_LOCAL_MACHINE, regKey, L"HidRaw", RRF_RT_DWORD, NULL, (LPBYTE)&data, &size);
    if (result == ERROR_SUCCESS && data == 1)
        return true;

    return false;
}

static void parse_wine_sdl_descriptor_bytes(const uint8_t *desc, int len, int *out_axes, int *out_axis_bytes, int *out_buttons, int *out_hats, BOOL *out_pov, uint8_t *out_report_id)
{
    *out_axes = 4;
    *out_axis_bytes = 2;
    *out_pov = TRUE;
    *out_hats = 1;
    *out_buttons = 13;
    *out_report_id = 1;
    if (!desc || len <= 0)
        return;

    struct
    {
        uint32_t usage_page;
        uint32_t report_size;
        uint32_t report_count;
        uint8_t report_id;
    } state = {0}, stack[8];
    int stack_depth = 0;

    struct
    {
        uint32_t page;
        uint16_t usage;
    } usages[64];
    int usage_count = 0;
    bool has_usage_min = false, has_usage_max = false;
    uint32_t usage_min = 0, usage_max = 0;
    int usage_min_size = 0;

    int axes = 0;
    int axis_bytes = 0;
    int hats = 0;
    int buttons = 0;
    bool has_input_report = false;
    uint8_t input_report_id = 0;

    int i = 0;
    while (i < len)
    {
        uint8_t prefix = desc[i];
        if (prefix == 0xFE)
        {
            if (i + 1 >= len)
                break;
            i += 3 + desc[i + 1];
            continue;
        }
        int size = prefix & 0x03;
        if (size == 3)
            size = 4;
        if (i + 1 + size > len)
            break;
        uint32_t value = 0;
        for (int j = 0; j < size; j++)
            value |= (uint32_t)desc[i + 1 + j] << (8 * j);

        switch (prefix & 0xFC)
        {
        case 0x04: // Usage Page
            state.usage_page = value;
            break;
        case 0x74: // Report Size
            state.report_size = value;
            break;
        case 0x84: // Report ID
            state.report_id = (uint8_t)value;
            break;
        case 0x94: // Report Count
            state.report_count = value;
            break;
        case 0xA4: // Push
            if (stack_depth < (int)(sizeof(stack) / sizeof(stack[0])))
                stack[stack_depth++] = state;
            break;
        case 0xB4: // Pop
            if (stack_depth > 0)
                state = stack[--stack_depth];
            break;
        case 0x08: // Usage
            if (usage_count < (int)(sizeof(usages) / sizeof(usages[0])))
            {
                usages[usage_count].page = size == 4 ? (value >> 16) : state.usage_page;
                usages[usage_count].usage = value & 0xFFFF;
                usage_count++;
            }
            break;
        case 0x18: // Usage Minimum
            has_usage_min = true;
            usage_min = value;
            usage_min_size = size;
            break;
        case 0x28: // Usage Maximum
            has_usage_max = true;
            usage_max = value;
            break;
        case 0x80: // Input
            // Skip constant/padding fields and secondary input reports (e.g. PID state)
            if (!(value & 0x01) && state.report_count > 0 &&
                (!has_input_report || state.report_id == input_report_id))
            {
                bool matched_control = false;
                if (usage_count > 0)
                {
                    for (uint32_t k = 0; k < state.report_count; k++)
                    {
                        int idx = (int)k < usage_count ? (int)k : usage_count - 1;
                        uint32_t page = usages[idx].page;
                        uint16_t usage = usages[idx].usage;
                        if (page == HID_USAGE_PAGE_GENERIC)
                        {
                            if (usage == HID_USAGE_GENERIC_HATSWITCH)
                            {
                                hats++;
                                matched_control = true;
                            }
                            else if (usage >= 0x30 && usage <= 0x38)
                            {
                                axes++;
                                if (!axis_bytes && state.report_size >= 8 && (state.report_size % 8) == 0)
                                    axis_bytes = (int)(state.report_size / 8);
                                matched_control = true;
                            }
                        }
                        else if (page == HID_USAGE_PAGE_BUTTON)
                        {
                            buttons++;
                            matched_control = true;
                        }
                    }
                }
                else if (has_usage_min && has_usage_max)
                {
                    uint32_t page = usage_min_size == 4 ? (usage_min >> 16) : state.usage_page;
                    uint16_t umin = usage_min & 0xFFFF;
                    uint16_t umax = usage_max & 0xFFFF;
                    if (page == HID_USAGE_PAGE_BUTTON)
                    {
                        buttons += (int)state.report_count;
                        matched_control = true;
                    }
                    else if (page == HID_USAGE_PAGE_GENERIC)
                    {
                        for (uint32_t k = 0; k < state.report_count; k++)
                        {
                            uint16_t usage = (umin + k <= umax) ? (uint16_t)(umin + k) : umax;
                            if (usage == HID_USAGE_GENERIC_HATSWITCH)
                            {
                                hats++;
                                matched_control = true;
                            }
                            else if (usage >= 0x30 && usage <= 0x38)
                            {
                                axes++;
                                if (!axis_bytes && state.report_size >= 8 && (state.report_size % 8) == 0)
                                    axis_bytes = (int)(state.report_size / 8);
                                matched_control = true;
                            }
                        }
                    }
                }
                if (matched_control && !has_input_report)
                {
                    has_input_report = true;
                    input_report_id = state.report_id;
                }
            }
            usage_count = 0;
            has_usage_min = false;
            has_usage_max = false;
            break;
        case 0x90: // Output
        case 0xB0: // Feature
        case 0xA0: // Collection
        case 0xC0: // End Collection
            usage_count = 0;
            has_usage_min = false;
            has_usage_max = false;
            break;
        }
        i += 1 + size;
    }

    if (has_input_report)
    {
        *out_axes = axes;
        if (axis_bytes > 0)
            *out_axis_bytes = axis_bytes;
        *out_pov = (hats > 0);
        *out_hats = hats;
        *out_buttons = buttons;
        *out_report_id = input_report_id;
    }
}

static void parse_wine_sdl_descriptor(hid_device *device, int *out_axes, int *out_axis_bytes, int *out_buttons, int *out_hats, BOOL *out_pov, uint8_t *out_report_id)
{
    uint8_t desc[HID_API_MAX_REPORT_DESCRIPTOR_SIZE];
    int len = hid_get_report_descriptor(device, desc, sizeof(desc));
    parse_wine_sdl_descriptor_bytes(desc, len, out_axes, out_axis_bytes, out_buttons, out_hats, out_pov, out_report_id);
}

static int16_t read_sdl_axis(const uint8_t *data, int offset, int axis_bytes)
{
    if (axis_bytes == 4)
    {
        int32_t value;
        memcpy(&value, data + offset, sizeof(value));
        if (value < -32768)
            return -32768;
        if (value > 32767)
            return 32767;
        return (int16_t)value;
    }
    if (axis_bytes == 1)
    {
        int8_t value = (int8_t)data[offset];
        return (int16_t)(value * 256);
    }
    int16_t value;
    memcpy(&value, data + offset, sizeof(value));
    return value;
}

const char *hid_bus_name(hid_bus_type bus_type)
{
    static const char *const HidBusTypeName[] = {
        "Unknown",
        "USB",
        "Bluetooth",
        "I2C",
        "SPI",
    };

    if ((int)bus_type < 0)
        bus_type = HID_API_BUS_UNKNOWN;
    if ((int)bus_type >= (int)(sizeof(HidBusTypeName) / sizeof(HidBusTypeName[0])))
        bus_type = HID_API_BUS_UNKNOWN;

    return HidBusTypeName[bus_type];
}

#define SONY_VID 0x054c
#define SONY_DS3_PID 0x0268
#define SONY_DS4_PID_1 0x05c4
#define SONY_DS4_PID_2 0x09cc
#define SONY_DS4_PID_3 0x0ba0
#define SONY_DS5_PID 0x0ce6
#define SONY_DS5_EDGE_PID 0x0df2
#define REDOCTANE_XBOX_VID 0x1430
#define PS4_GHLIVE_DONGLE_PID 0x07bb

#define PS_USAGE_PS3 0x01
#define PS_USAGE_PS4 0x02
#define PS_USAGE_PS5 0x04

// PlayStation sticks rest at 0x80, with Y going down; XInput wants Y going up
static inline SHORT ps_axis(uint8_t value)
{
    return (SHORT)(value * 257 - 32768);
}

static inline SHORT ps_axis_inverted(uint8_t value)
{
    return ps_axis(UINT8_MAX - value);
}

// The PS3 (third party), PS4 and PS5 gamepad reports share field names, only their layout differs.
// The d-pad is a hat in all of them, so it is passed in already decoded.
#define PS_FILL_GAMEPAD(gamepad, report, up, down, left, right)              \
    do                                                                       \
    {                                                                        \
        if ((report)->a)                                                     \
            (gamepad).wButtons |= XINPUT_GAMEPAD_A;                          \
        if ((report)->b)                                                     \
            (gamepad).wButtons |= XINPUT_GAMEPAD_B;                          \
        if ((report)->x)                                                     \
            (gamepad).wButtons |= XINPUT_GAMEPAD_X;                          \
        if ((report)->y)                                                     \
            (gamepad).wButtons |= XINPUT_GAMEPAD_Y;                          \
        if ((report)->leftShoulder)                                          \
            (gamepad).wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;              \
        if ((report)->rightShoulder)                                         \
            (gamepad).wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;             \
        if ((report)->leftThumbClick)                                        \
            (gamepad).wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;                 \
        if ((report)->rightThumbClick)                                       \
            (gamepad).wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB;                \
        if ((report)->start)                                                 \
            (gamepad).wButtons |= XINPUT_GAMEPAD_START;                      \
        if ((report)->back)                                                  \
            (gamepad).wButtons |= XINPUT_GAMEPAD_BACK;                       \
        if ((report)->guide)                                                 \
            (gamepad).wButtons |= XINPUT_GAMEPAD_GUIDE;                      \
        if (up)                                                              \
            (gamepad).wButtons |= XINPUT_GAMEPAD_DPAD_UP;                    \
        if (down)                                                            \
            (gamepad).wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;                  \
        if (left)                                                            \
            (gamepad).wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;                  \
        if (right)                                                           \
            (gamepad).wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;                 \
        (gamepad).bLeftTrigger = (report)->leftTrigger;                      \
        (gamepad).bRightTrigger = (report)->rightTrigger;                    \
        (gamepad).sThumbLX = ps_axis((report)->leftStickX);                  \
        (gamepad).sThumbLY = ps_axis_inverted((report)->leftStickY);         \
        (gamepad).sThumbRX = ps_axis((report)->rightStickX);                 \
        (gamepad).sThumbRY = ps_axis_inverted((report)->rightStickY);        \
    } while (0)

// Third party PlayStation controllers declare vendor defined feature reports that consoles look for,
// the same thing Santroller and SDL use to recognise them without knowing their VID/PID:
// 0x2621 for PS3, 0x2721 / 0xA783 for PS4 and 0x2821 / 0xA883 for PS5
static int find_ps_usages(hid_device *device)
{
    uint8_t desc[HID_API_MAX_REPORT_DESCRIPTOR_SIZE];
    int len = hid_get_report_descriptor(device, desc, sizeof(desc));
    uint32_t usage_page = 0;
    int pending = 0;
    int found = 0;
    int i = 0;
    while (i < len)
    {
        uint8_t prefix = desc[i];
        if (prefix == 0xFE)
        {
            // long item, nothing in it that matters here
            if (i + 1 >= len)
                break;
            i += 3 + desc[i + 1];
            continue;
        }
        int size = prefix & 0x03;
        if (size == 3)
            size = 4;
        if (i + 1 + size > len)
            break;
        uint32_t value = 0;
        for (int j = 0; j < size; j++)
            value |= (uint32_t)desc[i + 1 + j] << (8 * j);
        switch (prefix & 0xFC)
        {
        case 0x04: // Usage Page
            usage_page = value;
            break;
        case 0x08: // Usage, a 4 byte one carries its own page
        {
            uint32_t page = size == 4 ? value >> 16 : usage_page;
            uint16_t usage = value & 0xFFFF;
            if (page >= 0xFF00)
            {
                if (usage == 0x2621)
                    pending |= PS_USAGE_PS3;
                else if (usage == 0x2721 || usage == 0xA783)
                    pending |= PS_USAGE_PS4;
                else if (usage == 0x2821 || usage == 0xA883)
                    pending |= PS_USAGE_PS5;
            }
            break;
        }
        case 0xB0: // Feature
            found |= pending;
            pending = 0;
            break;
        case 0x80: // Input
        case 0x90: // Output
        case 0xA0: // Collection
        case 0xC0: // End Collection
            pending = 0;
            break;
        }
        i += 1 + size;
    }
    return found;
}

// Third party PS4 / PS5 controllers describe what they are in feature report 3, see ps4_parse_capabilities in Santroller
static bool ps_read_device_type(hid_device *device, console_type_t console, uint8_t *out_device_type)
{
    uint8_t data[64] = {0x03};
    int len = hid_get_feature_report(device, data, sizeof(data));
    const uint8_t *caps = NULL;
#define PS_CAPS_MAGIC(b) (console == ps5 ? (b) == 0x28 : ((b) == 0x27 || (b) == 0xA7))
    if (len >= 6 && PS_CAPS_MAGIC(data[2]))
        caps = &data[2];
    else if (len >= 4 && PS_CAPS_MAGIC(data[0]))
        caps = &data[0];
    else if (len >= 5 && PS_CAPS_MAGIC(data[1]))
        caps = &data[1];
#undef PS_CAPS_MAGIC
    if (!caps)
        return false;
    *out_device_type = caps[3];
    return true;
}

static bool detect_playstation_controller(struct CapsFlags *caps, long vidpid, hid_device *device)
{
    uint16_t vid = LOWORD(vidpid);
    uint16_t pid = HIWORD(vidpid);
    console_type_t console = xinput;
    bool third_party = false;
    if (vid == SONY_VID && pid == SONY_DS3_PID)
        console = ps3;
    else if (vid == SONY_VID && (pid == SONY_DS4_PID_1 || pid == SONY_DS4_PID_2 || pid == SONY_DS4_PID_3))
        console = ps4;
    else if (vid == SONY_VID && (pid == SONY_DS5_PID || pid == SONY_DS5_EDGE_PID))
        console = ps5;
    else
    {
        int usages = find_ps_usages(device);
        third_party = true;
        if (usages & PS_USAGE_PS5)
            console = ps5;
        else if (usages & PS_USAGE_PS4)
            console = ps4;
        else if (usages & PS_USAGE_PS3)
            console = ps3;
    }
    if (console == xinput)
        return false;

    caps->console_type = console;
    caps->device_type = gamepad;
    caps->subtype = XINPUT_DEVSUBTYPE_GAMEPAD;
    caps->pov = TRUE;

    if (console == ps3)
    {
        caps->ps3thirdparty = third_party;
        if (!third_party)
        {
            // a DualShock 3 sends nothing until it is told to start reporting
            uint8_t enable[] = {0xF4, 0x42, 0x0c, 0x00, 0x00};
            if (hid_send_feature_report(device, enable, sizeof(enable)) < 0)
                TRACE("Failed to enable DualShock 3 reports: %ls\n", hid_error(device));
        }
        TRACE("%s PS3 gamepad detected!\n", third_party ? "Third party" : "DualShock 3");
        return true;
    }

    uint8_t ps_device_type = 0x00;
    if (third_party && ps_read_device_type(device, console, &ps_device_type))
    {
        switch (ps_device_type)
        {
        case 0x01:
            if (console == ps4 && vid == REDOCTANE_XBOX_VID && pid == PS4_GHLIVE_DONGLE_PID)
            {
                caps->device_type = live_guitar;
                caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
            }
            else
            {
                caps->device_type = rb_guitar;
                caps->subtype = override_rb ? XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE : XINPUT_DEVSUBTYPE_GUITAR;
            }
            break;
        case 0x02:
            caps->device_type = rb_drum;
            caps->subtype = XINPUT_DEVSUBTYPE_DRUM_KIT;
            break;
        default:
            // wheels, fight sticks and the like still send the standard gamepad report
            break;
        }
    }
    TRACE("%s %s controller detected (device type %02x)!\n", third_party ? "Third party" : "First party",
          console == ps4 ? "PS4" : "PS5", ps_device_type);
    return true;
}

static const struct
{
    const char *name;
    uint32_t button;
} generic_button_names[] = {
    {"a", XINPUT_GAMEPAD_A},
    {"b", XINPUT_GAMEPAD_B},
    {"x", XINPUT_GAMEPAD_X},
    {"y", XINPUT_GAMEPAD_Y},
    {"lb", XINPUT_GAMEPAD_LEFT_SHOULDER},
    {"rb", XINPUT_GAMEPAD_RIGHT_SHOULDER},
    {"lt", GENERIC_BUTTON_LT},
    {"rt", GENERIC_BUTTON_RT},
    {"back", XINPUT_GAMEPAD_BACK},
    {"start", XINPUT_GAMEPAD_START},
    {"ls", XINPUT_GAMEPAD_LEFT_THUMB},
    {"rs", XINPUT_GAMEPAD_RIGHT_THUMB},
    {"guide", XINPUT_GAMEPAD_GUIDE},
    {"up", XINPUT_GAMEPAD_DPAD_UP},
    {"down", XINPUT_GAMEPAD_DPAD_DOWN},
    {"left", XINPUT_GAMEPAD_DPAD_LEFT},
    {"right", XINPUT_GAMEPAD_DPAD_RIGHT},
    {"tilt", GENERIC_BUTTON_TILT},
    {"none", 0},
};

// Reads a generic gamepad setting from input_config.ini, [generic_VVVV_PPPP] first and then [generic] (unless it's a
// device we have our own defaults for)
static void generic_config_string(struct GenericHid *generic, uint16_t vid, uint16_t pid, const char *key, const char *fallback, char *out, DWORD size)
{
    CHAR path[MAX_PATH];
    CHAR section[32];
    GetCurrentDirectoryA(MAX_PATH, path);
    strcat(path, "\\input_config.ini");
    snprintf(section, sizeof(section), "generic_%04x_%04x", vid, pid);
    bool builtin = generic->ps2_adapter || generic->wine_gamepad;
    GetPrivateProfileStringA(section, key, builtin ? fallback : "", out, size, path);
    if (out[0] == '\0' && !builtin)
        GetPrivateProfileStringA("generic", key, fallback, out, size, path);
}

static char *generic_trim(char *token)
{
    while (*token == ' ' || *token == '\t')
        token++;
    char *end = token + strlen(token);
    while (end > token && (end[-1] == ' ' || end[-1] == '\t'))
        *--end = '\0';
    return token;
}

// Fills map from a comma separated list of button names, entries past the end of the list do nothing
static void generic_parse_buttons(char *list, uint32_t *map, int count)
{
    memset(map, 0, count * sizeof(*map));
    int index = 0;
    char *context = NULL;
    for (char *token = strtok_r(list, ",", &context); token && index < count; token = strtok_r(NULL, ",", &context), index++)
    {
        token = generic_trim(token);
        bool known = false;
        for (size_t i = 0; i < sizeof(generic_button_names) / sizeof(generic_button_names[0]); i++)
        {
            if (strcasecmp(token, generic_button_names[i].name) == 0)
            {
                map[index] = generic_button_names[i].button;
                known = true;
                break;
            }
        }
        if (!known)
            TRACE("Unknown button '%s' in generic gamepad config, ignoring it\n", token);
    }
}

// Settings for unrecognised gamepads, from [generic] or [generic_VVVV_PPPP] in input_config.ini.
// There is no standard button order for HID gamepads, so buttons lists what HID button 1, 2, 3... turn into.
// The default is the order DualShock 4 / DualSense style pads (and Logitech pads in DirectInput mode) use:
// square, cross, circle, triangle, L1, R1, L2, R2, share, options, L3, R3, PS
// hat lists what the hat's up, down, left and right turn into, and subtype changes what the game is told the device is.
static void generic_load_config(struct ControllerMap *controller, struct GenericHid *generic)
{
    CHAR value[512];
    uint16_t vid = controller->caps.vid, pid = controller->caps.pid;

    // PS2 adapters number the buttons triangle, circle, cross, square, L1, R1, L2, R2, select, start, L3, R3
    generic_config_string(generic, vid, pid, "buttons", generic->ps2_adapter ? PS2_ADAPTER_GAMEPAD_BUTTONS : generic->wine_gamepad ? "a,b,x,y,lb,rb,back,start,ls,rs" : "x,a,b,y,lb,rb,lt,rt,back,start,ls,rs,guide", value, sizeof(value));
    TRACE("Generic gamepad button map: %s\n", value);
    generic_parse_buttons(value, generic->button_map, GENERIC_HID_MAX_BUTTONS);

    generic_config_string(generic, vid, pid, "hat", "up,down,left,right", value, sizeof(value));
    generic_parse_buttons(value, generic->hat_map, 4);

    generic_config_string(generic, vid, pid, "subtype", "", value, sizeof(value));
    char *subtype = generic_trim(value);
    if (subtype[0])
    {
        if (ParseSubtype(subtype, &controller->caps.subtype, &controller->caps.device_type))
            TRACE("Generic gamepad subtype: %s\n", subtype);
        else
            TRACE("Unknown subtype '%s' in generic gamepad config, ignoring it\n", subtype);
    }
}

static void generic_set_value(struct GenericHid *generic, generic_value_role_t role, const HIDP_VALUE_CAPS *caps, USAGE usage)
{
    generic_value_t *value = &generic->values[role];
    value->present = TRUE;
    value->page = caps->UsagePage;
    value->usage = usage;
    value->bits = caps->BitSize;
    value->min = caps->LogicalMin;
    value->max = caps->LogicalMax;
    // plenty of descriptors give an unsigned maximum that only fits when read as signed, e.g. 0xFFFF as -1
    if (value->max <= value->min && value->bits > 0 && value->bits < 32)
    {
        value->min = 0;
        value->max = (LONG)((1UL << value->bits) - 1);
    }
}

// Work out which of the device's axes are the sticks and triggers, the same guesses SDL makes for unknown gamepads
static bool generic_hid_open(struct ControllerMap *controller, const char *path)
{
    HANDLE handle = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (handle == INVALID_HANDLE_VALUE)
    {
        TRACE("Generic gamepad: unable to open %s (%lu)\n", path, GetLastError());
        return false;
    }
    PHIDP_PREPARSED_DATA preparsed = NULL;
    BOOLEAN got_preparsed = HidD_GetPreparsedData(handle, &preparsed);
    CloseHandle(handle);
    if (!got_preparsed)
    {
        TRACE("Generic gamepad: unable to get preparsed data for %s\n", path);
        return false;
    }

    HIDP_CAPS caps;
    if (HidP_GetCaps(preparsed, &caps) != HIDP_STATUS_SUCCESS || caps.InputReportByteLength > GENERIC_HID_MAX_REPORT)
    {
        TRACE("Generic gamepad: unusable input report (%u bytes)\n", caps.InputReportByteLength);
        HidD_FreePreparsedData(preparsed);
        return false;
    }

    struct GenericHid *generic = calloc(1, sizeof(*generic));
    generic->preparsed = preparsed;
    generic->ps2_adapter = controller->caps.vid == SHANWAN_VID && controller->caps.pid == SHANWAN_PS2_ADAPTER_PID;
    generic->wine_gamepad = controller->caps.wine_gamepad;
    generic->report_length = caps.InputReportByteLength;

    USHORT value_count = caps.NumberInputValueCaps;
    HIDP_VALUE_CAPS *value_caps = calloc(value_count ? value_count : 1, sizeof(*value_caps));
    if (value_count && HidP_GetValueCaps(HidP_Input, value_caps, &value_count, preparsed) != HIDP_STATUS_SUCCESS)
        value_count = 0;

    USHORT button_count = caps.NumberInputButtonCaps;
    HIDP_BUTTON_CAPS *button_caps = calloc(button_count ? button_count : 1, sizeof(*button_caps));
    if (button_count && HidP_GetButtonCaps(HidP_Input, button_caps, &button_count, preparsed) != HIDP_STATUS_SUCCESS)
        button_count = 0;

    // Only one input report is read, prefer whichever holds the X axis, otherwise the buttons
    bool found_report = false;
    for (USHORT i = 0; i < value_count && !found_report; i++)
    {
        USAGE first = value_caps[i].IsRange ? value_caps[i].Range.UsageMin : value_caps[i].NotRange.Usage;
        USAGE last = value_caps[i].IsRange ? value_caps[i].Range.UsageMax : first;
        if (value_caps[i].UsagePage == HID_USAGE_PAGE_GENERIC && first <= HID_USAGE_GENERIC_X && last >= HID_USAGE_GENERIC_X)
        {
            generic->report_id = value_caps[i].ReportID;
            found_report = true;
        }
    }
    for (USHORT i = 0; i < button_count && !found_report; i++)
    {
        if (button_caps[i].UsagePage == HID_USAGE_PAGE_BUTTON)
        {
            generic->report_id = button_caps[i].ReportID;
            found_report = true;
        }
    }

    const HIDP_VALUE_CAPS *axes[0x40] = {0};
    const HIDP_VALUE_CAPS *accelerator = NULL;
    const HIDP_VALUE_CAPS *brake = NULL;
    for (USHORT i = 0; i < value_count; i++)
    {
        if (value_caps[i].ReportID != generic->report_id)
            continue;
        USAGE first = value_caps[i].IsRange ? value_caps[i].Range.UsageMin : value_caps[i].NotRange.Usage;
        USAGE last = value_caps[i].IsRange ? value_caps[i].Range.UsageMax : first;
        for (USAGE usage = first; usage <= last && usage >= first; usage++)
        {
            if (value_caps[i].UsagePage == HID_USAGE_PAGE_GENERIC && usage < 0x40 && !axes[usage])
                axes[usage] = &value_caps[i];
            if (value_caps[i].UsagePage == HID_USAGE_PAGE_SIMULATION && usage == HID_USAGE_SIMULATION_ACCELERATOR)
                accelerator = &value_caps[i];
            if (value_caps[i].UsagePage == HID_USAGE_PAGE_SIMULATION && usage == HID_USAGE_SIMULATION_BRAKE)
                brake = &value_caps[i];
        }
    }

#define GENERIC_AXIS(role, usage)                                      \
    do                                                                 \
    {                                                                  \
        if (axes[usage])                                               \
            generic_set_value(generic, role, axes[usage], usage);      \
    } while (0)
    GENERIC_AXIS(generic_lx, HID_USAGE_GENERIC_X);
    GENERIC_AXIS(generic_ly, HID_USAGE_GENERIC_Y);
    GENERIC_AXIS(generic_hat, HID_USAGE_GENERIC_HATSWITCH);
    if (axes[HID_USAGE_GENERIC_RZ])
    {
        // most HID gamepads: right stick on Z / Rz, analog triggers (if any) on Rx / Ry or brake / accelerator
        GENERIC_AXIS(generic_rx, HID_USAGE_GENERIC_Z);
        GENERIC_AXIS(generic_ry, HID_USAGE_GENERIC_RZ);
        GENERIC_AXIS(generic_lt, HID_USAGE_GENERIC_RX);
        GENERIC_AXIS(generic_rt, HID_USAGE_GENERIC_RY);
    }
    else if (axes[HID_USAGE_GENERIC_RX] && axes[HID_USAGE_GENERIC_RY])
    {
        // Xbox style: right stick on Rx / Ry and both triggers sharing Z
        GENERIC_AXIS(generic_rx, HID_USAGE_GENERIC_RX);
        GENERIC_AXIS(generic_ry, HID_USAGE_GENERIC_RY);
        GENERIC_AXIS(generic_combined_triggers, HID_USAGE_GENERIC_Z);
    }
    else
    {
        GENERIC_AXIS(generic_rx, HID_USAGE_GENERIC_Z);
    }
    if (generic->wine_gamepad)
    {
        // read it the way Wine's XInput does: sticks on X / Y and Rx / Ry with Y already pointing up, triggers on Z / Rz,
        // or older versions put both triggers on Z
        for (int role = generic_lx; role <= generic_combined_triggers; role++)
            generic->values[role].present = FALSE;
        GENERIC_AXIS(generic_lx, HID_USAGE_GENERIC_X);
        GENERIC_AXIS(generic_ly, HID_USAGE_GENERIC_Y);
        GENERIC_AXIS(generic_rx, HID_USAGE_GENERIC_RX);
        GENERIC_AXIS(generic_ry, HID_USAGE_GENERIC_RY);
        if (axes[HID_USAGE_GENERIC_RZ])
        {
            GENERIC_AXIS(generic_lt, HID_USAGE_GENERIC_Z);
            GENERIC_AXIS(generic_rt, HID_USAGE_GENERIC_RZ);
        }
        else
        {
            GENERIC_AXIS(generic_combined_triggers, HID_USAGE_GENERIC_Z);
        }
        generic->values[generic_ly].invert = TRUE;
        generic->values[generic_ry].invert = TRUE;
    }
#undef GENERIC_AXIS
    if (brake)
        generic_set_value(generic, generic_lt, brake, HID_USAGE_SIMULATION_BRAKE);
    if (accelerator)
        generic_set_value(generic, generic_rt, accelerator, HID_USAGE_SIMULATION_ACCELERATOR);

    // input_config.ini can replace those guesses, e.g. rx=-y- for "the right stick's X is the top half of the Y axis, flipped"
    // a trailing + or - only uses the side of the axis from its centre to its max or min, a leading - flips it
    static const char *role_keys[] = {"lx", "ly", "rx", "ry", "lt", "rt", "triggers"};
    static const struct
    {
        const char *name;
        USAGE usage;
    } axis_names[] = {
        {"x", HID_USAGE_GENERIC_X},
        {"y", HID_USAGE_GENERIC_Y},
        {"z", HID_USAGE_GENERIC_Z},
        {"rx", HID_USAGE_GENERIC_RX},
        {"ry", HID_USAGE_GENERIC_RY},
        {"rz", HID_USAGE_GENERIC_RZ},
        {"slider", HID_USAGE_GENERIC_SLIDER},
        {"dial", HID_USAGE_GENERIC_DIAL},
        {"wheel", HID_USAGE_GENERIC_WHEEL},
        {"brake", HID_USAGE_SIMULATION_BRAKE},
        {"accelerator", HID_USAGE_SIMULATION_ACCELERATOR},
    };
    for (int role = 0; role < (int)(sizeof(role_keys) / sizeof(role_keys[0])); role++)
    {
        CHAR setting[64];
        generic_config_string(generic, controller->caps.vid, controller->caps.pid, role_keys[role], "", setting, sizeof(setting));
        char *source = generic_trim(setting);
        if (!source[0])
            continue;
        generic->values[role].present = FALSE;
        if (strcasecmp(source, "none") == 0)
            continue;
        BOOL invert = FALSE;
        int half = 0;
        if (source[0] == '-')
        {
            invert = TRUE;
            source++;
        }
        size_t length = strlen(source);
        if (length && (source[length - 1] == '+' || source[length - 1] == '-'))
        {
            half = source[length - 1] == '+' ? 1 : -1;
            source[length - 1] = '\0';
        }
        const HIDP_VALUE_CAPS *found = NULL;
        USAGE usage = 0;
        for (size_t i = 0; i < sizeof(axis_names) / sizeof(axis_names[0]); i++)
        {
            if (strcasecmp(source, axis_names[i].name) != 0)
                continue;
            usage = axis_names[i].usage;
            if (usage == HID_USAGE_SIMULATION_BRAKE)
                found = brake;
            else if (usage == HID_USAGE_SIMULATION_ACCELERATOR)
                found = accelerator;
            else
                found = axes[usage];
            break;
        }
        if (!found)
        {
            TRACE("Generic gamepad has no '%s' axis for %s, leaving it unmapped\n", source, role_keys[role]);
            continue;
        }
        generic_set_value(generic, role, found, usage);
        generic->values[role].half = half;
        generic->values[role].invert = invert;
    }
    free(value_caps);
    free(button_caps);

    generic_load_config(controller, generic);
    if (generic->ps2_adapter)
    {
        // a guitar holds d-pad left, so the first report says which one is plugged in
        TRACE("PS2 usb adapter detected!\n");
        controller->caps.ps2needschecking = true;
    }
    controller->generic = generic;
    controller->caps.pov = generic->values[generic_hat].present;

    static const char *role_names[] = {"lx", "ly", "rx", "ry", "lt", "rt", "combined triggers", "hat"};
    TRACE("Generic gamepad: report %u, %u bytes\n", generic->report_id, generic->report_length);
    for (int i = 0; i < generic_value_count; i++)
    {
        if (generic->values[i].present)
            TRACE("  %s: page %02x usage %02x (%ld - %ld, %u bits)%s%s\n", role_names[i], generic->values[i].page,
                  generic->values[i].usage, generic->values[i].min, generic->values[i].max, generic->values[i].bits,
                  generic->values[i].half ? (generic->values[i].half > 0 ? " centre to max" : " centre to min") : "",
                  generic->values[i].invert ? " inverted" : "");
    }
    return true;
}

// Reads a value scaled to 0 - 65535, false when it is missing or outside its range (e.g. a centred hat)
static bool generic_read_value(struct GenericHid *generic, generic_value_role_t role, PCHAR report, uint32_t *out)
{
    generic_value_t *value = &generic->values[role];
    if (!value->present)
        return false;
    ULONG raw;
    if (HidP_GetUsageValue(HidP_Input, value->page, 0, value->usage, &raw, generic->preparsed, report, generic->report_length) != HIDP_STATUS_SUCCESS)
        return false;
    LONG signed_value = (LONG)raw;
    if (value->min < 0 && value->bits > 0 && value->bits < 32 && (raw & (1UL << (value->bits - 1))))
        signed_value = (LONG)(raw | ~((1UL << value->bits) - 1));
    if (signed_value < value->min || signed_value > value->max || value->max == value->min)
        return false;
    if (role == generic_hat)
    {
        // hats aren't scaled, the caller wants the direction
        *out = (uint32_t)(signed_value - value->min);
        return true;
    }
    uint32_t scaled = (uint32_t)(((int64_t)signed_value - value->min) * 65535 / ((int64_t)value->max - value->min));
    if (value->half > 0)
        scaled = scaled > 32768 ? min((scaled - 32768) * 2, 65535) : 0;
    else if (value->half < 0)
        scaled = scaled < 32768 ? min((32768 - scaled) * 2, 65535) : 0;
    if (value->invert)
        scaled = 65535 - scaled;
    *out = scaled;
    return true;
}

static void generic_press(XINPUT_GAMEPAD *gamepad, uint32_t button)
{
    if (button == GENERIC_BUTTON_LT)
        gamepad->bLeftTrigger = 255;
    else if (button == GENERIC_BUTTON_RT)
        gamepad->bRightTrigger = 255;
    else if (button == GENERIC_BUTTON_TILT)
        gamepad->sThumbRY = 32767;
    else
        gamepad->wButtons |= (WORD)button;
}

// Copies a report from hidapi into the layout HidP wants, false if it isn't the report holding the gamepad's controls
static bool generic_build_report(struct GenericHid *generic, const uint8_t *data, int size, uint8_t *report)
{
    memset(report, 0, GENERIC_HID_MAX_REPORT);
    if (size <= 0)
        return false;
    if (generic->report_id)
    {
        if (data[0] != generic->report_id)
            return false;
        memcpy(report, data, min(size, generic->report_length));
    }
    else
    {
        // hidapi drops the 0 report ID windows puts in front of reports from devices without report IDs, but HidP wants it
        memcpy(report + 1, data, min(size, generic->report_length - 1));
    }
    return true;
}

// The hat as UP / DOWN / LEFT / RIGHT bits, 0 when centred or missing
static uint8_t generic_read_hat(struct GenericHid *generic, const uint8_t *report)
{
    uint32_t value;
    if (!generic_read_value(generic, generic_hat, (PCHAR)report, &value))
        return 0;
    LONG positions = generic->values[generic_hat].max - generic->values[generic_hat].min + 1;
    // a 4 position hat only has the cardinal directions
    if (positions == 4)
        value *= 2;
    return value < 8 ? dpad_bindings_reverse[value] : 0;
}

static void generic_hid_update(struct GenericHid *generic, const uint8_t *data, int size, XINPUT_GAMEPAD *gamepad)
{
    uint8_t report[GENERIC_HID_MAX_REPORT];
    // anything other than the gamepad's report keeps the last state
    if (!generic_build_report(generic, data, size, report))
        return;

    uint32_t value;
    if (generic_read_value(generic, generic_lx, (PCHAR)report, &value))
        gamepad->sThumbLX = (SHORT)(value - 32768);
    if (generic_read_value(generic, generic_ly, (PCHAR)report, &value))
        gamepad->sThumbLY = (SHORT)(32767 - value);
    if (generic_read_value(generic, generic_rx, (PCHAR)report, &value))
        gamepad->sThumbRX = (SHORT)(value - 32768);
    if (generic_read_value(generic, generic_ry, (PCHAR)report, &value))
        gamepad->sThumbRY = (SHORT)(32767 - value);
    if (generic_read_value(generic, generic_lt, (PCHAR)report, &value))
        gamepad->bLeftTrigger = value >> 8;
    if (generic_read_value(generic, generic_rt, (PCHAR)report, &value))
        gamepad->bRightTrigger = value >> 8;
    if (generic_read_value(generic, generic_combined_triggers, (PCHAR)report, &value))
    {
        // above the middle is the left trigger, below is the right
        if (value > 32768)
            gamepad->bLeftTrigger = (value - 32768) >> 7;
        else
            gamepad->bRightTrigger = min((32768 - value) >> 7, 255);
    }

    uint8_t dpad = generic_read_hat(generic, report);
    if (dpad & UP)
        generic_press(gamepad, generic->hat_map[0]);
    if (dpad & DOWN)
        generic_press(gamepad, generic->hat_map[1]);
    if (dpad & LEFT)
        generic_press(gamepad, generic->hat_map[2]);
    if (dpad & RIGHT)
        generic_press(gamepad, generic->hat_map[3]);

    USAGE usages[128];
    ULONG usage_count = sizeof(usages) / sizeof(usages[0]);
    if (HidP_GetUsages(HidP_Input, HID_USAGE_PAGE_BUTTON, 0, usages, &usage_count, generic->preparsed, (PCHAR)report, generic->report_length) == HIDP_STATUS_SUCCESS)
    {
        for (ULONG i = 0; i < usage_count; i++)
        {
            if (usages[i] < 1 || usages[i] > GENERIC_HID_MAX_BUTTONS)
                continue;
            generic_press(gamepad, generic->button_map[usages[i] - 1]);
        }
    }
    if (generic->wine_gamepad)
    {
        // Wine puts the guide button on its own page
        usage_count = sizeof(usages) / sizeof(usages[0]);
        if (HidP_GetUsages(HidP_Input, (USAGE)0xFF00, 0, usages, &usage_count, generic->preparsed, (PCHAR)report, generic->report_length) == HIDP_STATUS_SUCCESS && usage_count)
            gamepad->wButtons |= XINPUT_GAMEPAD_GUIDE;
    }
}

// PS2 to USB adapters can't tell us whether a gamepad or a guitar is plugged in, but PS2 guitars always hold d-pad left
// so the first report gives it away. Until then the device reports as disconnected.
static void ps2_adapter_check(struct ControllerMap *controller, const uint8_t *data, int size)
{
    if (!controller->caps.ps2needschecking || size <= 0)
        return;
    bool left;
    if (controller->caps.console_type == generic_hid && controller->generic)
    {
        uint8_t report[GENERIC_HID_MAX_REPORT];
        if (!generic_build_report(controller->generic, data, size, report))
            return;
        left = generic_read_hat(controller->generic, report) & LEFT;
    }
    else if (controller->caps.console_type == ps3)
    {
        // this adapter copies the PS2 report onto a DualShock 3 one
        left = ((PS3Gamepad_Data_t *)data)->dpadLeft;
    }
    else
    {
        controller->caps.ps2needschecking = false;
        return;
    }
    controller->caps.ps2needschecking = false;
    if (!left)
    {
        TRACE("PS2 gamepad detected!\n");
        return;
    }
    TRACE("Setting subtype to guitar!\n");
    TRACE("PS2 guitar detected!\n");
    controller->caps.subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
    controller->caps.device_type = gh_guitar;
    if (controller->caps.console_type == generic_hid)
    {
        struct GenericHid *generic = controller->generic;
        char buttons[] = PS2_ADAPTER_GUITAR_BUTTONS;
        // d-pad left is always held, so it isn't passed on, strum is up and down
        char hat[] = "up,down,none,right";
        generic_parse_buttons(buttons, generic->button_map, GENERIC_HID_MAX_BUTTONS);
        generic_parse_buttons(hat, generic->hat_map, 4);
        // whammy is the left stick's Y axis, resting in the centre and going up when pushed
        generic->values[generic_rx] = generic->values[generic_ly];
        generic->values[generic_rx].half = -1;
        generic->values[generic_rx].invert = FALSE;
        generic->values[generic_lx].present = FALSE;
        generic->values[generic_ly].present = FALSE;
        generic->values[generic_ry].present = FALSE;
    }
}

#define SANTROLLER_DEVICE_REPORT_ID_FEATURES        0x10
#define SANTROLLER_DEVICE_FEATURES_SET_REPORT_SIZE  2
#define SANTROLLER_DEVICE_FEATURES_GET_REPORT_SIZE  3

#define SANTROLLER_DEVICE_CAPABILITY_STANDARD_PLAYER_LEDS 0x01
#define SANTROLLER_DEVICE_CAPABILITY_JOYSTICK_RGB         0x02
#define SANTROLLER_DEVICE_CAPABILITY_INSTRUMENT_LED       0x04
#define SANTROLLER_DEVICE_CAPABILITY_RUMBLE               0x08
#define SANTROLLER_DEVICE_CAPABILITY_DPAD_AS_BUTTONS      0x10
#define SANTROLLER_DEVICE_CAPABILITY_Y_AXIS_INVERTED      0x20

#define SYSFS_USB_DEVICES "Z:\\sys\\bus\\usb\\devices"

// Reads a sysfs attribute as text, without the trailing newline
static bool sysfs_read_text(const char *device, const char *attribute, char *out, DWORD size)
{
    CHAR path[MAX_PATH];
    snprintf(path, sizeof(path), SYSFS_USB_DEVICES "\\%s\\%s", device, attribute);
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD read = 0;
    BOOL ok = ReadFile(file, out, size - 1, &read, NULL);
    CloseHandle(file);
    if (!ok)
        return false;
    out[read] = '\0';
    while (read && (out[read - 1] == '\n' || out[read - 1] == '\r' || out[read - 1] == ' '))
        out[--read] = '\0';
    return true;
}

// Whether a USB device in sysfs has this VID / PID, and this serial when we have one (USB serials are ASCII)
static bool sysfs_device_matches(const char *device, uint16_t vid, uint16_t pid, const wchar_t *serial, bool diagnose)
{
    CHAR value[128];
    // interfaces are named bus-port:config.interface, we only want the devices themselves
    if (device[0] == '.' || strchr(device, ':'))
        return false;
    if (!sysfs_read_text(device, "idVendor", value, sizeof(value)) || strtoul(value, NULL, 16) != vid)
        return false;
    if (!sysfs_read_text(device, "idProduct", value, sizeof(value)) || strtoul(value, NULL, 16) != pid)
        return false;
    if (serial && serial[0])
    {
        CHAR narrow_serial[128] = {0};
        for (int i = 0; serial[i] && i < (int)sizeof(narrow_serial) - 1; i++)
            narrow_serial[i] = (CHAR)serial[i];
        if (!sysfs_read_text(device, "serial", value, sizeof(value)))
        {
            if (diagnose)
                TRACE("Sysfs device %s matches %04x:%04x but its serial is unavailable (expected %s)\n",
                      device, vid, pid, narrow_serial);
            return false;
        }
        if (strcasecmp(value, narrow_serial) != 0)
        {
            if (diagnose)
                TRACE("Sysfs device %s matches %04x:%04x but serial %s does not match %s\n",
                      device, vid, pid, value, narrow_serial);
            return false;
        }
    }
    return true;
}

// Under Wine's SDL backend the version a device reports is its evdev version, which Linux fills in with the HID spec
// version (bcdHID) rather than bcdDevice. Santroller 1 keeps its device type in bcdDevice, so read the real one from
// sysfs. index picks between devices that match when there's no serial to tell them apart.
static bool sysfs_read_bcd_device(uint16_t vid, uint16_t pid, const wchar_t *serial, int index, uint16_t *bcd_device)
{
    if (!IsWine())
        return false;
    WIN32_FIND_DATAA entry;
    HANDLE find = FindFirstFileA(SYSFS_USB_DEVICES "\\*", &entry);
    if (find == INVALID_HANDLE_VALUE)
        return false;
    bool found = false;
    int seen = 0;
    do
    {
        CHAR value[16];
        if (sysfs_device_matches(entry.cFileName, vid, pid, serial, false) && seen++ == index &&
            sysfs_read_text(entry.cFileName, "bcdDevice", value, sizeof(value)))
        {
            *bcd_device = (uint16_t)strtoul(value, NULL, 16);
            TRACE("bcdDevice for %04x:%04x from %s: %04x\n", vid, pid, entry.cFileName, *bcd_device);
            found = true;
        }
    } while (!found && seen <= index && FindNextFileA(find, &entry));
    FindClose(find);
    return found;
}

static bool sysfs_serial_is_unique(uint16_t vid, uint16_t pid, const wchar_t *serial)
{
    WIN32_FIND_DATAA entry;
    HANDLE find = FindFirstFileA(SYSFS_USB_DEVICES "\\*", &entry);
    if (find == INVALID_HANDLE_VALUE)
    {
        TRACE("Unable to enumerate sysfs USB devices for serial matching (%lu)\n", GetLastError());
        return false;
    }
    int matches = 0;
    do
    {
        if (sysfs_device_matches(entry.cFileName, vid, pid, serial, false))
            matches++;
    } while (FindNextFileA(find, &entry));
    DWORD error = GetLastError();
    FindClose(find);
    if (error != ERROR_NO_MORE_FILES)
    {
        TRACE("Unable to finish enumerating sysfs USB devices (%lu)\n", error);
        return false;
    }
    if (matches != 1)
        TRACE("Cannot use heuristic serial %ls: %d matching sysfs USB devices\n", serial, matches);
    return matches == 1;
}

// The SDL backend in Wine only passes a device's VID, PID, version, name and serial through, so the vendor descriptors
// Santroller 2 and XInput devices use to say what they are never reach us. Linux keeps every USB device's raw
// descriptors in sysfs though, and Wine maps / to Z:, so read them from there like SDL does on Linux.
// Looks through the USB devices matching vid / pid (and serial, when we have one) for the index'th gamepad interface,
// giving its Santroller 2 sub type and capabilities, or with xinput set, its XInput subtype.
static bool sysfs_read_identity(uint16_t vid, uint16_t pid, const wchar_t *serial, int index, bool xinput, uint8_t *subtype, uint8_t *capabilities)
{
    if (!IsWine())
        return false;
    WIN32_FIND_DATAA entry;
    HANDLE find = FindFirstFileA(SYSFS_USB_DEVICES "\\*", &entry);
    if (find == INVALID_HANDLE_VALUE)
    {
        TRACE("Unable to read " SYSFS_USB_DEVICES " (%lu)\n", GetLastError());
        return false;
    }
    bool found = false;
    bool matched_device = false;
    int seen = 0;
    static uint8_t descriptors[65536];
    do
    {
        if (!sysfs_device_matches(entry.cFileName, vid, pid, serial, true))
            continue;
        matched_device = true;

        CHAR path[MAX_PATH];
        snprintf(path, sizeof(path), SYSFS_USB_DEVICES "\\%s\\descriptors", entry.cFileName);
        HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (file == INVALID_HANDLE_VALUE)
        {
            TRACE("Unable to open descriptors for sysfs device %s (%lu)\n", entry.cFileName, GetLastError());
            continue;
        }
        DWORD length = 0, read;
        while (length < sizeof(descriptors))
        {
            if (!ReadFile(file, descriptors + length, sizeof(descriptors) - length, &read, NULL))
            {
                TRACE("Unable to read descriptors for sysfs device %s after %lu bytes (%lu)\n",
                      entry.cFileName, length, GetLastError());
                break;
            }
            if (!read)
                break;
            length += read;
        }
        CloseHandle(file);

        // the device descriptor, then each configuration descriptor with its interfaces, endpoints and class descriptors
        bool in_interface = false;
        uint8_t class = 0, sub_class = 0, protocol = 0;
        int seen_before = seen;
        DWORD i;
        for (i = 0; i + 2 <= length && descriptors[i] >= 2 && i + descriptors[i] <= length && !found; i += descriptors[i])
        {
            const uint8_t *descriptor = descriptors + i;
            if (descriptor[1] == 0x04 && descriptor[0] >= 9)
            {
                // only look at each interface's first alternate setting
                in_interface = descriptor[3] == 0;
                class = descriptor[5];
                sub_class = descriptor[6];
                protocol = descriptor[7];
                continue;
            }
            if (!in_interface)
                continue;
            if (!xinput && descriptor[1] == 0xFF && descriptor[0] >= 9 && memcmp(descriptor + 2, "SANT", 4) == 0)
            {
                in_interface = false;
                if (seen++ == index)
                {
                    *subtype = descriptor[7];
                    *capabilities = descriptor[8];
                    found = true;
                }
            }
            else if (xinput && descriptor[1] == 0x21 && descriptor[0] >= 5 && class == 0xFF && sub_class == 0x5D && protocol == 0x01)
            {
                in_interface = false;
                if (seen++ == index)
                {
                    *subtype = descriptor[4];
                    *capabilities = 0;
                    found = true;
                }
            }
        }
        if (found)
            TRACE("Found %s descriptor for %04x:%04x interface %d in %s: %02x\n", xinput ? "XInput" : "Santroller", vid, pid, index, entry.cFileName, *subtype);
        else
        {
            if (i < length)
                TRACE("Stopped parsing descriptors for sysfs device %s at byte %lu of %lu\n", entry.cFileName, i, length);
            TRACE("Sysfs device %s: read %lu descriptor bytes, found %d %s descriptors (wanted interface %d)\n",
                  entry.cFileName, length, seen - seen_before, xinput ? "XInput" : "Santroller", index);
        }
    } while (!found && FindNextFileA(find, &entry));
    if (!found && !matched_device)
        TRACE("No sysfs USB device matched %04x:%04x and the requested serial\n", vid, pid);
    FindClose(find);
    return found;
}

// Sets the subtype from the sub type and capabilities a Santroller 2 interface reports, either in its features report
// or in the SANT vendor descriptor after the interface in the USB configuration descriptor
static void santroller2_apply_identity(struct CapsFlags *caps, uint8_t sub_type, uint8_t capabilities)
{
    caps->dpad_as_buttons = (capabilities & SANTROLLER_DEVICE_CAPABILITY_DPAD_AS_BUTTONS) != 0;
    caps->y_axis_inverted = (sub_type == GAMEPAD) && ((capabilities & SANTROLLER_DEVICE_CAPABILITY_Y_AXIS_INVERTED) != 0);

    switch (sub_type) {
    case STAGE_KIT:
        caps->subtype = XINPUT_DEVSUBTYPE_STAGE_KIT;
        caps->device_type = stage_kit;
        TRACE("Santroller 2 stage kit detected!\n");
        break;
    case GAMEPAD:
        caps->subtype = XINPUT_DEVSUBTYPE_GAMEPAD;
        caps->device_type = gamepad;
        TRACE("Santroller 2 gamepad detected!\n");
        break;
    case DANCE_PAD:
        caps->subtype = XINPUT_DEVSUBTYPE_DANCE_PAD;
        caps->device_type = gamepad;
        TRACE("Santroller 2 dance pad detected!\n");
        break;
    case GUITAR_HERO_GUITAR:
    case GUITAR_HERO_GUITAR_WT:
    case FORTNITE_GUITAR:
    case FORTNITE_GUITAR_STRUM:
        caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
        caps->device_type = gh_guitar;
        TRACE("Santroller 2 gh guitar detected!\n");
        break;
    case ROCK_BAND_GUITAR:
        caps->subtype = XINPUT_DEVSUBTYPE_GUITAR;
        caps->device_type = rb_guitar;
        TRACE("Santroller 2 rb guitar detected!\n");
        if (override_rb)
        {
            trace_log_printf("Overriding RB guitar subtype with GH guitar subtype\n");
            caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
        }
        break;
    case GUITAR_HERO_DRUMS:
    case FORTNITE_DRUMS:
        caps->subtype = XINPUT_DEVSUBTYPE_DRUM_KIT;
        caps->device_type = gh_drum;
        TRACE("Santroller 2 gh drum detected!\n");
        break;
    case ROCK_BAND_DRUMS:
        caps->subtype = XINPUT_DEVSUBTYPE_DRUM_KIT;
        caps->device_type = rb_drum;
        TRACE("Santroller 2 rb drum detected!\n");
        break;
    case LIVE_GUITAR:
        caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
        caps->device_type = live_guitar;
        TRACE("Santroller 2 live guitar detected!\n");
        break;
    case DJ_HERO_TURNTABLE:
        caps->subtype = XINPUT_DEVSUBTYPE_TURNTABLE;
        caps->device_type = turntable;
        TRACE("Santroller 2 turntable detected!\n");
        break;
    case ROCK_BAND_PRO_KEYS:
        caps->subtype = XINPUT_DEVSUBTYPE_PRO_KEYS;
        caps->device_type = pro_keys;
        TRACE("Santroller 2 pro keys detected!\n");
        break;
    case ROCK_BAND_PRO_GUITAR_MUSTANG:
        caps->subtype = XINPUT_DEVSUBTYPE_PRO_GUITAR;
        caps->device_type = pro_guitar_mustang;
        TRACE("Santroller 2 pro guitar mustang detected!\n");
        break;
    case ROCK_BAND_PRO_GUITAR_SQUIRE:
        caps->subtype = XINPUT_DEVSUBTYPE_PRO_GUITAR;
        caps->device_type = pro_guitar_squire;
        TRACE("Santroller 2 pro guitar squire detected!\n");
        break;
    case TAIKO:
        caps->subtype = XINPUT_DEVSUBTYPE_DRUM_KIT;
        caps->device_type = gh_drum;
        TRACE("Santroller 2 taiko detected!\n");
        break;
    case ARCADE:
        caps->subtype = XINPUT_DEVSUBTYPE_ARCADE_PAD;
        caps->device_type = gamepad;
        TRACE("Santroller 2 arcade detected!\n");
        break;
    default:
        caps->subtype = XINPUT_DEVSUBTYPE_GAMEPAD;
        caps->device_type = gamepad;
        TRACE("Santroller 2 subtype %d detected!\n", sub_type);
        break;
    }
}

// serial and sibling (how many devices with the same VID, PID and serial came before this one) pick the interface on
// composite devices when we have to look at its USB descriptors
static void dinput_fill_caps(struct CapsFlags *caps, long vidpid, uint16_t revision, hid_device *device, const wchar_t *serial, int sibling, const wchar_t *fallback_serial)
{
    // over USB, Wine's SDL backend gives us bcdHID (0x0101, 0x0111) instead of the bcdDevice the device type is in.
    // Over Bluetooth the version is the PnP ID / Device ID version, which the firmware fills in like bcdDevice
    // (type << 8, low byte 0), and there's no USB device to look up, so only go to sysfs when it looks like bcdHID
    if (vidpid == MAKELONG(0x1209, 0x2882) && (revision & 0xFF) && !(device && IsVendorHidRaw(0x1209)))
    {
        uint16_t bcd_device;
        if (sysfs_read_bcd_device(0x1209, 0x2882, serial, serial && serial[0] ? 0 : sibling, &bcd_device))
            revision = bcd_device;
    }
    int i;
    HRESULT hr;
    static const unsigned long wireless_products[] = {
        MAKELONG(0x045e, 0x0291) /* microsoft receiver */,
        MAKELONG(0x045e, 0x02a9) /* microsoft receiver (3rd party) */,
        MAKELONG(0x045e, 0x02a1) /* microsoft controller (xpad) */,
    };
    static const unsigned long ps4_products[] = {
        MAKELONG(0x0e6f, 0x024a) /* PS4 Riffmaster */,
        MAKELONG(0x0e6f, 0x0173) /* PDP Jaguar */,
        MAKELONG(0x0738, 0x8261) /* MadCatz Stratocaster */,
        MAKELONG(0x3651, 0x5500) /* PS4 CRKD SG - Dongle */,
        MAKELONG(0x3651, 0x1500) /* PS4 CRKD SG - Wired */
    };
    static const unsigned long ps5_products[] = {
        MAKELONG(0x0e6f, 0x0249) /* PS5 Riffmaster */,
        MAKELONG(0x3651, 0x5600) /* PS5 CRKD SG - Dongle */,
        MAKELONG(0x3651, 0x1600) /* PS5 CRKD SG - Wired */
    };
    static const unsigned long raphnet_wii_products[] = {
        MAKELONG(0x289b, 0x0080) /* 1-player WUSBMote v2.2 (w/advXarch) */,
        MAKELONG(0x289b, 0x0081) /* 2-player WUSBMote v2.2 (w/advXarch) */,
        MAKELONG(0x289b, 0x0028) /* 1-player WUSBMote v2.0 (w/advXarch) */,
        MAKELONG(0x289b, 0x0029) /* 2-player WUSBMote v2.0 (w/advXarch) */,
        MAKELONG(0x289b, 0x002B) /* 1-player WUSBMote v2.1 (w/advXarch) */,
        MAKELONG(0x289b, 0x002C) /* 2-player WUSBMote v2.1 (w/advXarch) */,
    };
    static const unsigned long raphnet_ps2_products[] = {
        MAKELONG(0x289b, 0x0044) /* PS1/PS2 controller to USB adapter (w/advXarch) */,
        MAKELONG(0x289b, 0x0045) /* PS1/PS2 controller to USB adapter (2-player mode) */,
        MAKELONG(0x289b, 0x0046) /* PS1/PS2 controller to USB adapter (3-player mode) */,
        MAKELONG(0x289b, 0x0047) /* PS1/PS2 controller to USB adapter (4-player mode) */,
    };
    static const unsigned long rb_ps3_products[] = {
        MAKELONG(0x12BA, 0x0200) /* Harmonix Guitar for PlayStation®3 */,
        MAKELONG(0x1BAD, 0x0004) /* Harmonix Guitar Controller for Nintendo Wii (RB1) */,
        MAKELONG(0x1BAD, 0x3010) /* Harmonix Guitar Controller for Nintendo Wii (RB2+) */,
    };
    static const unsigned long gh_ps3_products[] = {
        MAKELONG(0x12BA, 0x0100) /* Guitar Hero3 for PlayStation (R) 3 */,
        MAKELONG(0x1430, 0x474C) /* Guitar Hero for PC/MAC */,
    };
    static const unsigned long gh_ps3_drum_products[] = {
        MAKELONG(0x12BA, 0x0120) /* GuitarHero for Playstation (R) 3 */,
    };
    static const unsigned long rb_ps3_drum_products[] = {
        MAKELONG(0x12BA, 0x0210) /* Harmonix Drum Kit for PlayStation(R)3 */,
        MAKELONG(0x12BA, 0x0218) /* Harmonix Drum Kit for PlayStation(R)3 */,
        MAKELONG(0x1BAD, 0x0005) /* Harmonix Drum Controller for Nintendo Wii */,
        MAKELONG(0x1BAD, 0x3110) /* Harmonix Drum Controller for Nintendo Wii */,
        MAKELONG(0x1BAD, 0x3138) /* Harmonix Drum Controller for Nintendo Wii */,
    };
    static const unsigned long gh_xinput_products[] = {
        MAKELONG(0x1430, 0x4734) /* World Tour Kiosk */,
        MAKELONG(0x3651, 0x1000) /* CRKD SG Legacy Mode */,
        MAKELONG(0x0351, 0x1000) /* CRKD Xbox Black Tribal PC Mode */,
        MAKELONG(0x0351, 0x2000) /* CRKD Xbox Blueberry Burst PC Mode */,
        MAKELONG(0x1430, 0x4748) /* Xplorer */,
        MAKELONG(0x1430, 0x0705) /* GH5 Guitar */,
        MAKELONG(0x1430, 0x0706) /* WoR Guitar */,
    };
    static const unsigned long rb_xinput_products[] = {
        MAKELONG(0x1BAD, 0x0002) /* RB Stratocaster */,
        MAKELONG(0x0738, 0x9806) /* RB Precision Bass */
    };
    caps->ps2needschecking = false;
    caps->ps3thirdparty = true;
    caps->dpad_as_buttons = false;
    caps->y_axis_inverted = false;
    caps->pov = TRUE;
    caps->subtype = XINPUT_DEVSUBTYPE_GAMEPAD;
    caps->vid = LOWORD(vidpid);
    caps->pid = HIWORD(vidpid);
    if (vidpid == MAKELONG(0x1209, 0x2883)) {
        // a gamepad until the device (or its USB descriptors) says otherwise
        caps->device_type = gamepad;
        caps->console_type = santroller_2;
        // Only query features when we own the HID handle; XInput-proxied devices already report their subtype.
        // Wine's SDL backend can't pass feature requests on, so read the descriptors from sysfs there instead.
        bool identified = false;
        hid_device *query_dev = device && IsVendorHidRaw(0x1209) ? device : NULL;
        if (query_dev) {
            int written = 0;
            const uint8_t featuresGetCommand[SANTROLLER_DEVICE_FEATURES_SET_REPORT_SIZE] = { SANTROLLER_DEVICE_REPORT_ID_FEATURES, 0 };
            for (int attempt = 0; attempt < 8; ++attempt) {
                written = hid_write(query_dev, featuresGetCommand, sizeof(featuresGetCommand));
                if (written == sizeof(featuresGetCommand)) {
                    break;
                }
            }

            if (written >= 2) {
                uint8_t data[SANTROLLER_DEVICE_FEATURES_GET_REPORT_SIZE];
                for (int i = 0; i < 100; ++i) {
                    Sleep(1);
                    int read = hid_read_timeout(query_dev, data, sizeof(data), 1);
                    if (read < 0) {
                        break;
                    }
                    if (read == 0) {
                        continue;
                    }
                    if (read == SANTROLLER_DEVICE_FEATURES_GET_REPORT_SIZE && data[0] == SANTROLLER_DEVICE_REPORT_ID_FEATURES) {
                        santroller2_apply_identity(caps, data[1], data[2]);
                        identified = true;
                        break;
                    }
                }
            }
        }
        uint8_t sub_type, capabilities;
        if (!identified && device && sysfs_read_identity(0x1209, 0x2883, serial, sibling, false, &sub_type, &capabilities)) {
            santroller2_apply_identity(caps, sub_type, capabilities);
            identified = true;
        }
        if (!identified && device && fallback_serial && sysfs_serial_is_unique(0x1209, 0x2883, fallback_serial)) {
            TRACE("Trying heuristic Proton interface-index match with serial %ls\n", fallback_serial);
            if (sysfs_read_identity(0x1209, 0x2883, fallback_serial, 0, false, &sub_type, &capabilities)) {
                santroller2_apply_identity(caps, sub_type, capabilities);
                identified = true;
            }
        }
        // over Bluetooth there are no USB descriptors, but the PnP ID version is subtype << 8 | capabilities.
        // Over USB the version is bcdDevice (or bcdHID under Wine), which one of the above will have beaten
        if (!identified && device && (revision >> 8)) {
            TRACE("Santroller 2 identified from its version %04x\n", revision);
            santroller2_apply_identity(caps, revision >> 8, revision & 0xFF);
        }
    }
    if (vidpid == MAKELONG(0x1209, 0x2882))
    {
        uint8_t type = revision >> 8;
        switch (revision >> 8)
        {
        case STAGE_KIT:
            caps->subtype = XINPUT_DEVSUBTYPE_STAGE_KIT;
            caps->device_type = stage_kit;
            caps->console_type = santroller;
            TRACE("Santroller hid stage kit detected!\n");
            break;
        case GAMEPAD:
            caps->subtype = XINPUT_DEVSUBTYPE_GAMEPAD;
            caps->device_type = gamepad;
            caps->console_type = santroller;
            TRACE("Santroller hid gamepad detected!\n");
            break;
        case GUITAR_HERO_GUITAR:
            caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
            caps->device_type = gh_guitar;
            caps->console_type = santroller;
            TRACE("Santroller hid gh guitar detected!\n");
            break;
        case ROCK_BAND_GUITAR:
            caps->subtype = XINPUT_DEVSUBTYPE_GUITAR;
            caps->device_type = rb_guitar;
            caps->console_type = santroller;
            TRACE("Santroller hid rb guitar detected!\n");
            if (override_rb)
            {
                trace_log_printf("Overidding RB guitar subtype with GH guitar subtype\n");
                caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
            }
            break;
        case GUITAR_HERO_DRUMS:
            caps->subtype = XINPUT_DEVSUBTYPE_DRUM_KIT;
            caps->device_type = gh_drum;
            caps->console_type = santroller;
            TRACE("Santroller hid gh drum detected!\n");
            break;
        case ROCK_BAND_DRUMS:
            caps->subtype = XINPUT_DEVSUBTYPE_DRUM_KIT;
            caps->device_type = rb_drum;
            caps->console_type = santroller;
            TRACE("Santroller hid rb drum detected!\n");
            break;
        case LIVE_GUITAR:
            caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
            caps->device_type = live_guitar;
            caps->console_type = santroller;
            TRACE("Santroller hid live guitar detected!\n");
            break;
        case DJ_HERO_TURNTABLE:
            caps->subtype = XINPUT_DEVSUBTYPE_TURNTABLE;
            caps->device_type = turntable;
            caps->console_type = santroller;
            TRACE("Santroller hid turntable detected!\n");
            break;
        case ROCK_BAND_PRO_KEYS:
            caps->subtype = XINPUT_DEVSUBTYPE_PRO_KEYS;
            caps->device_type = pro_keys;
            caps->console_type = santroller;
            TRACE("Santroller hid pro keys detected!\n");
            break;
        case ROCK_BAND_PRO_GUITAR_MUSTANG:
            caps->subtype = XINPUT_DEVSUBTYPE_PRO_GUITAR;
            caps->device_type = pro_guitar_mustang;
            caps->console_type = santroller;
            TRACE("Santroller hid pro guitar mustang detected!\n");
            break;
        case ROCK_BAND_PRO_GUITAR_SQUIRE:
            caps->subtype = XINPUT_DEVSUBTYPE_PRO_GUITAR;
            caps->device_type = pro_guitar_squire;
            caps->console_type = santroller;
            TRACE("Santroller hid pro guitar squire detected!\n");
            break;
        }
    }
    // if (vidpid == MAKELONG(0x045e, 0x028e))
    // {
    //     TRACE("Setting subtype to guitar!\n");
    //     TRACE("CRKD guitar detected!\n");
    //     caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
    //     caps->crkd = true;
    // }
    if (vidpid == MAKELONG(0x2563, 0x0575))
    {
        TRACE("PS2 usb adapter detected!\n");
        caps->ps2needschecking = true;
        caps->ps3thirdparty = false;
        caps->device_type = gamepad;
        // adapter emulates ps3 controller
        caps->console_type = ps3;
    }
    if (vidpid == MAKELONG(0x12BA, 0x074B))
    {
        caps->device_type = live_guitar;
        caps->console_type = ps3;
        caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
    }
    if (vidpid == MAKELONG(0x12BA, 0x0140))
    {
        caps->device_type = turntable;
        caps->console_type = ps3;
        caps->subtype = XINPUT_DEVSUBTYPE_TURNTABLE;
    }
    TRACE("vidpid: %08x\n", vidpid);
    // only force wireless adapters to act as guitars on linux
    for (i = 0; i < sizeof(wireless_products) / sizeof(wireless_products[0]); i++)
    {
        if (vidpid == wireless_products[i])
        {
            caps->wireless = TRUE;
            caps->console_type = xbox360;
            if (override_wireless && IsWine() && !IsMacos())
            {
                caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
                caps->device_type = gh_guitar;
            }
            break;
        }
    }

    for (i = 0; i < sizeof(ps4_products) / sizeof(ps4_products[0]); i++)
    {
        if (vidpid == ps4_products[i])
        {
            TRACE("Setting subtype to guitar!\n");
            TRACE("PS4 guitar detected!\n");
            if (override_rb)
            {
                caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
            }
            else
            {
                caps->subtype = XINPUT_DEVSUBTYPE_GUITAR;
            }
            caps->device_type = rb_guitar;
            caps->console_type = ps4;
            break;
        }
    }

    for (i = 0; i < sizeof(ps5_products) / sizeof(ps5_products[0]); i++)
    {
        if (vidpid == ps5_products[i])
        {
            TRACE("Setting subtype to guitar!\n");
            TRACE("PS5 guitar detected!\n");
            if (override_rb)
            {
                caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
            }
            else
            {
                caps->subtype = XINPUT_DEVSUBTYPE_GUITAR;
            }
            caps->device_type = rb_guitar;
            caps->console_type = ps5;
            break;
        }
    }

    for (i = 0; i < sizeof(raphnet_wii_products) / sizeof(raphnet_wii_products[0]); i++)
    {
        if (vidpid == raphnet_wii_products[i])
        {
            TRACE("Raphnet wusbmote detected!\n");
            caps->device_type = gamepad;
            caps->console_type = raphnet_wii;
            caps->subtype = XINPUT_DEVSUBTYPE_GAMEPAD;
            caps->pov = TRUE;
            break;
        }
    }

    for (i = 0; i < sizeof(raphnet_ps2_products) / sizeof(raphnet_ps2_products[0]); i++)
    {
        if (vidpid == raphnet_ps2_products[i])
        {
            TRACE("Raphnet ps2 adapter detected!\n");
            caps->device_type = gamepad;
            caps->console_type = raphnet_ps2;
            caps->subtype = XINPUT_DEVSUBTYPE_GAMEPAD;
            caps->pov = TRUE;
            break;
        }
    }

    for (i = 0; i < sizeof(rb_ps3_products) / sizeof(rb_ps3_products[0]); i++)
    {
        if (vidpid == rb_ps3_products[i])
        {
            TRACE("Setting subtype to guitar!\n");
            TRACE("RB PS3 guitar detected!\n");
            if (override_rb)
            {
                caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
            }
            else
            {
                caps->subtype = XINPUT_DEVSUBTYPE_GUITAR;
            }
            caps->device_type = rb_guitar;
            caps->console_type = ps3;
            break;
        }
    }

    for (i = 0; i < sizeof(gh_ps3_products) / sizeof(gh_ps3_products[0]); i++)
    {
        if (vidpid == gh_ps3_products[i])
        {
            TRACE("Setting subtype to guitar!\n");
            TRACE("GH PS3 guitar detected!\n");
            caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
            caps->device_type = gh_guitar;
            caps->console_type = ps3;
            break;
        }
    }

    for (i = 0; i < sizeof(rb_ps3_drum_products) / sizeof(rb_ps3_drum_products[0]); i++)
    {
        if (vidpid == rb_ps3_drum_products[i])
        {
            TRACE("Setting subtype to guitar!\n");
            TRACE("RB PS3 drum detected!\n");
            caps->subtype = XINPUT_DEVSUBTYPE_DRUM_KIT;
            caps->device_type = rb_drum;
            caps->console_type = ps3;
            break;
        }
    }

    for (i = 0; i < sizeof(gh_ps3_drum_products) / sizeof(gh_ps3_drum_products[0]); i++)
    {
        if (vidpid == gh_ps3_drum_products[i])
        {
            TRACE("Setting subtype to guitar!\n");
            TRACE("GH PS3 drum detected!\n");
            caps->subtype = XINPUT_DEVSUBTYPE_DRUM_KIT;
            caps->device_type = gh_drum;
            caps->console_type = ps3;
            break;
        }
    }

    for (i = 0; i < sizeof(gh_xinput_products) / sizeof(gh_xinput_products[0]); i++)
    {
        if (vidpid == gh_xinput_products[i])
        {
            TRACE("Setting subtype to guitar!\n");
            TRACE("XInput GH guitar detected!\n");
            caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
            caps->device_type = gh_guitar;
            caps->console_type = xbox360;
            break;
        }
    }

    for (i = 0; i < sizeof(rb_xinput_products) / sizeof(rb_xinput_products[0]); i++)
    {
        if (vidpid == rb_xinput_products[i])
        {
            TRACE("Setting subtype to guitar!\n");
            TRACE("XInput RB guitar detected!\n");
            if (override_rb)
            {
                caps->subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
            }
            else
            {
                caps->subtype = XINPUT_DEVSUBTYPE_GUITAR;
            }
            caps->device_type = rb_guitar;
            caps->console_type = xbox360;
            break;
        }
    }

    if (device && !IsVendorHidRaw(LOWORD(vidpid)))
    {
        caps->console_type = linux_sdl;
        parse_wine_sdl_descriptor(device, &caps->axes, &caps->axis_bytes, &caps->buttons, &caps->hats, &caps->pov, &caps->input_report_id);
        TRACE("Configured device %08lx as linux_sdl (axes: %d x %dB, buttons: %d, hats: %d, report_id: %u)\n",
              vidpid, caps->axes, caps->axis_bytes, caps->buttons, caps->hats, caps->input_report_id);
    }
    else if (device && caps->console_type == xinput)
    {
        // nothing above claimed it, see if it is a PlayStation gamepad (or an instrument we don't know the VID/PID of)
        if (!detect_playstation_controller(caps, vidpid, device))
        {
            // read it as a plain HID gamepad, using its report descriptor
            caps->console_type = generic_hid;
            caps->device_type = gamepad;
            caps->subtype = XINPUT_DEVSUBTYPE_GAMEPAD;
            TRACE("Unrecognised HID device %08lx, treating it as a generic gamepad\n", vidpid);
        }
    }
}

#define WII_REMOTE_NAME L"Nintendo Wii Remote"

static bool is_wii_remote(uint16_t vid, uint16_t pid)
{
    return vid == 0x057e && (pid == 0x0306 || pid == 0x0330);
}

// On Linux hid-wiimote gives the remote, its sensors and whatever is plugged into it an input device each, all with the
// remote's VID / PID, and Wine's SDL backend makes a HID device of each one that SDL sees as a joystick. Only the names
// tell them apart. Returns whether this is an instrument we know how to read.
static bool wii_instrument_type(const wchar_t *product, device_type_t *type)
{
    if (!product)
        return false;
    if (!wcscmp(product, WII_REMOTE_NAME L" Guitar"))
    {
        *type = gh_guitar;
        return true;
    }
    if (!wcscmp(product, WII_REMOTE_NAME L" Drums"))
    {
        *type = gh_drum;
        return true;
    }
    return false;
}

// The remote itself, its IR camera, Motion Plus, Nunchuk and so on aren't any use as a controller here. Classic and Pro
// controllers are left alone, SDL knows them as gamepads.
static bool wii_part_ignored(const wchar_t *product)
{
    device_type_t type;
    if (!product || wcsncmp(product, WII_REMOTE_NAME, wcslen(WII_REMOTE_NAME)) || wii_instrument_type(product, &type))
        return false;
    return wcscmp(product, WII_REMOTE_NAME L" Classic Controller") && wcscmp(product, WII_REMOTE_NAME L" Pro Controller");
}

// How many Wii instruments Wine has, so the remotes they are plugged into can be left out of XInput
static int count_wii_instruments(void)
{
    int count = 0;
    hid_init();
    struct hid_device_info *devs = hid_enumerate(0x057e, 0);
    for (struct hid_device_info *cur_dev = devs; cur_dev; cur_dev = cur_dev->next)
    {
        device_type_t type;
        if (is_wii_remote(cur_dev->vendor_id, cur_dev->product_id) && wii_instrument_type(cur_dev->product_string, &type))
            count++;
    }
    hid_free_enumeration(devs);
    return count;
}

// SDL scales an evdev axis from its min..max to -32768..32767, undo that to get what the extension sent
static int wii_unscale_axis(int16_t value, int max)
{
    return ((value + 32768) * max + 32767) / 65535;
}

// The touchbar on Wii World Tour / GH5 guitars reports 0x0F when untouched, as a 5 bit number running from green to orange
static int16_t wii_slider_to_xinput(int raw)
{
    if (raw == 0x0F)
        return 0;
    if (raw <= 0x05)
        return (int16_t)0x9495; // G
    if (raw <= 0x08)
        return (int16_t)0xAFB0; // GR
    if (raw <= 0x0B)
        return (int16_t)0xCCCD; // R
    if (raw <= 0x0E)
        return (int16_t)0xE5E6; // RY
    if (raw <= 0x13)
        return 0x1A1A; // Y
    if (raw <= 0x16)
        return 0x2F2F; // YB
    if (raw <= 0x19)
        return 0x4949; // B
    if (raw <= 0x1C)
        return 0x6666; // BO
    return 0x7F7F;     // O
}

#define WII_STICK_THRESHOLD 16384

// What a Wii instrument reports, whichever way Wine hands it to us
struct wii_input
{
    int16_t stick_x, stick_y;
    int touchbar, whammy; // raw values the extension sent
    uint32_t buttons;     // SDL's button order
    uint8_t hats[4];      // HID hat values, 0 for centred
    int hat_count;
};

// Wine's report for an SDL joystick is the report ID, an axis_bytes-wide int per axis (int16 on upstream Wine, int32 on Proton),
// the hats at 4 bits each, then the buttons
static bool wii_parse_sdl_joystick(const struct CapsFlags *caps, const uint8_t *data, int size, struct wii_input *input)
{
    int axis_bytes = caps->axis_bytes ? caps->axis_bytes : 2;
    int header = caps->input_report_id ? 1 : 0;
    if (header && (size < 1 || data[0] != caps->input_report_id))
        return false;
    int hat_offset = header + caps->axes * axis_bytes;
    int button_offset = hat_offset + (caps->hats + 1) / 2;
    if (caps->axes < 2 || size < button_offset + (caps->buttons + 7) / 8)
        return false;
    input->stick_x = read_sdl_axis(data, header + 0 * axis_bytes, axis_bytes);
    input->stick_y = read_sdl_axis(data, header + 1 * axis_bytes, axis_bytes);
    input->touchbar = caps->axes > 2 ? wii_unscale_axis(read_sdl_axis(data, header + 2 * axis_bytes, axis_bytes), 0x1F) : 0x0F;
    input->whammy = caps->axes > 3 ? wii_unscale_axis(read_sdl_axis(data, header + 3 * axis_bytes, axis_bytes), 0x0F) : 0;
    for (int i = 0; i < caps->buttons && i < 32; i++)
        if (data[button_offset + i / 8] & (1 << (i % 8)))
            input->buttons |= 1u << i;
    input->hat_count = caps->hats > 4 ? 4 : caps->hats;
    for (int i = 0; i < input->hat_count; i++)
        input->hats[i] = (data[hat_offset + i / 2] >> ((i % 2) * 4)) & 0x0F;
    return true;
}

// Wine keys its devices on VID / PID and an index, so if one of the remote's parts was ever a gamepad in that slot it keeps
// Wine's XInput driver, which turns it into lx, ly, rx, ry (0 - 65535, Y flipped), Z - Rz as a trigger word, the first 10
// buttons and only the first hat
static bool wii_parse_wine_gamepad(const uint8_t *data, int size, struct wii_input *input)
{
    if (size == 15)
    {
        data++;
        size--;
    }
    if (size < 12)
        return false;
    const uint16_t *words = (const uint16_t *)data;
    input->stick_x = (int16_t)(words[0] - 32768);
    input->stick_y = (int16_t)(32767 - words[1]);
    // Z (the touchbar) went in at 0 - 255
    int z = ((int)words[4] - 0x8000) / 128;
    input->touchbar = (z * 0x1F + 127) / 255;
    input->whammy = (words[2] * 0x0F + 32767) / 65535;
    input->buttons = words[5] & 0x3FF;
    input->hats[0] = (words[5] >> 10) & 0x0F;
    input->hat_count = 1;
    return true;
}

// SDL numbers buttons from BTN_JOYSTICK up first, so hid-wiimote's minus (BTN_SELECT) and plus (BTN_START) come first
static bool wii_linux_update(struct ControllerMap *controller, const uint8_t *data, int size, XINPUT_GAMEPAD *gamepad)
{
    struct wii_input input = {0};
    if (!(controller->caps.wine_gamepad ? wii_parse_wine_gamepad(data, size, &input)
                                        : wii_parse_sdl_joystick(&controller->caps, data, size, &input)))
        return false;

    if (input.buttons & (1 << 0))
        gamepad->wButtons |= XINPUT_GAMEPAD_BACK;
    if (input.buttons & (1 << 1))
        gamepad->wButtons |= XINPUT_GAMEPAD_START;
    // the stick on the guitar / drums is for menus, up on it is a positive Y
    if (input.stick_x < -WII_STICK_THRESHOLD)
        gamepad->wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
    if (input.stick_x > WII_STICK_THRESHOLD)
        gamepad->wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;

    switch (controller->caps.device_type)
    {
    case gh_guitar:
    {
        // axes: stick X, stick Y, touchbar, whammy. buttons: minus, plus, strum up, strum down, G, R, Y, B, O
        static const WORD frets[] = {XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_Y, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_LEFT_SHOULDER};
        if (input.buttons & (1 << 2))
            gamepad->wButtons |= XINPUT_GAMEPAD_DPAD_UP;
        if (input.buttons & (1 << 3))
            gamepad->wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
        for (int i = 0; i < 5; i++)
            if (input.buttons & (1 << (4 + i)))
                gamepad->wButtons |= frets[i];
        gamepad->sThumbLX = wii_slider_to_xinput(input.touchbar);
        // hid-wiimote says 0 - 15, but the whammy only gets about 10 above where it rests
        int whammy = input.whammy * 65534 / 10 - 32767;
        gamepad->sThumbRX = whammy > 32767 ? 32767 : whammy;
        gamepad->sThumbRY = (SHORT)controller->wii_tilt;
        break;
    }
    case gh_drum:
    {
        // hats (pressure, any positive value is a hit): red / blue, green, yellow / orange, bass / hi-hat
        if (input.stick_y > WII_STICK_THRESHOLD)
            gamepad->wButtons |= XINPUT_GAMEPAD_DPAD_UP;
        if (input.stick_y < -WII_STICK_THRESHOLD)
            gamepad->wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
        static const WORD pads[4][2] = {
            {XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X},
            {XINPUT_GAMEPAD_A, 0},
            {XINPUT_GAMEPAD_Y, XINPUT_GAMEPAD_RIGHT_SHOULDER},
            {XINPUT_GAMEPAD_LEFT_SHOULDER, 0},
        };
        for (int i = 0; i < input.hat_count; i++)
        {
            if (input.hats[i] >= 2 && input.hats[i] <= 4) // right
                gamepad->wButtons |= pads[i][0];
            if (input.hats[i] >= 4 && input.hats[i] <= 6) // down
                gamepad->wButtons |= pads[i][1];
        }
        break;
    }
    default:
        break;
    }
    return true;
}

// The remote's accelerometer is an input device of its own that SDL leaves out, but hid-wiimote lets the logged in user
// read it, and Wine maps / to Z:. Its parent is the remote's HID device, which the instrument shares.
#define SYSFS_INPUT "Z:\\sys\\class\\input"
#define WII_ACCEL_SCALE 100 // about 1g

struct wii_accel_reader
{
    HANDLE file;
    struct ControllerMap *controller;
};

// reads a text attribute of an input device, relative to Z:\sys\class\input\eventN
static bool sysfs_input_text(const char *event, const char *attribute, char *name, DWORD size)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), SYSFS_INPUT "\\%s\\%s", event, attribute);
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD read = 0;
    BOOL ok = ReadFile(file, name, size - 1, &read, NULL);
    CloseHandle(file);
    if (!ok)
        return false;
    while (read && (name[read - 1] == '\n' || name[read - 1] == '\r'))
        read--;
    name[read] = '\0';
    return true;
}

static void trace_input_identity(uint16_t vid, uint16_t pid)
{
    WIN32_FIND_DATAA entry;
    HANDLE find = FindFirstFileA(SYSFS_INPUT "\\event*", &entry);
    if (find == INVALID_HANDLE_VALUE)
    {
        TRACE("Unable to enumerate " SYSFS_INPUT " (%lu)\n", GetLastError());
        return;
    }

    int matches = 0;
    do
    {
        char value[1024];
        if (!sysfs_input_text(entry.cFileName, "device\\id\\vendor", value, sizeof(value)) ||
            strtoul(value, NULL, 16) != vid ||
            !sysfs_input_text(entry.cFileName, "device\\id\\product", value, sizeof(value)) ||
            strtoul(value, NULL, 16) != pid)
            continue;

        matches++;
        TRACE("Linux input candidate %s for %04x:%04x (not necessarily this Wine device)\n",
              entry.cFileName, vid, pid);
        const char *attributes[] = {"device\\name", "device\\uniq", "device\\phys", "device\\device\\uevent"};
        for (size_t i = 0; i < sizeof(attributes) / sizeof(attributes[0]); i++)
        {
            if (sysfs_input_text(entry.cFileName, attributes[i], value, sizeof(value)))
                TRACE("  %s: %s\n", attributes[i], value);
            else
                TRACE("  %s: unavailable\n", attributes[i]);
        }
    } while (FindNextFileA(find, &entry));
    FindClose(find);
    if (!matches)
        TRACE("No Linux input devices matched %04x:%04x\n", vid, pid);
}

static void trace_wine_device_ancestry(const char *path)
{
    HDEVINFO devices = SetupDiCreateDeviceInfoList(NULL, NULL);
    if (devices == INVALID_HANDLE_VALUE)
    {
        TRACE("Unable to create device info list (%lu)\n", GetLastError());
        return;
    }

    SP_DEVICE_INTERFACE_DATA iface = {0};
    iface.cbSize = sizeof(iface);
    if (!SetupDiOpenDeviceInterfaceA(devices, path, 0, &iface))
    {
        TRACE("Unable to open device interface %s (%lu)\n", path, GetLastError());
        SetupDiDestroyDeviceInfoList(devices);
        return;
    }

    DWORD size = 0;
    if (!SetupDiGetDeviceInterfaceDetailA(devices, &iface, NULL, 0, &size, NULL) &&
        GetLastError() != ERROR_INSUFFICIENT_BUFFER)
    {
        TRACE("Unable to get device interface detail size (%lu)\n", GetLastError());
        SetupDiDestroyDeviceInfoList(devices);
        return;
    }
    SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = malloc(size);
    if (!detail)
    {
        TRACE("Unable to allocate %lu bytes for device interface detail\n", size);
        SetupDiDestroyDeviceInfoList(devices);
        return;
    }
    detail->cbSize = sizeof(*detail);
    SP_DEVINFO_DATA info = {0};
    info.cbSize = sizeof(info);
    if (!SetupDiGetDeviceInterfaceDetailA(devices, &iface, detail, size, NULL, &info))
        TRACE("Unable to get device interface devnode (%lu)\n", GetLastError());
    else
    {
        DEVINST node = info.DevInst, parent;
        CONFIGRET result;
        char id[MAX_DEVICE_ID_LEN];
        for (;;)
        {
            result = CM_Get_Device_IDA(node, id, sizeof(id), 0);
            if (result != CR_SUCCESS)
            {
                TRACE("Unable to read devnode ID (CONFIGRET %lu)\n", (unsigned long)result);
                break;
            }
            TRACE("Wine devnode: %s\n", id);
            result = CM_Get_Parent(&parent, node, 0);
            if (result != CR_SUCCESS)
            {
                TRACE("End of devnode ancestry (CONFIGRET %lu)\n", (unsigned long)result);
                break;
            }
            node = parent;
        }
    }
    free(detail);
    SetupDiDestroyDeviceInfoList(devices);
}

// Inside a Wii guitar the remote sits sideways with its IR nose pointing toward the neck:
// neck horizontal (at any roll angle, right-handed or left-handed, front or back mounted) reads y ~ 0 and hypot(x, z) ~ 1g;
// tilting the neck up sends y toward -1g and hypot(x, z) toward 0. 0 - 70 degrees maps to 0 - 32767.
static int wii_accel_tilt(int x, int y, int z)
{
    if (x == 0 && y == 0 && z == 0)
        return 0;
    const float max_angle = (float)(70.0 * M_PI / 180.0);
    float angle = atan2f((float)-y, hypotf((float)x, (float)z));
    if (angle <= 0.0f)
        return 0;
    if (angle >= max_angle)
        return 32767;
    return (int)(angle / max_angle * 32767.0f);
}

static bool wii_accel_events_match_size(const uint8_t *events, DWORD read, DWORD event_size)
{
    if (read == 0 || (read % event_size) != 0)
        return false;
    DWORD header = event_size - 8;
    for (DWORD i = 0; i < read; i += event_size)
    {
        if (event_size == 24)
        {
            uint32_t sec_hi, usec_lo, usec_hi;
            memcpy(&sec_hi, events + i + 4, 4);
            memcpy(&usec_lo, events + i + 8, 4);
            memcpy(&usec_hi, events + i + 12, 4);
            if (sec_hi != 0 || usec_hi != 0 || usec_lo >= 1000000)
                return false;
        }
        else
        {
            uint32_t usec;
            memcpy(&usec, events + i + 4, 4);
            if (usec >= 1000000)
                return false;
        }
        uint16_t type, code;
        int32_t value;
        memcpy(&type, events + i + header, 2);
        memcpy(&code, events + i + header + 2, 2);
        memcpy(&value, events + i + header + 4, 4);
        if (type == 0 /* EV_SYN */)
        {
            if (code > 3)
                return false;
        }
        else if (type == 3 /* EV_ABS */)
        {
            if (code != 3 && code != 4 && code != 5)
                return false;
            if (value < -1024 || value > 1024)
                return false;
        }
        else
        {
            return false;
        }
    }
    return true;
}

// Linux evdev hands 16-byte compat input_event records to 32-bit Wine/Proton processes and 24-byte ones to 64-bit / WoW64.
static DWORD wii_accel_parse_events(const uint8_t *events, DWORD read, DWORD *event_size, int *x, int *y, int *z)
{
    DWORD stride = *event_size;
    if (!stride)
    {
        bool match24 = wii_accel_events_match_size(events, read, 24);
        bool match16 = wii_accel_events_match_size(events, read, 16);
        if (match24 && !match16)
            stride = 24;
        else if (match16 && !match24)
            stride = 16;
        else if (match24 && match16)
            stride = sizeof(void *) == 8 ? 24 : 16;
        else
            return 0;
        *event_size = stride;
    }
    DWORD header = stride - 8;
    for (DWORD i = 0; i + stride <= read; i += stride)
    {
        uint16_t type, code;
        int32_t value;
        memcpy(&type, events + i + header, 2);
        memcpy(&code, events + i + header + 2, 2);
        memcpy(&value, events + i + header + 4, 4);
        if (type != 3 /* EV_ABS */)
            continue;
        if (code == 3 /* ABS_RX */)
            *x = value;
        else if (code == 4 /* ABS_RY */)
            *y = value;
        else if (code == 5 /* ABS_RZ */)
            *z = value;
    }
    return stride;
}

static unsigned __stdcall wii_accel_thread(void *argument)
{
    struct wii_accel_reader *reader = argument;
    int x = 0, y = 0, z = 0;
    DWORD event_size = 0;
    bool logged = false;
    for (;;)
    {
        // 768 bytes is a multiple of both 16-byte (32-bit compat) and 24-byte (64-bit) struct input_event
        uint8_t events[24 * 32];
        DWORD read = 0;
        if (!ReadFile(reader->file, events, sizeof(events), &read, NULL) || !read)
            break;
        if (!wii_accel_parse_events(events, read, &event_size, &x, &y, &z))
            continue;
        int tilt = wii_accel_tilt(x, y, z);
        if (!logged)
        {
            TRACE("Wii accelerometer active (%lu-byte events, initial xyz=%d,%d,%d -> tilt=%d)\n",
                  (unsigned long)event_size, x, y, z, tilt);
            logged = true;
        }
        InterlockedExchange(&reader->controller->wii_tilt, tilt);
    }
    TRACE("Wii accelerometer stopped (%lu)\n", GetLastError());
    CloseHandle(reader->file);
    free(reader);
    return 0;
}

// Pairs each Wii guitar with the accelerometer of a remote that has a guitar in it, in the order Linux lists them
static void wii_start_tilt(void)
{
    WIN32_FIND_DATAA entry;
    HANDLE find = FindFirstFileA(SYSFS_INPUT "\\event*", &entry);
    if (find == INVALID_HANDLE_VALUE)
        return;
    char accels[XUSER_MAX_COUNT][MAX_PATH], guitar_parents[XUSER_MAX_COUNT][MAX_PATH];
    int accel_count = 0, guitar_count = 0;
    do
    {
        char name[128];
        if (!sysfs_input_text(entry.cFileName, "device\\name", name, sizeof(name)))
            continue;
        bool accel = !strcmp(name, "Nintendo Wii Remote Accelerometer");
        bool guitar = !strcmp(name, "Nintendo Wii Remote Guitar");
        if (!accel && !guitar)
            continue;
        // the remote's HID device, whose uevent has its Bluetooth address in HID_UNIQ
        char parent[MAX_PATH];
        if (!sysfs_input_text(entry.cFileName, "device\\device\\uevent", parent, sizeof(parent)))
            continue;
        if (accel && accel_count < XUSER_MAX_COUNT)
        {
            snprintf(accels[accel_count], MAX_PATH, "%s|%s", parent, entry.cFileName);
            accel_count++;
        }
        if (guitar && guitar_count < XUSER_MAX_COUNT)
            strcpy(guitar_parents[guitar_count++], parent);
    } while (FindNextFileA(find, &entry));
    FindClose(find);

    int guitar = 0;
    for (int i = 0; i < dinput.mapped; i++)
    {
        if (controllers[i].caps.console_type != wii_linux || controllers[i].caps.device_type != gh_guitar)
            continue;
        // the n-th guitar we found gets the accelerometer of the n-th remote with a guitar in it
        for (; guitar < guitar_count; guitar++)
        {
            for (int j = 0; j < accel_count; j++)
            {
                char *split = strchr(accels[j], '|');
                if (strncmp(accels[j], guitar_parents[guitar], split - accels[j]) || guitar_parents[guitar][split - accels[j]])
                    continue;
                char path[MAX_PATH];
                snprintf(path, sizeof(path), "Z:\\dev\\input\\%s", split + 1);
                HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
                if (file == INVALID_HANDLE_VALUE)
                {
                    TRACE("Unable to open %s for tilt (%lu)\n", path, GetLastError());
                    break;
                }
                struct wii_accel_reader *reader = malloc(sizeof(*reader));
                reader->file = file;
                reader->controller = &controllers[i];
                CloseHandle((HANDLE)_beginthreadex(NULL, 0, wii_accel_thread, reader, 0, NULL));
                TRACE("Reading tilt for Wii guitar %d from %s\n", i, path);
                break;
            }
            guitar++;
            break;
        }
    }
}

// Wine numbers devices from its SDL backend in the order SDL found them, which follows the USB interfaces. The first one
// with a given serial gets the serial as its instance ID, later ones get "1&hash&0&index". -1 for the first, INT_MAX
// when it can't be worked out.
static int wine_bus_index(const char *path)
{
    const char *start = strstr(path, "HID#");
    if (!start)
        return INT_MAX;
    CHAR id[MAX_DEVICE_ID_LEN];
    int length = 0;
    for (; *start && *start != '{' && length < MAX_DEVICE_ID_LEN - 1; start++)
        id[length++] = *start == '#' ? '\\' : *start;
    if (length && id[length - 1] == '\\')
        length--;
    id[length] = '\0';
    DEVINST instance, parent;
    if (CM_Locate_DevNodeA(&instance, id, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        return INT_MAX;
    while (CM_Get_Parent(&parent, instance, 0) == CR_SUCCESS)
    {
        if (CM_Get_Device_IDA(parent, id, sizeof(id), 0) != CR_SUCCESS)
            return INT_MAX;
        if (!strncmp(id, "WINEBUS\\", 8))
        {
            const char *last = strrchr(id, '\\');
            if (strncmp(last + 1, "1&", 2) != 0)
                return -1;
            const char *index = strrchr(last, '&');
            return (int)strtol(index + 1, NULL, 16);
        }
        instance = parent;
    }
    return INT_MAX;
}

// the whole enumeration, so print_device can rank a device against the others like it
static struct hid_device_info *enumeration_head;

struct proton_interface_identity
{
    unsigned int interface_number, version, uid, index;
    bool synthetic_serial;
};

static bool proton_interface_identity(const struct hid_device_info *device, struct proton_interface_identity *identity)
{
    if (!device->path || !device->serial_number || !device->serial_number[0])
        return false;
    const char *path = strstr(device->path, "HID#VID_");
    if (!path)
        return false;
    unsigned int vid, pid, gamepad;
    char serial[128], expected[32];
    int end = 0;
    if (sscanf(path, "HID#VID_%4x&PID_%4x&MI_%2x#%u&%127[^&]&%x&%u&%u#{%n",
               &vid, &pid, &identity->interface_number, &identity->version, serial, &identity->uid,
               &identity->index, &gamepad, &end) != 8 || !end ||
        vid != device->vendor_id || pid != device->product_id || identity->interface_number > 0xff ||
        identity->index > 0xffff)
        return false;
    wchar_t wide_serial[128];
    if (!MultiByteToWideChar(CP_ACP, 0, serial, -1, wide_serial, 128) ||
        _wcsicmp(wide_serial, device->serial_number) != 0)
        return false;
    snprintf(expected, sizeof(expected), "%04x%08x%04x%04x",
             identity->index, identity->interface_number, pid, vid);
    identity->synthetic_serial = strcasecmp(serial, expected) == 0;
    return true;
}

static const wchar_t *proton_santroller_fallback_serial(const struct hid_device_info *device)
{
    struct proton_interface_identity gamepad;
    if (!proton_interface_identity(device, &gamepad) || gamepad.interface_number != 0 || !gamepad.synthetic_serial)
        return NULL;

    const wchar_t *serial = NULL;
    int configs = 0, gamepads = 0;
    for (const struct hid_device_info *other = enumeration_head; other; other = other->next)
    {
        if (other->vendor_id != device->vendor_id || other->product_id != device->product_id)
            continue;
        struct proton_interface_identity candidate;
        if (!proton_interface_identity(other, &candidate) ||
            candidate.version != gamepad.version || candidate.uid != gamepad.uid || candidate.index != gamepad.index)
            continue;
        if (candidate.interface_number == 0 && other->usage_page == HID_USAGE_PAGE_GENERIC &&
            (other->usage == HID_USAGE_GENERIC_JOYSTICK || other->usage == HID_USAGE_GENERIC_GAMEPAD))
            gamepads++;
        if (candidate.interface_number != 1 || candidate.synthetic_serial || other->usage_page < 0xff00)
            continue;
        if ((device->manufacturer_string && device->manufacturer_string[0] &&
             other->manufacturer_string && other->manufacturer_string[0] &&
             _wcsicmp(device->manufacturer_string, other->manufacturer_string)) ||
            (device->product_string && device->product_string[0] &&
             other->product_string && other->product_string[0] &&
             _wcsicmp(device->product_string, other->product_string)))
        {
            TRACE("Rejecting Proton interface index %u: gamepad and config names differ\n", gamepad.index);
            continue;
        }
        serial = other->serial_number;
        configs++;
    }
    if (configs != 1 || gamepads != 1)
    {
        TRACE("Cannot pair Proton interface index %u: %d gamepads and %d matching config interfaces\n",
              gamepad.index, gamepads, configs);
        return NULL;
    }
    return serial;
}

// Finds the Raphnet adapter's vendor-defined raw HID config interface in enumeration_head,
// since Windows SetupAPI does not guarantee it immediately follows the gamepad interface.
static const char *raphnet_find_config_path(const struct hid_device_info *cur_dev)
{
    const char *fallback = NULL;
    for (const struct hid_device_info *other = enumeration_head; other; other = other->next)
    {
        if (other == cur_dev || !other->path)
            continue;
        if (other->vendor_id != cur_dev->vendor_id || other->product_id != cur_dev->product_id)
            continue;
        if (cur_dev->serial_number && cur_dev->serial_number[0] &&
            other->serial_number && other->serial_number[0] &&
            wcscmp(cur_dev->serial_number, other->serial_number) != 0)
            continue;
        bool is_gamepad = other->usage_page == HID_USAGE_PAGE_GENERIC &&
                          (other->usage == HID_USAGE_GENERIC_JOYSTICK || other->usage == HID_USAGE_GENERIC_GAMEPAD);
        if (is_gamepad)
            continue;
        if (other->usage_page >= 0xFF00)
            return other->path;
        if (!fallback)
            fallback = other->path;
    }
    return fallback;
}

static size_t raphnet_feature_report_length(const char *path)
{
    HANDLE handle = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (handle == INVALID_HANDLE_VALUE)
        return 64;
    PHIDP_PREPARSED_DATA preparsed = NULL;
    size_t length = 64;
    if (HidD_GetPreparsedData(handle, &preparsed))
    {
        HIDP_CAPS caps;
        if (HidP_GetCaps(preparsed, &caps) == HIDP_STATUS_SUCCESS &&
            caps.FeatureReportByteLength >= 4 && caps.FeatureReportByteLength <= 65)
        {
            length = caps.FeatureReportByteLength;
        }
        HidD_FreePreparsedData(preparsed);
    }
    CloseHandle(handle);
    return length;
}

void print_device(struct hid_device_info *cur_dev)
{
    trace_log_printf("Device Found\n  type: %04hx %04hx\n  path: %s\n  serial_number: %ls\n", cur_dev->vendor_id, cur_dev->product_id, cur_dev->path, cur_dev->serial_number);
    trace_log_printf("  Manufacturer: %ls\n", cur_dev->manufacturer_string);
    trace_log_printf("  Product:      %ls\n", cur_dev->product_string);
    trace_log_printf("  Release:      %hx\n", cur_dev->release_number);
    trace_log_printf("  Interface:    %d\n", cur_dev->interface_number);
    trace_log_printf("  Usage (page): 0x%hx (0x%hx)\n", cur_dev->usage, cur_dev->usage_page);
    trace_log_printf("  Bus type: %u (%s)\n\n", (unsigned)cur_dev->bus_type, hid_bus_name(cur_dev->bus_type));
    if (dinput.mapped == sizeof(controllers) / sizeof(*controllers))
        return;
    hid_device *device = hid_open_path(cur_dev->path);
    if (!device)
    {
        TRACE("Unable to open HID device %s, skipping\n", cur_dev->path);
        return;
    }
    controllers[dinput.mapped].xinput_index = -1;
    controllers[dinput.mapped].connected = TRUE;
    controllers[dinput.mapped].caps.wine_gamepad = FALSE;
    controllers[dinput.mapped].device = device;
    hid_set_nonblocking(device, 1);
    wcsncpy(controllers[dinput.mapped].serial, cur_dev->serial_number ? cur_dev->serial_number : L"", 127);
    controllers[dinput.mapped].serial[127] = L'\0';
    int sibling = 0;
    for (int i = 0; i < dinput.mapped; i++)
    {
        if (controllers[i].xinput_index == -1 && controllers[i].caps.vid == cur_dev->vendor_id && controllers[i].caps.pid == cur_dev->product_id &&
            wcscmp(controllers[i].serial, controllers[dinput.mapped].serial) == 0)
            sibling++;
    }
    if (IsWine() && cur_dev->vendor_id == 0x1209 && cur_dev->product_id == 0x2883)
    {
        trace_input_identity(cur_dev->vendor_id, cur_dev->product_id);
        // the enumeration order has nothing to do with the interfaces, rank by Wine's own numbering instead
        int own = wine_bus_index(cur_dev->path);
        if (own != INT_MAX)
        {
            sibling = 0;
            for (struct hid_device_info *other = enumeration_head; other; other = other->next)
            {
                if (other != cur_dev && other->vendor_id == cur_dev->vendor_id && other->product_id == cur_dev->product_id &&
                    wcscmp(other->serial_number ? other->serial_number : L"", controllers[dinput.mapped].serial) == 0 &&
                    wine_bus_index(other->path) < own)
                    sibling++;
            }
        }
        TRACE("Santroller 2 is Wine device %d, interface %d\n", own, sibling);
    }
    const wchar_t *fallback_serial = NULL;
    if (IsWine() && cur_dev->vendor_id == 0x1209 && cur_dev->product_id == 0x2883)
        fallback_serial = proton_santroller_fallback_serial(cur_dev);
    dinput_fill_caps(&controllers[dinput.mapped].caps, MAKELONG(cur_dev->vendor_id, cur_dev->product_id), cur_dev->release_number, device,
                     controllers[dinput.mapped].serial, sibling, fallback_serial);
    if (controllers[dinput.mapped].caps.console_type == linux_sdl && strstr(cur_dev->path, "IG_") &&
        cur_dev->vendor_id == 0x1209 && cur_dev->product_id == 0x2883)
    {
        // Wine gave it its XInput gamepad layout (it's an SDL game controller), read it like Wine's XInput would
        controllers[dinput.mapped].caps.console_type = generic_hid;
        controllers[dinput.mapped].caps.wine_gamepad = TRUE;
    }
    device_type_t wii_type;
    if (controllers[dinput.mapped].caps.console_type == linux_sdl && is_wii_remote(cur_dev->vendor_id, cur_dev->product_id) &&
        wii_instrument_type(cur_dev->product_string, &wii_type))
    {
        controllers[dinput.mapped].caps.console_type = wii_linux;
        controllers[dinput.mapped].caps.device_type = wii_type;
        controllers[dinput.mapped].caps.subtype = wii_type == gh_drum ? XINPUT_DEVSUBTYPE_DRUM_KIT : XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
        // there's no hat, but strum is the dpad on a real guitar
        controllers[dinput.mapped].caps.pov = TRUE;
        controllers[dinput.mapped].caps.wine_gamepad = strstr(cur_dev->path, "IG_") != NULL;
        TRACE("%ls detected!\n", cur_dev->product_string);
    }
    if (controllers[dinput.mapped].caps.console_type == generic_hid && !generic_hid_open(&controllers[dinput.mapped], cur_dev->path))
    {
        TRACE("Unable to read %04hx:%04hx as a generic gamepad, it will not report any input\n", cur_dev->vendor_id, cur_dev->product_id);
        controllers[dinput.mapped].caps.console_type = xinput;
    }
    if (controllers[dinput.mapped].caps.ps2needschecking)
    {
        // work out what is plugged into a PS2 adapter now, so the game sees the right subtype from the start
        uint8_t report[GENERIC_HID_MAX_REPORT];
        int size = hid_read_timeout(device, report, sizeof(report), 500);
        ps2_adapter_check(&controllers[dinput.mapped], report, size);
        if (controllers[dinput.mapped].caps.ps2needschecking)
            TRACE("No report from the PS2 adapter yet, checking it on the first one\n");
    }

    if (controllers[dinput.mapped].caps.console_type == raphnet_wii || controllers[dinput.mapped].caps.console_type == raphnet_ps2)
    {
        const char *config_path = raphnet_find_config_path(cur_dev);
        hid_device *config = config_path ? hid_open_path(config_path) : NULL;
        if (!config)
        {
            TRACE("Raphnet config interface not found or could not be opened (%s)\n", config_path ? config_path : "none");
        }
        else
        {
            // advXarch adapters use a 63-byte feature report (+1 report ID byte = 64 bytes)
            size_t report_len = raphnet_feature_report_length(config_path);
            uint8_t data[65] = {0};
            uint8_t data2[65] = {0};
            data2[0] = 0x00;
            data2[1] = 0x06; // RQ_RNT_GET_CONTROLLER_TYPE
            data2[2] = (uint8_t)sibling;
            bool detected = false;
            for (int attempt = 0; attempt < 10 && !detected; attempt++)
            {
                int sent = hid_send_feature_report(config, data2, report_len);
                if (sent < 0)
                {
                    TRACE("Raphnet send feature report failed (%zu bytes): %ls\n", report_len, hid_error(config));
                    Sleep(50);
                    continue;
                }
                for (int poll = 0; poll < 5; poll++)
                {
                    memset(data, 0, sizeof(data));
                    data[0] = 0x00;
                    int got = hid_get_feature_report(config, data, report_len);
                    if (got < 0)
                    {
                        TRACE("Raphnet get feature report failed (%zu bytes): %ls\n", report_len, hid_error(config));
                        break;
                    }
                    if (got >= 4 && data[1])
                    {
                        trace_log_printf("raphnet type: %d\r\n", data[3]);

                        switch (data[3])
                        {
                        case RNT_TYPE_PSX_DIGITAL:
                        case RNT_TYPE_PSX_ANALOG:
                        case RNT_TYPE_PSX_NEGCON:
                        case RNT_TYPE_PSX_MOUSE:
                        case RNT_TYPE_CLASSIC:
                        case RNT_TYPE_UDRAW_TABLET:
                        case RNT_TYPE_NUNCHUK:
                        case RNT_TYPE_CLASSIC_PRO:
                            controllers[dinput.mapped].caps.device_type = gamepad;
                            controllers[dinput.mapped].caps.subtype = XINPUT_DEVSUBTYPE_GAMEPAD;
                            trace_log_printf("Raphnet controller type: gamepad\r\n");
                            // TODO: check if its a ps2 guitar
                            break;
                        case RNT_TYPE_WII_GUITAR:
                            controllers[dinput.mapped].caps.device_type = gh_guitar;
                            controllers[dinput.mapped].caps.subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
                            trace_log_printf("Raphnet controller type: guitar\r\n");
                            break;
                        case RNT_TYPE_WII_DRUM:
                            controllers[dinput.mapped].caps.device_type = gh_drum;
                            controllers[dinput.mapped].caps.subtype = XINPUT_DEVSUBTYPE_DRUM_KIT;
                            trace_log_printf("Raphnet controller type: drum\r\n");
                            break;
                        }
                        detected = true;
                        break;
                    }
                    Sleep(20);
                }
            }
            hid_close(config);
        }
    }
    dinput.mapped++;
}

void print_devices(struct hid_device_info *cur_dev)
{
    for (; cur_dev; cur_dev = cur_dev->next)
    {
        print_device(cur_dev);
    }
}

// Santroller 2 interfaces are gamepads to Wine, so its XInput would have them, but it can't tell them apart.
// Read them ourselves instead.
static bool wine_read_directly(uint16_t vid, uint16_t pid)
{
    return IsWine() && vid == 0x1209 && pid == 0x2883;
}

void print_devices_with_descriptor(struct hid_device_info *cur_dev)
{
    enumeration_head = cur_dev;
    if (IsWine())
    {
        for (struct hid_device_info *device = cur_dev; device; device = device->next)
        {
            if (device->vendor_id != 0x1209 || device->product_id != 0x2883)
                continue;
            TRACE("Santroller HID interface: path=%s serial=%ls interface=%d usage=0x%hx page=0x%hx bus=%u\n",
                  device->path, device->serial_number ? device->serial_number : L"",
                  device->interface_number, device->usage, device->usage_page, (unsigned)device->bus_type);
            trace_wine_device_ancestry(device->path);
        }
    }
    for (; cur_dev; cur_dev = cur_dev->next)
    {
        bool wii = is_wii_remote(cur_dev->vendor_id, cur_dev->product_id);
        device_type_t wii_type;
        if (wii && wii_part_ignored(cur_dev->product_string))
        {
            trace_log_printf("found %ls, skipping\n", cur_dev->product_string);
            continue;
        }
        if (strstr(cur_dev->path, "IG_") && !wine_read_directly(cur_dev->vendor_id, cur_dev->product_id) &&
            !(wii && wii_instrument_type(cur_dev->product_string, &wii_type)))
        {
            trace_log_printf("found xinput, skipping\n");
            continue;
        }
        bool already_proxied = false;
        // the remote shows up in XInput with the same VID / PID as what's plugged into it, which is a device of its own
        for (int i = 0; i < dinput.mapped && !wii; i++)
        {
            if (controllers[i].connected && controllers[i].xinput_index != -1 &&
                controllers[i].caps.vid == cur_dev->vendor_id && controllers[i].caps.pid == cur_dev->product_id)
            {
                already_proxied = true;
                break;
            }
        }
        if (already_proxied)
        {
            trace_log_printf("found device %04hx:%04hx already proxied as xinput, skipping\n", cur_dev->vendor_id, cur_dev->product_id);
            continue;
        }
        if (!(cur_dev->usage == HID_USAGE_GENERIC_JOYSTICK || cur_dev->usage == HID_USAGE_GENERIC_GAMEPAD) || cur_dev->usage_page != HID_USAGE_PAGE_GENERIC)
        {
            continue;
        }
        print_device(cur_dev);
    }
}

static BOOL dinput_set_range(const LPDIRECTINPUTDEVICE8A device)
{
    HRESULT hr;
    DIPROPRANGE property;

    property.diph.dwSize = sizeof(property);
    property.diph.dwHeaderSize = sizeof(property.diph);
    property.diph.dwHow = DIPH_DEVICE;
    property.diph.dwObj = 0;
    property.lMin = -32767;
    property.lMax = +32767;

    hr = IDirectInputDevice_SetProperty(device, DIPROP_RANGE, &property.diph);
    if (FAILED(hr))
    {
        WARN("Failed to set axis range (0x%x)\n", hr);
        return FALSE;
    }
    return TRUE;
}

long map(long x, long in_min, long in_max, long out_min, long out_max)
{
    long out = (x - in_min) * (out_max - out_min) / (in_max - in_min) + out_min;
    if (out > out_max)
    {
        out = out_max;
    }
    if (out < out_min)
    {
        out = out_min;
    }
    return out;
}

static int string_ends_with(const char *str, const char *suffix)
{
    int str_len = strlen(str);
    int suffix_len = strlen(suffix);

    return (str_len >= suffix_len) &&
           (0 == strcmp(str + (str_len - suffix_len), suffix));
}
static const uint8_t pickup_vals[] = {0x17, 0x4B, 0x79, 0xAB, 0xE0};
uint8_t ps3_ghl_wakeup[] = {0x00, 0x02, 0x08, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00};
uint8_t ps4_ghl_wakeup[] = {0x30, 0x02, 0x08, 0x0A, 0x00, 0x00, 0x00, 0x00, 0x00};
static bool dinput_update(int index)
{
    XINPUT_GAMEPAD gamepad_state;
    bool got_data = false;

    if (dinput.enabled)
    {
        uint8_t last_pickup = controllers[index].state.Gamepad.bLeftTrigger;
        int16_t last_whammy = controllers[index].state.Gamepad.sThumbRX;
        struct CapsFlags caps = controllers[index].caps;
        memset(&gamepad_state, 0, sizeof(XINPUT_GAMEPAD));
        if (controllers[index].caps.device_type == live_guitar)
        {
            time_t last = controllers[index].last_poke;
            time_t ltime;
            time(&ltime);
            if (ltime - last > 8)
            {
                controllers[index].last_poke = ltime;
                if (caps.console_type == ps3)
                {
                    hid_send_output_report(controllers[index].device, ps3_ghl_wakeup, sizeof(ps3_ghl_wakeup));
                }
                if (caps.console_type == ps4)
                {
                    hid_send_output_report(controllers[index].device, ps4_ghl_wakeup, sizeof(ps4_ghl_wakeup));
                }
            }
        }
        uint8_t data[GENERIC_HID_MAX_REPORT];
        int size = hid_read(controllers[index].device, data, sizeof(data));
        if (size <= 0)
        {
            if (caps.console_type == wii_linux && caps.device_type == gh_guitar)
            {
                SHORT tilt = (SHORT)controllers[index].wii_tilt;
                if (controllers[index].state.Gamepad.sThumbRY != tilt)
                {
                    controllers[index].state.Gamepad.sThumbRY = tilt;
                    controllers[index].state.dwPacketNumber++;
                }
            }
            return false;
        }
        got_data = true;
        if (controllers[index].caps.console_type == santroller_2)
        {
            // Santroller 2 reports are based on xinput but use a HID style hat unless dpad_as_buttons is set
            XINPUT_GAMEPAD* xinput_gamepad = (XINPUT_GAMEPAD*)(&data[2]);
            memcpy(&gamepad_state, xinput_gamepad, sizeof(XINPUT_GAMEPAD));
            if (!controllers[index].caps.dpad_as_buttons)
            {
                uint8_t dpad = (data[2] & 0xf) >= 0x08 ? 0 : dpad_bindings_reverse[(data[2] & 0xf)];
                bool up = dpad & UP;
                bool left = dpad & LEFT;
                bool down = dpad & DOWN;
                bool right = dpad & RIGHT;
                gamepad_state.wButtons &= ~(XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT);
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
            }
            if (controllers[index].caps.device_type == gamepad && controllers[index].caps.y_axis_inverted)
            {
                gamepad_state.sThumbLY = ~gamepad_state.sThumbLY;
                gamepad_state.sThumbRY = ~gamepad_state.sThumbRY;
            }
        }
        if (controllers[index].caps.console_type == ps3)
        {

            if (!controllers[index].caps.ps3thirdparty)
            {
                PS3Gamepad_Data_t *report = (PS3Gamepad_Data_t *)data;
                ps2_adapter_check(&controllers[index], data, size);
                if (controllers[index].caps.device_type == gamepad)
                {
                    if (report->a)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                    if (report->b)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                    if (report->x)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                    if (report->y)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                    if (report->leftShoulder)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                    if (report->rightShoulder)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                    if (report->dpadUp)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (report->dpadDown)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (report->dpadLeft)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (report->dpadRight)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                    if (report->start)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (report->back)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                    if (report->leftThumbClick)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                    if (report->rightThumbClick)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB;
                    if (report->guide)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_GUIDE;
                    gamepad_state.bLeftTrigger = report->leftTrigger;
                    gamepad_state.bRightTrigger = report->rightTrigger;
                    gamepad_state.sThumbLX = ps_axis(report->leftStickX);
                    gamepad_state.sThumbLY = ps_axis_inverted(report->leftStickY);
                    gamepad_state.sThumbRX = ps_axis(report->rightStickX);
                    gamepad_state.sThumbRY = ps_axis_inverted(report->rightStickY);
                }
                else if (controllers[index].caps.device_type == gh_guitar)
                {
                    // A PS2 guitar through an adapter that copies the PS2 report onto a DS3 one (see PS2GuitarOnPS3_Data_t).
                    // D-pad left is always held, it is how the guitar identifies itself, so it isn't passed on.
                    if (report->r2)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A; // green
                    if (report->b)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B; // red (circle)
                    if (report->y)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y; // yellow (triangle)
                    if (report->a)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X; // blue (cross)
                    if (report->x || report->leftShoulder)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER; // orange (square, or L1 on some guitars)
                    if (report->dpadUp)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP; // strum up
                    if (report->dpadDown)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN; // strum down
                    if (report->start)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (report->back || report->rightShoulder)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK; // select, or the star power pedal (R1)
                    if (report->guide)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_GUIDE;

                    // whammy is the left stick's Y axis, resting at 0x7F and going down to 0x00 when pushed all the way
                    uint8_t whammy = 0x7F - min(report->leftStickY, 0x7F);
                    gamepad_state.sThumbRX = (SHORT)(whammy * 65535 / 0x7F - 32768);
                    // tilt is digital, on L2
                    gamepad_state.sThumbRY = report->l2 ? 32767 : 0;
                }
            }
            else
            {
                PS3Dpad_Data_t *report = (PS3Dpad_Data_t *)data;
                uint8_t dpad = report->dpad >= 0x08 ? 0 : dpad_bindings_reverse[report->dpad];
                bool up = dpad & UP;
                bool left = dpad & LEFT;
                bool down = dpad & DOWN;
                bool right = dpad & RIGHT;
                switch (controllers[index].caps.device_type)
                {
                case gamepad:
                {
                    PS3ThirdPartyGamepad_Data_t *report = (PS3ThirdPartyGamepad_Data_t *)data;
                    PS_FILL_GAMEPAD(gamepad_state, report, up, down, left, right);
                    break;
                }
                case live_guitar:
                {
                    PS3GHLGuitar_Data_t *report = (PS3GHLGuitar_Data_t *)data;
                    if (report->a)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                    if (report->b)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                    if (report->x)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                    if (report->y)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                    if (report->leftShoulder)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                    if (report->rightShoulder)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                    if (report->leftThumbClick)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                    if (up)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (down)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (left)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (right)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                    if (report->start)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (report->back)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                    int32_t whammy = (report->whammy << 8) - 32767;
                    int32_t strum = (report->strumBar << 8) - 32767;
                    int32_t tilt = ((report->tilt & 0xFF) << 8) - 32767;
                    gamepad_state.sThumbLX = 0;
                    gamepad_state.sThumbLY = strum;
                    gamepad_state.sThumbRX = whammy;
                    gamepad_state.sThumbRY = tilt;
                    break;
                }
                case gh_guitar:
                {
                    PS3GuitarHeroGuitar_Data_t *report = (PS3GuitarHeroGuitar_Data_t *)data;
                    if (report->a)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                    if (report->b)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                    if (report->x)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                    if (report->y)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                    if (report->leftShoulder)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                    if (up)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (down)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (left)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (right)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                    if (report->start)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (report->back)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                    int32_t whammy = (report->whammy << 9) - 32767;
                    gamepad_state.sThumbRX = whammy;
                    gamepad_state.sThumbLX = (report->slider ^ 0x80) << 8;
                    gamepad_state.sThumbRY = -((report->tilt - 511) << 8);
                    break;
                }
                case rb_guitar:
                {
                    PS3RockBandGuitar_Data_t *report = (PS3RockBandGuitar_Data_t *)data;
                    if (report->a)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                    if (report->b)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                    if (report->x)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                    if (report->y)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                    if (report->solo)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                    if (report->leftShoulder)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                    if (up)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (down)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (left)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (right)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                    if (report->start)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (report->back)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                    // ps3 rb whammy and pickup resets to 0x7f when not touched, so ignore that state
                    int32_t whammy = (report->whammy << 8) - 32767;
                    gamepad_state.sThumbRX = report->whammy == 0x7f ? last_whammy : whammy;
                    gamepad_state.bLeftTrigger = report->pickup == 0x7f ? last_pickup : report->pickup;
                    gamepad_state.sThumbRY = report->tilt ? 32767 : 0;
                    break;
                }
                case rb_drum:
                {
                    PS3RockBandDrums_Data_t *report = (PS3RockBandDrums_Data_t *)data;
                    if (report->a)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                    if (report->b)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                    if (report->x)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                    if (report->y)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                    if (report->kick1)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                    if (report->kick2)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                    if (up)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (down)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (left)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (right)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                    if (report->start)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (report->back)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                    if (report->padFlag)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB;
                    if (report->cymbalFlag)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                    break;
                }
                case gh_drum:
                {
                    PS3GuitarHeroDrums_Data_t *report = (PS3GuitarHeroDrums_Data_t *)data;
                    if (report->a)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                    if (report->b)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                    if (report->x)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                    if (report->y)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                    if (report->leftShoulder)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                    if (report->rightShoulder)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                    if (up)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (down)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (left)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (right)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                    if (report->start)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (report->back)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                    break;
                }

                case turntable:
                {
                    PS3DJHTurntable_Data_t *report = (PS3DJHTurntable_Data_t *)data;
                    if (report->a)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                    if (report->b)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                    if (report->x)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                    if (report->y)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                    if (up)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (down)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (left)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (right)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                    if (report->start)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (report->back)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                    if (report->leftGreen)
                        gamepad_state.bLeftTrigger |= 0b001;
                    if (report->leftRed)
                        gamepad_state.bLeftTrigger |= 0b010;
                    if (report->leftBlue)
                        gamepad_state.bLeftTrigger |= 0b100;
                    if (report->rightGreen)
                        gamepad_state.bRightTrigger |= 0b001;
                    if (report->rightRed)
                        gamepad_state.bRightTrigger |= 0b010;
                    if (report->rightBlue)
                        gamepad_state.bRightTrigger |= 0b100;

                    // scratching on xinput uses a tiny range
                    gamepad_state.sThumbLX = (report->leftTableVelocity >> 1) - 64;
                    gamepad_state.sThumbLY = (report->rightTableVelocity >> 1) - 64;
                    gamepad_state.sThumbRX = (report->effectsKnob << 6);
                    gamepad_state.sThumbRY = -(report->crossfader << 6);
                    break;
                }
                }
            }
        }
        if (controllers[index].caps.console_type == santroller)
        {

            PCGamepad_Data_t *report = (PCGamepad_Data_t *)data;
            uint8_t dpad = report->dpad >= 0x08 ? 0 : dpad_bindings_reverse[report->dpad];
            bool up = dpad & UP;
            bool left = dpad & LEFT;
            bool down = dpad & DOWN;
            bool right = dpad & RIGHT;
            switch (controllers[index].caps.device_type)
            {
            case live_guitar:
            {
                PCGHLGuitar_Data_t *report = (PCGHLGuitar_Data_t *)data;
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->leftShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (report->rightShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                if (report->leftThumbClick)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                int32_t whammy = (report->whammy << 8) - 32767;
                int32_t tilt = ((report->tilt & 0xFF) << 8) - 32767;
                gamepad_state.sThumbLX = 0;
                gamepad_state.sThumbLY = up ? 32767 : down ? -32767
                                                           : 0;
                gamepad_state.sThumbRX = whammy;
                gamepad_state.sThumbRY = tilt;
                break;
            }
            case gh_guitar:
            {
                PCGuitarHeroGuitar_Data_t *report = (PCGuitarHeroGuitar_Data_t *)data;
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->leftShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                int32_t whammy = (report->whammy << 9) - 32767;
                gamepad_state.sThumbRX = whammy;
                gamepad_state.sThumbLX = (report->slider ^ 0x80) << 8;
                gamepad_state.sThumbRY = -((report->tilt - 511) << 8);
                break;
            }
            case rb_guitar:
            {
                PCRockBandGuitar_Data_t *report = (PCRockBandGuitar_Data_t *)data;
                if (report->a || report->soloGreen)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b || report->soloRed)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x || report->soloYellow)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y || report->soloBlue)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->leftShoulder || report->soloOrange)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (report->soloGreen || report->soloRed || report->soloOrange || report->soloYellow || report->soloBlue)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                // ps3 rb whammy and pickup resets to 0x7f when not touched, so ignore that state
                int32_t whammy = (report->whammy << 8) - 32767;
                gamepad_state.sThumbRX = report->whammy == 0x7f ? last_whammy : whammy;
                gamepad_state.bLeftTrigger = report->pickup == 0x7f ? last_pickup : report->pickup;
                gamepad_state.sThumbRY = report->tilt ? 32767 : 0;
                break;
            }
            case rb_drum:
            {
                PCRockBandDrums_Data_t *report = (PCRockBandDrums_Data_t *)data;
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->kick1)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (report->kick2)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                if (report->padFlag)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB;
                if (report->cymbalFlag)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                break;
            }
            case gh_drum:
            {
                PCGuitarHeroDrums_Data_t *report = (PCGuitarHeroDrums_Data_t *)data;
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->leftShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (report->rightShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                break;
            }

            case turntable:
            {
                PCTurntable_Data_t *report = (PCTurntable_Data_t *)data;
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                if (report->leftGreen)
                    gamepad_state.bLeftTrigger |= 0b001;
                if (report->leftRed)
                    gamepad_state.bLeftTrigger |= 0b010;
                if (report->leftBlue)
                    gamepad_state.bLeftTrigger |= 0b100;
                if (report->rightGreen)
                    gamepad_state.bRightTrigger |= 0b001;
                if (report->rightRed)
                    gamepad_state.bRightTrigger |= 0b010;
                if (report->rightBlue)
                    gamepad_state.bRightTrigger |= 0b100;

                // scratching on xinput uses a tiny range
                gamepad_state.sThumbLX = (report->leftTableVelocity >> 1) - 64;
                gamepad_state.sThumbLY = (report->rightTableVelocity >> 1) - 64;
                gamepad_state.sThumbRX = (report->effectsKnob << 6);
                gamepad_state.sThumbRY = -(report->crossfader << 6);
                break;
            }
            case gamepad:
            {
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->leftShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (report->rightShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                if (report->dpadUp)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (report->dpadDown)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (report->dpadLeft)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (report->dpadRight)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                gamepad_state.sThumbLX = (report->leftStickX << 8) - 32767;
                gamepad_state.sThumbLY = (report->leftStickY << 8) - 32767;
                gamepad_state.sThumbRX = (report->rightStickX << 8) - 32767;
                gamepad_state.sThumbRY = (report->rightStickY << 8) - 32767;
                break;
            }
            }
        }
        if (controllers[index].caps.console_type == raphnet_wii)
        {
            uint8_t raphnet_buf[sizeof(RaphnetGuitar_Data_t)];
            const uint8_t *rptr = data;
            if (size == (int)sizeof(RaphnetGuitar_Data_t) - 1)
            {
                raphnet_buf[0] = 0;
                memcpy(raphnet_buf + 1, data, size);
                rptr = raphnet_buf;
            }
            else if (size < (int)sizeof(RaphnetGuitar_Data_t))
            {
                return true;
            }
            switch (controllers[index].caps.device_type)
            {
            case gh_guitar:
            {
                const RaphnetGuitar_Data_t *report = (const RaphnetGuitar_Data_t *)rptr;
                if (report->green)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->red)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->yellow)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->blue)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->orange)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (report->up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (report->down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (report->plus)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->minus)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                gamepad_state.sThumbLX = report->slider;
                gamepad_state.sThumbRX = report->whammy;
                break;
            }
            case gh_drum:
            {
                const RaphnetDrum_Data_t *report = (const RaphnetDrum_Data_t *)rptr;
                if (report->green)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->red)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->yellow)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->blue)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->orange)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (report->plus)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->minus)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                break;
            }
            case gamepad:
            {
                const RaphnetGamepad_Data_t *report = (const RaphnetGamepad_Data_t *)rptr;
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->leftShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (report->rightShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                if (report->up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (report->down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (report->left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (report->right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->select)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                gamepad_state.sThumbLX = report->leftJoyX;
                gamepad_state.sThumbLY = report->leftJoyY;
                gamepad_state.sThumbRX = report->rightJoyX;
                gamepad_state.sThumbRY = report->rightJoyY;
                break;
            }
            }
        }
        if (caps.console_type == ps4)
        {
            const uint8_t *ps4_data = data;
            int ps4_size = size;
            if (caps.device_type == gamepad)
            {
                // USB and BT minimal use report 0x01; BT extended uses report 0x11 with a 2-byte BT header before the same layout
                if (data[0] == 0x11 && size >= 12)
                {
                    ps4_data = data + 2;
                    ps4_size = size - 2;
                }
                else if (data[0] != 0x01 || size < 10)
                {
                    return true;
                }
            }
            const PS4Dpad_Data_t *dpad_report = (const PS4Dpad_Data_t *)ps4_data;
            uint8_t dpad = dpad_report->dpad >= 0x08 ? 0 : dpad_bindings_reverse[dpad_report->dpad];
            bool up = dpad & UP;
            bool left = dpad & LEFT;
            bool down = dpad & DOWN;
            bool right = dpad & RIGHT;
            switch (caps.device_type)
            {
            case gamepad:
            {
                const PS4Gamepad_Data_t *report = (const PS4Gamepad_Data_t *)ps4_data;
                (void)ps4_size;
                PS_FILL_GAMEPAD(gamepad_state, report, up, down, left, right);
                break;
            }
            case rb_guitar:
            {
                PS4RockBandGuitar_Data_t *report = (PS4RockBandGuitar_Data_t *)data;
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->solo)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                if (report->leftShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                int32_t whammy = (report->whammy << 8) - 32767;
                gamepad_state.sThumbRX = whammy;
                gamepad_state.bLeftTrigger = pickup_vals[report->pickup];
                gamepad_state.sThumbRY = (report->tilt << 7);
                break;
            }
            case rb_drum:
            {
                PS4RockBandDrums_Data_t *report = (PS4RockBandDrums_Data_t *)data;
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->kick1)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (report->kick2)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                if (report->yellowCymbalVelocity)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_DPAD_UP;
                if (report->blueCymbalVelocity)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_DPAD_DOWN;
                if (report->greenCymbalVelocity)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;

                break;
            }
            case live_guitar:
            {
                PS4GHLGuitar_Data_t *report = (PS4GHLGuitar_Data_t *)data;
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->leftShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (report->rightShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                if (report->leftThumbClick)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                int32_t whammy = (report->whammy << 8) - 32767;
                int32_t strum = (report->strumBar << 8) - 32767;
                int32_t tilt = ((report->tilt & 0xFF) << 8) - 32767;
                gamepad_state.sThumbLX = 0;
                gamepad_state.sThumbLY = strum;
                gamepad_state.sThumbRX = whammy;
                gamepad_state.sThumbRY = tilt;
                break;
            }
            }
        }
        if (caps.console_type == ps5)
        {
            const uint8_t *ps5_data = data;
            bool bt_minimal = false;
            if (caps.device_type == gamepad)
            {
                // USB uses report 0x01 (64 bytes), BT extended uses report 0x31 (+1 byte header),
                // and BT minimal uses 10-byte report 0x01 in the DS4 byte layout
                if (data[0] == 0x31 && size >= 12)
                {
                    ps5_data = data + 1;
                }
                else if (data[0] == 0x01 && size >= 10 && size < 64)
                {
                    bt_minimal = true;
                }
                else if (data[0] != 0x01 || size < 11)
                {
                    return true;
                }
            }
            uint8_t raw_dpad = bt_minimal ? ((const PS4Dpad_Data_t *)ps5_data)->dpad : ((const PS5Dpad_Data_t *)ps5_data)->dpad;
            uint8_t dpad = raw_dpad >= 0x08 ? 0 : dpad_bindings_reverse[raw_dpad];
            bool up = dpad & UP;
            bool left = dpad & LEFT;
            bool down = dpad & DOWN;
            bool right = dpad & RIGHT;
            switch (caps.device_type)
            {
            case gamepad:
            {
                if (bt_minimal)
                {
                    const PS4Gamepad_Data_t *report = (const PS4Gamepad_Data_t *)ps5_data;
                    PS_FILL_GAMEPAD(gamepad_state, report, up, down, left, right);
                }
                else
                {
                    const PS5Gamepad_Data_t *report = (const PS5Gamepad_Data_t *)ps5_data;
                    PS_FILL_GAMEPAD(gamepad_state, report, up, down, left, right);
                }
                break;
            }
            case rb_guitar:
            {
                PS5RockBandGuitar_Data_t *report = (PS5RockBandGuitar_Data_t *)data;
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->solo)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                if (report->leftShoulder)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                int32_t whammy = (report->whammy << 8) - 32767;
                gamepad_state.sThumbRX = whammy;
                gamepad_state.bLeftTrigger = pickup_vals[report->pickup];
                gamepad_state.sThumbRY = (report->tilt << 7);
                break;
            }
            case rb_drum:
            {
                PS5RockBandDrums_Data_t *report = (PS5RockBandDrums_Data_t *)data;
                if (report->a)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                if (report->b)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                if (report->x)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                if (report->y)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                if (report->kick1)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                if (report->kick2)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                if (up)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                if (down)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                if (left)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                if (right)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
                if (report->start)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                if (report->back)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                if (report->yellowCymbalVelocity)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_DPAD_UP;
                if (report->blueCymbalVelocity)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_DPAD_DOWN;
                if (report->greenCymbalVelocity)
                    gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;

                break;
            }
            }
        }
        if (controllers[index].caps.console_type == generic_hid && controllers[index].generic)
        {
            ps2_adapter_check(&controllers[index], data, size);
            generic_hid_update(controllers[index].generic, data, size, &gamepad_state);
        }
        if (controllers[index].caps.console_type == wii_linux)
        {
            if (!wii_linux_update(&controllers[index], data, size, &gamepad_state))
                return true;
        }
        if (controllers[index].caps.console_type == linux_sdl)
        {
            int axis_bytes = caps.axis_bytes ? caps.axis_bytes : 2;
            int header = caps.input_report_id ? 1 : 0;
            if (header && data[0] != caps.input_report_id)
                return true;
            if (size < header + caps.axes * axis_bytes)
                return true;
            {
                int16_t axis0 = (caps.axes > 0) ? read_sdl_axis(data, header + 0 * axis_bytes, axis_bytes) : 0;
                int16_t axis1 = (caps.axes > 1) ? read_sdl_axis(data, header + 1 * axis_bytes, axis_bytes) : 0;
                int16_t axis2 = (caps.axes > 2) ? read_sdl_axis(data, header + 2 * axis_bytes, axis_bytes) : 0;
                int16_t axis3 = (caps.axes > 3) ? read_sdl_axis(data, header + 3 * axis_bytes, axis_bytes) : 0;

                bool up = false;
                bool down = false;
                bool left = false;
                bool right = false;

                int hat_offset = header + caps.axes * axis_bytes;
                if (caps.pov && size > hat_offset)
                {
                    uint8_t hat_val = data[hat_offset] & 0x0F;
                    up = (hat_val == 1 || hat_val == 2 || hat_val == 8);
                    right = (hat_val == 2 || hat_val == 3 || hat_val == 4);
                    down = (hat_val == 4 || hat_val == 5 || hat_val == 6);
                    left = (hat_val == 6 || hat_val == 7 || hat_val == 8);
                }

                // Wine packs hats as 4 bits each, two to a byte
                int button_offset = hat_offset + (caps.hats + 1) / 2;
                uint16_t btn_mask = 0;
                if (size > button_offset)
                {
                    btn_mask = data[button_offset];
                    if (size > button_offset + 1)
                    {
                        btn_mask |= (data[button_offset + 1] << 8);
                    }
                }

                switch (controllers[index].caps.device_type)
                {
                case gh_guitar:
                {
                    if (btn_mask & (1 << 0))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A; // Green
                    if (btn_mask & (1 << 1))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B; // Red
                    if (btn_mask & (1 << 2))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y; // Yellow (Triangle on PS3 GH)
                    if (btn_mask & (1 << 3))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X; // Blue (Square on PS3 GH)
                    if (btn_mask & (1 << 4))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER; // Orange

                    if (up)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (down)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (left)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (right)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;

                    if (btn_mask & (1 << 9))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (btn_mask & (1 << 8))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                    gamepad_state.sThumbRX = axis2;
                    if (axis3 < 0)
                    {
                        int32_t val = -((int32_t)axis3) * 3;
                        gamepad_state.sThumbRY = (val > 32767) ? 32767 : (int16_t)val;
                    }
                    else
                    {
                        gamepad_state.sThumbRY = 0;
                    }
                    gamepad_state.sThumbLX = axis0;
                    gamepad_state.sThumbLY = axis1;
                    break;
                }
                case rb_guitar:
                {
                    if (btn_mask & (1 << 0))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A; // Green
                    if (btn_mask & (1 << 1))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B; // Red
                    if (btn_mask & (1 << 2))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X; // Blue (Triangle)
                    if (btn_mask & (1 << 3))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y; // Yellow (Square)
                    if (btn_mask & (1 << 4))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER; // Orange
                    if ((btn_mask & (1 << 6)) || (btn_mask & (1 << 10)) || (btn_mask & (1 << 11)))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB; // Solo frets

                    if (up)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (down)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (left)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (right)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;

                    if (btn_mask & (1 << 9))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (btn_mask & (1 << 8))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                    gamepad_state.sThumbRX = axis2;
                    if (btn_mask & (1 << 5))
                        gamepad_state.sThumbRY = 32767;
                    else if (caps.axes > 3 && axis3 != 0)
                        gamepad_state.sThumbRY = axis3;
                    else
                        gamepad_state.sThumbRY = 0;
                    gamepad_state.sThumbLX = axis0;
                    gamepad_state.sThumbLY = axis1;
                    break;
                }
                case live_guitar:
                {
                    if (btn_mask & (1 << 0))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A; // Black 1
                    if (btn_mask & (1 << 1))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B; // Black 2
                    if (btn_mask & (1 << 2))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y; // Black 3
                    if (btn_mask & (1 << 3))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X; // White 1
                    if (btn_mask & (1 << 4))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER; // White 2
                    if (btn_mask & (1 << 5))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER; // White 3
                    if ((btn_mask & (1 << 6)) || (btn_mask & (1 << 10)) || (btn_mask & (1 << 11)))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;

                    if (up)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (down)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (left)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (right)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;

                    if (btn_mask & (1 << 9))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (btn_mask & (1 << 8))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;

                    gamepad_state.sThumbRX = axis2;
                    gamepad_state.sThumbRY = axis3;
                    break;
                }
                case gh_drum:
                case rb_drum:
                {
                    if (btn_mask & (1 << 0))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A; // Green
                    if (btn_mask & (1 << 1))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B; // Red
                    if (btn_mask & (1 << 2))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y; // Yellow
                    if (btn_mask & (1 << 3))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X; // Blue
                    if (btn_mask & (1 << 4))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER; // Kick
                    if ((btn_mask & (1 << 5)) || (btn_mask & (1 << 6)))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                    if ((btn_mask & (1 << 7)) || (btn_mask & (1 << 10)) || (btn_mask & (1 << 11)))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;

                    if (up)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (down)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (left)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (right)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;

                    if (btn_mask & (1 << 9))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if (btn_mask & (1 << 8))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                    break;
                }
                default:
                {
                    if (btn_mask & (1 << 0))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_A;
                    if (btn_mask & (1 << 1))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_B;
                    if (btn_mask & (1 << 2))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_Y;
                    if (btn_mask & (1 << 3))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_X;
                    if (btn_mask & (1 << 4))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
                    if (btn_mask & (1 << 5))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
                    if (btn_mask & (1 << 8))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_BACK;
                    if (btn_mask & (1 << 9))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_START;
                    if ((btn_mask & (1 << 10)) || (btn_mask & (1 << 11)))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
                    if ((btn_mask & (1 << 11)) || (btn_mask & (1 << 12)))
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_RIGHT_THUMB;

                    if (up)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_UP;
                    if (down)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
                    if (left)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
                    if (right)
                        gamepad_state.wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;

                    gamepad_state.sThumbLX = axis0;
                    gamepad_state.sThumbLY = ~axis1;
                    gamepad_state.sThumbRX = axis2;
                    gamepad_state.sThumbRY = (caps.axes > 3) ? ~axis3 : 0;
                    break;
                }
                }
            }
        }
    }
    else
        memset(&gamepad_state, 0, sizeof(XINPUT_GAMEPAD));

    if (memcmp(&controllers[index].state.Gamepad, &gamepad_state, sizeof(XINPUT_GAMEPAD)))
    {
        controllers[index].state.Gamepad = gamepad_state;
        controllers[index].state.dwPacketNumber++;
    }
    return got_data;
}

static unsigned __stdcall dinput_update_all(void *argument)
{
    while (1)
    {
        bool got_data = false;
        for (int index = 0; index < XUSER_MAX_COUNT; index++)
        {
            if (controllers[index].connected && controllers[index].xinput_index == -1 &&
                controllers[index].caps.console_type != xbox_one)
            {
                if (dinput_update(index))
                    got_data = true;
            }
        }
        if (!got_data)
            Sleep(1);
    }
    return 0;
}

/* ===================== Xbox One (GIP) instruments ========================= */
// Windows doesn't expose Xbox One instruments through XInput, so read them straight from the GIP driver.
// Input only arrives while this process is focused, which is fine as we live inside the game.

static int gip_find_controller(uint64_t device_id)
{
    for (int i = 0; i < dinput.mapped; i++)
    {
        if (controllers[i].caps.console_type == xbox_one && controllers[i].gip_device_id == device_id)
            return i;
    }
    return -1;
}

static bool gip_proxied_by_xinput(uint16_t vid, uint16_t pid)
{
    for (int i = 0; i < dinput.mapped; i++)
    {
        if (controllers[i].xinput_index != -1 && controllers[i].caps.vid == vid && controllers[i].caps.pid == pid)
            return true;
    }
    return false;
}

static void gip_set_state(int index, const XINPUT_GAMEPAD *gamepad_state)
{
    if (memcmp(&controllers[index].state.Gamepad, gamepad_state, sizeof(XINPUT_GAMEPAD)))
    {
        controllers[index].state.Gamepad = *gamepad_state;
        controllers[index].state.dwPacketNumber++;
    }
}

static device_type_t gip_type_from_vidpid(uint16_t vid, uint16_t pid)
{
    switch (MAKELONG(vid, pid))
    {
    case MAKELONG(0x0738, 0x4161): // MadCatz Stratocaster
    case MAKELONG(0x0E6F, 0x0170): // PDP Jaguar
    case MAKELONG(0x0E6F, 0x0248): // PDP Riffmaster
    case MAKELONG(0x3651, 0x4161): // CRKD
        return rb_guitar;
    case MAKELONG(0x0738, 0x4262): // MadCatz drums
    case MAKELONG(0x0E6F, 0x0171): // PDP drums
        return rb_drum;
    }
    // Anything else (gamepads etc) is left to XInput
    return gamepad;
}

static device_type_t gip_type_from_descriptor(const uint8_t *data, uint32_t length)
{
    if (length < sizeof(GipDescriptorHeader_t))
        return gamepad;
    const GipDescriptorHeader_t *header = (const GipDescriptorHeader_t *)data;
    const uint8_t *base = data + offsetof(GipDescriptorHeader_t, offsetExternalCommands);
    uint32_t base_length = length - offsetof(GipDescriptorHeader_t, offsetExternalCommands);
    uint16_t offset = header->offsetInterfaceGuids;
    if (!offset || offset >= base_length)
        return gamepad;
    uint8_t count = base[offset];
    for (int i = 0; i < count && offset + 1 + (i + 1) * sizeof(GUID) <= base_length; i++)
    {
        const GUID *guid = (const GUID *)(base + offset + 1 + i * sizeof(GUID));
        if (IsEqualGUID(guid, &GIP_GUID_GUITAR_MADCATZ) || IsEqualGUID(guid, &GIP_GUID_GUITAR_PDP))
            return rb_guitar;
        if (IsEqualGUID(guid, &GIP_GUID_DRUMS_MADCATZ) || IsEqualGUID(guid, &GIP_GUID_DRUMS_PDP))
            return rb_drum;
    }
    return gamepad;
}

static void gip_add_controller(uint64_t device_id, uint16_t vid, uint16_t pid, device_type_t type)
{
    int index = gip_find_controller(device_id);
    if (index == -1)
    {
        // Reuse the slot of a disconnected GIP device so reconnecting keeps the player index
        for (int i = 0; i < dinput.mapped; i++)
        {
            if (controllers[i].caps.console_type == xbox_one && !controllers[i].connected)
            {
                index = i;
                break;
            }
        }
    }
    if (index == -1)
    {
        if (dinput.mapped == XUSER_MAX_COUNT)
        {
            TRACE("no free slot for xbox one device %04x:%04x\n", vid, pid);
            return;
        }
        index = dinput.mapped++;
    }
    TRACE("xbox one %s %04x:%04x in slot %d\n", type == rb_drum ? "drums" : "guitar", vid, pid, index);
    struct ControllerMap *controller = &controllers[index];
    memset(&controller->caps, 0, sizeof(controller->caps));
    controller->caps.vid = vid;
    controller->caps.pid = pid;
    controller->caps.pov = TRUE;
    controller->caps.device_type = type;
    controller->caps.console_type = xbox_one;
    if (type == rb_drum)
        controller->caps.subtype = XINPUT_DEVSUBTYPE_DRUM_KIT;
    else
        controller->caps.subtype = override_rb ? XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE : XINPUT_DEVSUBTYPE_GUITAR;
    controller->xinput_index = -1;
    controller->device = NULL;
    controller->gip_device_id = device_id;
    // Sequence numbers wrap from 255 to 1, so 0 never matches the first report
    controller->gip_last_sequence = 0;
    memset(&controller->state, 0, sizeof(controller->state));
    controller->connected = TRUE;
}

static void gip_disconnect(int index)
{
    XINPUT_GAMEPAD gamepad_state = {0};
    TRACE("xbox one device in slot %d disconnected\n", index);
    gip_set_state(index, &gamepad_state);
    controllers[index].connected = FALSE;
}

static void gip_map_common_buttons(uint16_t buttons, XINPUT_GAMEPAD *gamepad_state)
{
    if (buttons & GIP_BUTTON_MENU)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_START;
    if (buttons & GIP_BUTTON_VIEW)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_BACK;
    if (buttons & GIP_BUTTON_DPAD_UP)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_DPAD_UP;
    if (buttons & GIP_BUTTON_DPAD_DOWN)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_DPAD_DOWN;
    if (buttons & GIP_BUTTON_DPAD_LEFT)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_DPAD_LEFT;
    if (buttons & GIP_BUTTON_DPAD_RIGHT)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_DPAD_RIGHT;
}

static void gip_map_guitar(const uint8_t *data, uint32_t length, XINPUT_GAMEPAD *gamepad_state)
{
    if (length < sizeof(GipGuitarInput_t))
        return;
    const GipGuitarInput_t *report = (const GipGuitarInput_t *)data;
    gip_map_common_buttons(report->buttons, gamepad_state);

    // The fret flags in the button bitmask overlap with the Riffmaster joystick click, so use the fret bitmasks
    uint8_t frets = report->upperFrets | report->lowerFrets;
    if (frets & GIP_FRET_GREEN)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_A;
    if (frets & GIP_FRET_RED)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_B;
    if (frets & GIP_FRET_YELLOW)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_Y;
    if (frets & GIP_FRET_BLUE)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_X;
    if (frets & GIP_FRET_ORANGE)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
    if (report->lowerFrets)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;

    gamepad_state->sThumbRX = (report->whammy << 8) - 32767;
    gamepad_state->sThumbRY = report->tilt << 7;
    uint8_t pickup = report->pickup >> 4;
    if (pickup < sizeof(pickup_vals))
        gamepad_state->bLeftTrigger = pickup_vals[pickup];
}

static void gip_map_drums(const uint8_t *data, uint32_t length, XINPUT_GAMEPAD *gamepad_state)
{
    if (length < sizeof(GipDrumInput_t))
        return;
    const GipDrumInput_t *report = (const GipDrumInput_t *)data;
    gip_map_common_buttons(report->buttons, gamepad_state);

    // Face buttons are still used for menus. PDP kits only set X/Y for blue/yellow pads,
    // so pad colours come from the velocities instead
    if (report->buttons & GIP_BUTTON_A)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_A;
    if (report->buttons & GIP_BUTTON_B)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_B;
    if (report->buttons & GIP_BUTTON_X)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_X;
    if (report->buttons & GIP_BUTTON_Y)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_Y;
    if (report->buttons & GIP_DRUM_KICK1)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_LEFT_SHOULDER;
    if (report->buttons & GIP_DRUM_KICK2)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;

    if (report->redYellowPad >> 4)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_RIGHT_THUMB;
    if (report->redYellowPad & 0x0F)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_Y | XINPUT_GAMEPAD_RIGHT_THUMB;
    if (report->blueGreenPad >> 4)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_X | XINPUT_GAMEPAD_RIGHT_THUMB;
    if (report->blueGreenPad & 0x0F)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_RIGHT_THUMB;
    if (report->yellowBlueCymbal >> 4)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_Y | XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_DPAD_UP;
    if (report->yellowBlueCymbal & 0x0F)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_X | XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_DPAD_DOWN;
    if (report->greenCymbal >> 4)
        gamepad_state->wButtons |= XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_RIGHT_SHOULDER;
}

static void gip_handle_message(const uint8_t *buf, DWORD size)
{
    if (size < sizeof(GipHeader_t))
        return;
    const GipHeader_t *header = (const GipHeader_t *)buf;
    const uint8_t *data = buf + sizeof(GipHeader_t);
    uint32_t length = header->length;
    if (length > size - sizeof(GipHeader_t))
        length = size - sizeof(GipHeader_t);
    bool system = header->flags & 0x20;
    int index = gip_find_controller(header->deviceId);

    if (system && header->commandId == GIP_CMD_ARRIVAL && length >= sizeof(GipArrival_t))
    {
        const GipArrival_t *arrival = (const GipArrival_t *)data;
        TRACE("xbox one device arrived: %04x:%04x\n", arrival->vendorId, arrival->productId);
        device_type_t type = gip_type_from_vidpid(arrival->vendorId, arrival->productId);
        if (type != gamepad && !gip_proxied_by_xinput(arrival->vendorId, arrival->productId))
            gip_add_controller(header->deviceId, arrival->vendorId, arrival->productId, type);
    }
    else if (system && header->commandId == GIP_CMD_DESCRIPTOR && length >= sizeof(GipDescriptorHeader_t))
    {
        // Picks up instruments missing from the VID/PID list
        const GipDescriptorHeader_t *descriptor = (const GipDescriptorHeader_t *)data;
        if (index != -1 && controllers[index].connected)
            return;
        device_type_t type = gip_type_from_descriptor(data, length);
        if (type != gamepad && !gip_proxied_by_xinput(descriptor->vendorId, descriptor->productId))
            gip_add_controller(header->deviceId, descriptor->vendorId, descriptor->productId, type);
    }
    else if (system && header->commandId == GIP_CMD_STATUS && length >= 1)
    {
        if (index != -1 && controllers[index].connected && !(data[0] & GIP_STATUS_CONNECTED))
            gip_disconnect(index);
    }
    else if (system && header->commandId == GIP_CMD_FOCUS && length >= 1)
    {
        // Input stops while unfocused, so release everything rather than leaving buttons held
        if (data[0] == 0)
        {
            XINPUT_GAMEPAD gamepad_state = {0};
            for (int i = 0; i < dinput.mapped; i++)
            {
                if (controllers[i].caps.console_type == xbox_one && controllers[i].connected)
                    gip_set_state(i, &gamepad_state);
            }
        }
    }
    else if (!system && header->commandId == GIP_CMD_INPUT)
    {
        if (index == -1 || !controllers[index].connected)
            return;
        // Drums send every report twice
        if (header->sequence == controllers[index].gip_last_sequence)
            return;
        controllers[index].gip_last_sequence = header->sequence;
        XINPUT_GAMEPAD gamepad_state = {0};
        if (controllers[index].caps.device_type == rb_drum)
            gip_map_drums(data, length, &gamepad_state);
        else
            gip_map_guitar(data, length, &gamepad_state);
        gip_set_state(index, &gamepad_state);
    }
}

static void gip_reenumerate(HANDLE handle)
{
    // Makes the driver resend arrival and descriptor messages for devices that are already connected
    OVERLAPPED ov = {0};
    DWORD unused;
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    BOOL ok = DeviceIoControl(handle, GIP_ADD_REENUMERATE_CALLER_CONTEXT, NULL, 0, NULL, 0, NULL, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING)
        ok = GetOverlappedResult(handle, &ov, &unused, TRUE);
    if (!ok)
        TRACE("xbox one re-enumerate failed: %lu\n", GetLastError());
    CloseHandle(ov.hEvent);
}

static unsigned __stdcall gip_update_all(void *argument)
{
    static uint8_t buf[4096];
    OVERLAPPED ov = {0};
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    while (1)
    {
        HANDLE handle = CreateFileW(L"\\\\.\\XboxGIP", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (handle == INVALID_HANDLE_VALUE)
        {
            // Fails while no Xbox One devices are connected
            Sleep(2000);
            continue;
        }
        TRACE("opened XboxGIP\n");
        bool reenumerated = false;
        while (1)
        {
            DWORD size = 0;
            ResetEvent(ov.hEvent);
            if (!ReadFile(handle, buf, sizeof(buf), NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
                break;
            // Only request re-enumeration once a read is pending, so the resent messages aren't missed
            if (!reenumerated)
            {
                gip_reenumerate(handle);
                reenumerated = true;
            }
            if (!GetOverlappedResult(handle, &ov, &size, TRUE))
                break;
            gip_handle_message(buf, size);
        }
        TRACE("lost XboxGIP: %lu\n", GetLastError());
        CloseHandle(handle);
        for (int i = 0; i < dinput.mapped; i++)
        {
            if (controllers[i].caps.console_type == xbox_one && controllers[i].connected)
                gip_disconnect(i);
        }
        Sleep(2000);
    }
}

HANDLE hThread;
unsigned threadID;
static void dinput_start(void)
{
    HRESULT hr;
    if (initialized)
        return;
    initialized = TRUE;
    HINSTANCE hinstLib;
    HINSTANCE hinstLibD;

    CONSOLE_SCREEN_BUFFER_INFO csbi;

    // Create a new console window.
    if (ShowConsole() && AllocConsole())
    {

        // Set the screen buffer to be larger than normal (this is optional).
        if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi))
        {
            csbi.dwSize.Y = 1000; // any useful number of lines...
            SetConsoleScreenBufferSize(GetStdHandle(STD_OUTPUT_HANDLE), csbi.dwSize);
        }

        // Redirect "stdin" to the console window.
        freopen("CONIN$", "w", stdin);

        // Redirect "stderr" to the console window.
        freopen("CONOUT$", "w", stderr);

        // Redirect "stdout" to the console window.
        freopen("CONOUT$", "w", stdout);

        // Turn off buffering for "stdout" ("stderr" is unbuffered by default).

        setbuf(stdout, NULL);
    }

    override_rb = OverrideRbWithGh();
    override_wireless = OverrideWireless();
    if (LoadLibraryW(L"wh.dll") != NULL)
    {
        TRACE("found wh\r\n");
    }
    // Get a handle to the DLL module.
    bool hasEx = true;
    hinstLib = LoadLibraryW(L"C:\\Windows\\System32\\xinput1_4.dll");
    if (hinstLib == NULL)
    {
        hasEx = false;
        hinstLib = LoadLibraryW(L"C:\\Windows\\System32\\xinput1_3.dll");
    }
    if (hinstLib == NULL)
    {
        hinstLib = LoadLibraryW(L"C:\\Windows\\System32\\xinput1_2.dll");
    }
    if (hinstLib == NULL)
    {
        hinstLib = LoadLibraryW(L"C:\\Windows\\System32\\xinput1_1.dll");
    }
    if (hinstLib == NULL)
    {
        hinstLib = LoadLibraryW(L"C:\\Windows\\System32\\xinput9_1_0.dll");
    }

    // If the handle is valid, try to get the function address.

    if (hinstLib != NULL)
    {
        TRACE("found dll\r\n");
        ProcXInputGetState = (_XInputGetState)GetProcAddress(hinstLib, "XInputGetState");
        ProcXInputGetStateEx = (_XInputGetStateEx)GetProcAddress(hinstLib, (LPCSTR)100);
        ProcXInputGetCapabilitiesEx = (_XInputGetCapabilitiesEx)GetProcAddress(hinstLib, (LPCSTR)108);
        ;
        ProcXInputGetCapabilities = (_XInputGetCapabilities)GetProcAddress(hinstLib, "XInputGetCapabilities");

        // If the function address is valid, call the function.

        if (NULL != ProcXInputGetState && NULL != ProcXInputGetCapabilitiesEx && hasEx)
        {
            TRACE("found procs ex\r\n");
            if (IsWine())
            {
                // Wine adds its devices one at a time once something first asks for them (about 25ms apart), wait for
                // the count to settle so composite devices don't lose interfaces that turned up late
                DWORD start = GetTickCount(), stable_since = start;
                int last = -1;
                while (GetTickCount() - start < 2000 && GetTickCount() - stable_since < 250)
                {
                    int count = 0;
                    for (int i = 0; i < 4; i++)
                    {
                        XINPUT_CAPABILITIES_EX probe;
                        if ((ProcXInputGetCapabilitiesEx)(1, i, 0, &probe) != ERROR_DEVICE_NOT_CONNECTED)
                            count++;
                    }
                    if (count != last)
                    {
                        last = count;
                        stable_since = GetTickCount();
                    }
                    Sleep(20);
                }
                TRACE("Wine has %d xinput devices after %lums\n", last, GetTickCount() - start);
            }
            // SDL knows the bare Wii remote as a gamepad, so it gets an XInput slot ahead of what's plugged into it, and
            // Wine may have its XInput driver on the instrument too. The instruments are read as HID.
            bool hide_wii_remotes = IsWine() && count_wii_instruments() > 0;
            for (int i = 0; i < 4; i++)
            {
                XINPUT_CAPABILITIES_EX caps2;
                if ((ProcXInputGetCapabilitiesEx)(1, i, 0, &caps2) != ERROR_DEVICE_NOT_CONNECTED)
                {
                    if (hide_wii_remotes && is_wii_remote(caps2.VendorId, caps2.ProductId))
                    {
                        TRACE("xinput vid: %04x, pid: %04x is part of a Wii remote with an instrument in it, reading the instrument as HID\n",
                              caps2.VendorId, caps2.ProductId);
                        continue;
                    }
                    if (wine_read_directly(caps2.VendorId, caps2.ProductId))
                    {
                        TRACE("xinput vid: %04x, pid: %04x, reading it as HID instead\n", caps2.VendorId, caps2.ProductId);
                        continue;
                    }
                    TRACE("xinput vid: %04x, pid: %04x, subtype: %02x!\n", caps2.VendorId, caps2.ProductId, caps2.Capabilities.SubType);
                    TRACE("found xinput device, proxying\r\n");
                    int sibling = 0;
                    for (int j = 0; j < dinput.mapped; j++)
                    {
                        if (controllers[j].xinput_index != -1 && controllers[j].caps.vid == caps2.VendorId && controllers[j].caps.pid == caps2.ProductId)
                            sibling++;
                    }
                    controllers[dinput.mapped].xinput_index = i;
                    controllers[dinput.mapped].connected = TRUE;
                    dinput_fill_caps(&controllers[dinput.mapped].caps, MAKELONG(caps2.VendorId, caps2.ProductId), caps2.VersionNumber, NULL, NULL, sibling, NULL);
                    // Wine's XInput calls everything a gamepad, the real subtype is in the XInput vendor descriptor
                    uint8_t descriptor_subtype, descriptor_capabilities;
                    if (caps2.Capabilities.SubType == XINPUT_DEVSUBTYPE_GAMEPAD &&
                             sysfs_read_identity(caps2.VendorId, caps2.ProductId, NULL, sibling, true, &descriptor_subtype, &descriptor_capabilities))
                        caps2.Capabilities.SubType = descriptor_subtype;
                    // fill_caps defaults unknown devices to gamepad, so trust the subtype XInput reported unless it's a plain gamepad
                    if (caps2.Capabilities.SubType != XINPUT_DEVSUBTYPE_GAMEPAD)
                        controllers[dinput.mapped].caps.subtype = caps2.Capabilities.SubType;
                    if (controllers[dinput.mapped].caps.console_type == raphnet_wii || controllers[dinput.mapped].caps.console_type == raphnet_ps2)
                        TRACE("raphnet adapter found via Wine's SDL mapping, enable hidraw for vendor 289b to use it as an instrument\n");
                    if (caps2.Capabilities.SubType == XINPUT_DEVSUBTYPE_GUITAR && override_rb)
                    {
                        TRACE("found RB guitar, proxying as GH guitar\r\n");
                        controllers[dinput.mapped].caps.subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
                    }
                    if (caps2.Capabilities.SubType == XINPUT_DEVSUBTYPE_GUITAR_BASS && override_rb)
                    {
                        TRACE("found RB bass guitar, proxying as GH guitar\r\n");
                        controllers[dinput.mapped].caps.subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
                    }
                    if (caps2.VendorId == 0x1BAD && caps2.ProductId == 0x0719)
                    {
                        TRACE("Found clipper / rb4instrumentmapper, proxying as GH guitar!\n");
                        controllers[dinput.mapped].caps.subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
                    }
                    if (caps2.VendorId == 0x1430 && caps2.ProductId == 0x4734)
                    {
                        TRACE("Found wiitarthing, proxying as GH guitar!\n");
                        controllers[dinput.mapped].caps.subtype = XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE;
                    }
                    dinput.mapped++;
                }
            }
        }
        else if (NULL != ProcXInputGetState && NULL != ProcXInputGetCapabilities)
        {
            TRACE("found procs\r\n");
            for (int i = 0; i < 4; i++)
            {
                XINPUT_CAPABILITIES caps;
                if ((ProcXInputGetCapabilities)(i, 0, &caps) != ERROR_DEVICE_NOT_CONNECTED && caps.SubType == XINPUT_DEVSUBTYPE_GAMEPAD)
                {
                    TRACE("found xinput gamepad, proxying\r\n");
                    controllers[dinput.mapped].xinput_index = i;
                    controllers[dinput.mapped].connected = TRUE;
                    dinput.mapped++;
                }
            }
        }
    }
    else
    {

        TRACE("unable to find xinput1_3\r\n");
    }
    dinput.enabled = TRUE;
    struct hid_device_info *devs;
    hid_init();
    devs = hid_enumerate(0x0, 0x0);
    print_devices_with_descriptor(devs);
    hid_free_enumeration(devs);
    if (IsWine())
        wii_start_tilt();
    hThread = (HANDLE)_beginthreadex(NULL, 0, &dinput_update_all, NULL, 0,
                                     &threadID);
    // Wine has no GIP driver
    if (!IsWine())
        CloseHandle((HANDLE)_beginthreadex(NULL, 0, &gip_update_all, NULL, 0, NULL));
}

void dumb_Init(DWORD version)
{
    // Does nothing
}

void dumb_Cleanup()
{
    if (trace_log_cs_state == 2 && TryEnterCriticalSection(&trace_log_cs))
    {
        if (trace_log_file)
        {
            fclose(trace_log_file);
            trace_log_file = NULL;
        }
        LeaveCriticalSection(&trace_log_cs);
    }
}

static void FixupProxiedXInput(int index, XINPUT_STATE *state)
{
    if (!state)
        return;

    // Check if this is a PlayStation guitar (PS3, PS4, PS5)
    bool is_ps_guitar = (controllers[index].caps.device_type == gh_guitar || controllers[index].caps.device_type == rb_guitar) &&
                        (controllers[index].caps.console_type == ps3 ||
                         controllers[index].caps.console_type == ps4 ||
                         controllers[index].caps.console_type == ps5);

    if (is_ps_guitar)
    {
        // 1. Swap Yellow and Blue frets for RB PS3, PS4, and PS5 guitars:
        // Wine/SDL maps Triangle (North) to XINPUT_GAMEPAD_Y and Square (West) to XINPUT_GAMEPAD_X.
        // PS3 Guitar Hero guitars already have Triangle as Yellow and Square as Blue in their hardware reports,
        // so Wine's mapping is already correct for them.
        // Other PlayStation guitars (Rock Band PS3, PS4, PS5) have Square as Yellow and Triangle as Blue,
        // so they need X and Y swapped.
        bool is_ps3_gh = (controllers[index].caps.device_type == gh_guitar &&
                          controllers[index].caps.console_type == ps3);
        if (!is_ps3_gh)
        {
            WORD buttons = state->Gamepad.wButtons;
            bool x = (buttons & XINPUT_GAMEPAD_X) != 0;
            bool y = (buttons & XINPUT_GAMEPAD_Y) != 0;
            buttons &= ~(XINPUT_GAMEPAD_X | XINPUT_GAMEPAD_Y);
            if (x) buttons |= XINPUT_GAMEPAD_Y;
            if (y) buttons |= XINPUT_GAMEPAD_X;
            state->Gamepad.wButtons = buttons;
        }

        // 2. Tilt handling:
        // - PS3 Rock Band guitars have a digital tilt switch wired to R1 (RIGHT_SHOULDER)
        if (controllers[index].caps.console_type == ps3 && controllers[index].caps.device_type == rb_guitar)
        {
            if (state->Gamepad.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER)
            {
                state->Gamepad.sThumbRY = 32767;
                state->Gamepad.wButtons &= ~XINPUT_GAMEPAD_RIGHT_SHOULDER;
            }
            else
            {
                state->Gamepad.sThumbRY = 0;
            }
        }
        // - PS4/PS5 guitars report analog tilt on ABS_RZ (bRightTrigger: 0..255)
        else if (controllers[index].caps.console_type == ps4 || controllers[index].caps.console_type == ps5)
        {
            state->Gamepad.sThumbRY = ((int32_t)state->Gamepad.bRightTrigger * 32767) / 255;
        }
        // - PS3 Guitar Hero guitars report analog tilt on ABS_RY (sThumbRY), deflecting negatively when tilted up
        else if (is_ps3_gh)
        {
            if (state->Gamepad.sThumbRY < 0)
            {
                int32_t val = -((int32_t)state->Gamepad.sThumbRY) * 3;
                state->Gamepad.sThumbRY = (val > 32767) ? 32767 : (int16_t)val;
            }
            else
            {
                state->Gamepad.sThumbRY = 0;
            }
        }

        // 3. Whammy for PS4/PS5 guitars:
        // hid-sony reports whammy on ABS_Z (bLeftTrigger).
        if ((controllers[index].caps.console_type == ps4 || controllers[index].caps.console_type == ps5) &&
            state->Gamepad.bLeftTrigger > 0)
        {
            state->Gamepad.sThumbRX = ((int32_t)state->Gamepad.bLeftTrigger * 32767) / 255;
        }

        // 4. Solo frets on PS3 Rock Band guitars (L2 / bLeftTrigger):
        if (controllers[index].caps.console_type == ps3 &&
            controllers[index].caps.device_type == rb_guitar &&
            state->Gamepad.bLeftTrigger > 128)
        {
            state->Gamepad.wButtons |= XINPUT_GAMEPAD_LEFT_THUMB;
        }
    }
}

DWORD dumb_XInputGetStateEx(DWORD index, XINPUT_STATE *state, DWORD caller_version)
{
    // TRACE("dumb_XInputGetStateEx (%u %p)\n", index, state_ex);

    if (!initialized)
    {
        DPRINT("Force-enabling dumb XInput\n");
        dumb_XInputEnable(TRUE);
    }

    if (index >= XUSER_MAX_COUNT)
        return ERROR_BAD_ARGUMENTS;
    if (!controllers[index].connected)
    {
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    if (controllers[index].xinput_index != -1)
    {
        int ret;
        if (ProcXInputGetStateEx)
            ret = (ProcXInputGetStateEx)(controllers[index].xinput_index, state);
        else if (ProcXInputGetState)
            ret = (ProcXInputGetState)(controllers[index].xinput_index, state);
        else
            ret = ERROR_DEVICE_NOT_CONNECTED;

        if (ret == ERROR_DEVICE_NOT_CONNECTED)
        {
            controllers[index].connected = false;
            return ret;
        }
        if (ret == ERROR_SUCCESS)
        {
            FixupProxiedXInput(index, state);
        }
        return ret;
    }

    if (controllers[index].caps.ps2needschecking)
    {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    *state = controllers[index].state;

    return ERROR_SUCCESS;
}

/* ============================ Dll Functions =============================== */

DWORD dumb_XInputGetState(DWORD index, XINPUT_STATE *state, DWORD caller_version)
{
    if (!initialized)
    {
        DPRINT("Force-enabling dumb XInput\n");
        dumb_XInputEnable(TRUE);
    }

    if (index >= XUSER_MAX_COUNT)
        return ERROR_BAD_ARGUMENTS;
    if (!controllers[index].connected)
    {
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    if (controllers[index].xinput_index != -1)
    {
        int ret;
        if (ProcXInputGetState)
            ret = (ProcXInputGetState)(controllers[index].xinput_index, state);
        else if (ProcXInputGetStateEx)
            ret = (ProcXInputGetStateEx)(controllers[index].xinput_index, state);
        else
            ret = ERROR_DEVICE_NOT_CONNECTED;

        if (ret == ERROR_DEVICE_NOT_CONNECTED)
        {
            controllers[index].connected = false;
            return ret;
        }
        if (ret == ERROR_SUCCESS)
        {
            FixupProxiedXInput(index, state);
            state->Gamepad.wButtons &= ~XINPUT_GAMEPAD_GUIDE;
        }
        return ret;
    }

    DWORD ret;

    // TRACE("dumb_XInputGetState: %d\n", index);

    ret = dumb_XInputGetStateEx(index, state, caller_version);
    if (ret != ERROR_SUCCESS)
        return ret;

    state->Gamepad.wButtons &= ~XINPUT_GAMEPAD_GUIDE;

    return ERROR_SUCCESS;
}

DWORD dumb_XInputSetState(DWORD index, XINPUT_VIBRATION *vibration, DWORD caller_version)
{
    TRACE("dumb_XInputSetState (%u %p)\n", index, vibration);

    if (index >= XUSER_MAX_COUNT)
        return ERROR_BAD_ARGUMENTS;
    if (!controllers[index].connected)
        return ERROR_DEVICE_NOT_CONNECTED;

    /* Check if we really have to do all the process */
    if (!controllers[index].vibration_dirty &&
        !memcmp(&controllers[index].vibration, vibration, sizeof(*vibration)))
        return ERROR_SUCCESS;

    controllers[index].vibration = *vibration;
    controllers[index].vibration_dirty = !dinput.enabled;

    if (dinput.enabled && controllers[index].caps.jedi)
    {
        int power;
        /* FIXME: we can't set the speed of each motor so do an average */
        power = DI_FFNOMINALMAX * (vibration->wLeftMotorSpeed + vibration->wRightMotorSpeed) / 2 / 0xFFFF;

        TRACE("Vibration left/right speed %d/%d translated to %d\n\n",
              vibration->wLeftMotorSpeed, vibration->wRightMotorSpeed, power);
        // dinput_send_effect(index, power);
    }

    return ERROR_SUCCESS;
}

void dumb_XInputEnable(BOOL enable)
{
    /* Setting to false will stop messages from XInputSetState being sent
    to the controllers. Setting to true will send the last vibration
    value (sent to XInputSetState) to the controller and allow messages to
    be sent */
    TRACE("dumb_XInputEnable (%d)\n", enable);
    dinput_start();

    dinput.enabled = enable;
    if (enable)
    {
        int i;
        /* Apply the last vibration status that was sent to the controller
         * while xinput was disabled. */
        for (i = 0; i < sizeof(controllers) / sizeof(*controllers); i++)
        {
            if (controllers[i].connected && controllers[i].vibration_dirty)
                XInputSetState(i, &controllers[i].vibration);
        }
    }
}

/* Not defined anywhere ??? */
#define XINPUT_CAPS_FFB_SUPPORTED 0x0001
#define XINPUT_CAPS_WIRELESS 0x0002
#define XINPUT_CAPS_NO_NAVIGATION 0x0010

DWORD dumb_XInputGetCapabilities(DWORD index, DWORD flags,
                                 XINPUT_CAPABILITIES *capabilities, DWORD caller_version)
{
    TRACE("dumb_XInputGetCapabilities (%u %d %p)\n", index, flags, capabilities);
    if (!initialized)
        dumb_XInputEnable(TRUE);

    if (index >= XUSER_MAX_COUNT || !capabilities)
        return ERROR_BAD_ARGUMENTS;
    if (!controllers[index].connected)
        return ERROR_DEVICE_NOT_CONNECTED;

    if (controllers[index].xinput_index != -1)
    {
        int ret = (ProcXInputGetCapabilities)(controllers[index].xinput_index, flags, capabilities);
        capabilities->SubType = controllers[index].caps.subtype;
        if (controllers[index].caps.device_type == rb_drum)
            capabilities->Flags |= XINPUT_CAPS_FFB_SUPPORTED;
        if (controllers[index].caps.device_type == live_guitar)
            capabilities->Flags |= XINPUT_CAPS_NO_NAVIGATION;
        if (ret == ERROR_DEVICE_NOT_CONNECTED)
        {
            controllers[index].connected = false;
        }
        return ret;
    }

    if (controllers[index].caps.ps2needschecking)
        return ERROR_DEVICE_NOT_CONNECTED;

    memset(capabilities, 0, sizeof(*capabilities));
    capabilities->Type = XINPUT_DEVTYPE_GAMEPAD;
    capabilities->SubType = controllers[index].caps.subtype;

    bool is_gamepad = controllers[index].caps.subtype == XINPUT_DEVSUBTYPE_GAMEPAD;
    if (is_gamepad || controllers[index].caps.jedi || controllers[index].caps.device_type == rb_drum)
        capabilities->Flags |= XINPUT_CAPS_FFB_SUPPORTED;
    if (!controllers[index].caps.pov || controllers[index].caps.device_type == live_guitar)
        capabilities->Flags |= XINPUT_CAPS_NO_NAVIGATION;

    // XInputGetCapabilities reports bitmasks of supported controls rather than live controller state
    capabilities->Gamepad.wButtons = 0xF3FF;
    capabilities->Gamepad.sThumbLX = (SHORT)0xFFC0;
    capabilities->Gamepad.sThumbLY = (SHORT)0xFFC0;
    capabilities->Gamepad.sThumbRX = (SHORT)0xFFC0;
    capabilities->Gamepad.sThumbRY = (SHORT)0xFFC0;
    if (is_gamepad)
    {
        capabilities->Gamepad.bLeftTrigger = 0xFF;
        capabilities->Gamepad.bRightTrigger = 0xFF;
        capabilities->Vibration.wLeftMotorSpeed = 0xFF;
        capabilities->Vibration.wRightMotorSpeed = 0xFF;
    }
    else if (controllers[index].caps.device_type == rb_guitar)
    {
        capabilities->Gamepad.bLeftTrigger = 0xFF;
    }
    TRACE("dumb_XInputGetCapabilities (%d)\n", capabilities->SubType);

    return ERROR_SUCCESS;
}

DWORD dumb_XInputGetDSoundAudioDeviceGuids(DWORD dwUserIndex, GUID *pDSoundRenderGuid,
                                           GUID *pDSoundCaptureGuid, DWORD caller_version)
{
    TRACE("dumb_XInputGetDSoundAudioDeviceGuids");
    if (dwUserIndex > 3)
        return ERROR_DEVICE_NOT_CONNECTED;
    *pDSoundRenderGuid = GUID_NULL;
    *pDSoundCaptureGuid = GUID_NULL;
    return ERROR_SUCCESS;
}

DWORD dumb_XInputGetKeystroke(DWORD dwUserIndex, DWORD dwReserved,
                              PXINPUT_KEYSTROKE pKeystroke, DWORD caller_version)
{
    FIXME("(index %u, reserved %u, keystroke %p) Stub!\n", dwUserIndex,
          dwReserved, pKeystroke);
    if (dwUserIndex > 3)
        return ERROR_DEVICE_NOT_CONNECTED;
    return ERROR_EMPTY;
}

DWORD dumb_XInputGetBatteryInformation(DWORD dwUserIndex, BYTE devType,
                                       XINPUT_BATTERY_INFORMATION *pBatteryInformation, DWORD caller_version)
{
    TRACE("dumb_XInputGetBatteryInformation");
    pBatteryInformation->BatteryLevel = BATTERY_LEVEL_FULL;
    pBatteryInformation->BatteryType = BATTERY_TYPE_WIRED;
    return ERROR_SUCCESS;
}

DWORD dumb_XInputGetAudioDeviceIds(DWORD dwUserIndex, LPWSTR pRenderDeviceId,
                                   UINT *pRenderCount, LPWSTR pCaptureDeviceId,
                                   UINT *pCaptureCount, DWORD caller_version)
{
    TRACE("dumb_XInputGetAudioDeviceIds");
    return ERROR_DEVICE_NOT_CONNECTED;
}
