#include "../dumbxinputemu/dinput_input.c"
#include <assert.h>

static void write_i32_le(uint8_t *dst, int32_t v)
{
    memcpy(dst, &v, sizeof(v));
}

static void write_i16_le(uint8_t *dst, int16_t v)
{
    memcpy(dst, &v, sizeof(v));
}

int main(void)
{
    // 1. Proton 9/10 Wii Guitar descriptor: 4 x 32-bit axes, 9 buttons, 0 hats,
    //    plus hid_device_add_haptics trigger collections (Z=0x32, Rz=0x35) that must NOT be counted as axes
    const uint8_t proton_wii_guitar_desc[] = {
        0x05, 0x01,       // Usage Page (Generic Desktop)
        0x09, 0x04,       // Usage (Joystick)
        0xA1, 0x01,       // Collection (Application)
        0x05, 0x01,       //   Usage Page (Generic Desktop)
        0x09, 0x04,       //   Usage (Joystick)
        0xA1, 0x00,       //   Collection (Physical)
        0x85, 0x01,       //     Report ID (1)
        // Axis 0: X (32-bit)
        0x05, 0x01, 0xA1, 0x00, 0x09, 0x30,
        0x17, 0x00, 0x80, 0xFF, 0xFF, 0x27, 0xFF, 0x7F, 0x00, 0x00,
        0x75, 0x20, 0x95, 0x01, 0x81, 0x02, 0xC0,
        // Axis 1: Y (32-bit)
        0x05, 0x01, 0xA1, 0x00, 0x09, 0x31,
        0x17, 0x00, 0x80, 0xFF, 0xFF, 0x27, 0xFF, 0x7F, 0x00, 0x00,
        0x75, 0x20, 0x95, 0x01, 0x81, 0x02, 0xC0,
        // Axis 2: Z / touchbar (32-bit)
        0x05, 0x01, 0xA1, 0x00, 0x09, 0x32,
        0x17, 0x00, 0x80, 0xFF, 0xFF, 0x27, 0xFF, 0x7F, 0x00, 0x00,
        0x75, 0x20, 0x95, 0x01, 0x81, 0x02, 0xC0,
        // Axis 3: Rx / whammy (32-bit)
        0x05, 0x01, 0xA1, 0x00, 0x09, 0x33,
        0x17, 0x00, 0x80, 0xFF, 0xFF, 0x27, 0xFF, 0x7F, 0x00, 0x00,
        0x75, 0x20, 0x95, 0x01, 0x81, 0x02, 0xC0,
        // 9 buttons + 7 padding bits
        0x05, 0x09, 0x19, 0x01, 0x29, 0x09,
        0x15, 0x00, 0x25, 0x01, 0x95, 0x09, 0x75, 0x01, 0x81, 0x02,
        0x95, 0x07, 0x75, 0x01, 0x81, 0x03,
        0xC0,             //   End Collection (Physical)
        // Haptic trigger collections (Z and Rz on Collection, Output/Feature reports)
        0x05, 0x01, 0x09, 0x32, 0xA1, 0x00,
        0x05, 0x0E, 0x09, 0x01, 0xA1, 0x02,
        0x85, 0x02, 0x09, 0x23, 0x75, 0x10, 0x95, 0x01, 0x91, 0x02,
        0xC0, 0xC0,
        0x05, 0x01, 0x09, 0x35, 0xA1, 0x00,
        0x05, 0x0E, 0x09, 0x01, 0xA1, 0x02,
        0x85, 0x02, 0x09, 0x23, 0x75, 0x10, 0x95, 0x01, 0x91, 0x02,
        0xC0, 0xC0,
        0xC0,             // End Collection (Application)
    };

    struct ControllerMap ctrl = {0};
    ctrl.caps.console_type = wii_linux;
    ctrl.caps.device_type = gh_guitar;
    ctrl.wii_tilt = 20000;

    parse_wine_sdl_descriptor_bytes(proton_wii_guitar_desc, sizeof(proton_wii_guitar_desc),
                                    &ctrl.caps.axes, &ctrl.caps.axis_bytes, &ctrl.caps.buttons,
                                    &ctrl.caps.hats, &ctrl.caps.pov, &ctrl.caps.input_report_id);
    assert(ctrl.caps.axes == 4);
    assert(ctrl.caps.axis_bytes == 4);
    assert(ctrl.caps.buttons == 9);
    assert(ctrl.caps.hats == 0);
    assert(ctrl.caps.pov == FALSE);
    assert(ctrl.caps.input_report_id == 1);

    // Build a 19-byte Proton report:
    // stick_x = -20000 (left), stick_y = 0, touchbar = untouched (0x0F -> -1058), whammy = half (raw 5 -> -10923)
    // buttons: minus (0), plus (1), strum down (3), green (4), orange (8)
    uint8_t proton_report[19] = {0};
    proton_report[0] = 1;
    write_i32_le(proton_report + 1, -20000);
    write_i32_le(proton_report + 5, 0);
    write_i32_le(proton_report + 9, -1058);
    write_i32_le(proton_report + 13, -10923);
    uint16_t btns = (1 << 0) | (1 << 1) | (1 << 3) | (1 << 4) | (1 << 8);
    proton_report[17] = btns & 0xFF;
    proton_report[18] = (btns >> 8) & 0xFF;

    XINPUT_GAMEPAD gp = {0};
    assert(wii_linux_update(&ctrl, proton_report, sizeof(proton_report), &gp));
    assert(gp.wButtons == (XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_START | XINPUT_GAMEPAD_DPAD_LEFT |
                           XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_LEFT_SHOULDER));
    assert(gp.sThumbLX == 0);
    assert(gp.sThumbRX == 0); // 5 * 65534 / 10 - 32767 = 0
    assert(gp.sThumbRY == 20000);

    // Wrong report ID must return false
    proton_report[0] = 2;
    memset(&gp, 0, sizeof(gp));
    assert(!wii_linux_update(&ctrl, proton_report, sizeof(proton_report), &gp));

    // 2. Upstream Wine 16-bit Wii Guitar descriptor
    const uint8_t wine_wii_guitar_desc[] = {
        0x05, 0x01, 0x09, 0x04, 0xA1, 0x01,
        0x85, 0x01,
        0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x33,
        0x75, 0x10, 0x95, 0x04, 0x81, 0x02,
        0x05, 0x09, 0x19, 0x01, 0x29, 0x09,
        0x75, 0x01, 0x95, 0x09, 0x81, 0x02,
        0x75, 0x01, 0x95, 0x07, 0x81, 0x03,
        0xC0,
    };
    parse_wine_sdl_descriptor_bytes(wine_wii_guitar_desc, sizeof(wine_wii_guitar_desc),
                                    &ctrl.caps.axes, &ctrl.caps.axis_bytes, &ctrl.caps.buttons,
                                    &ctrl.caps.hats, &ctrl.caps.pov, &ctrl.caps.input_report_id);
    assert(ctrl.caps.axes == 4);
    assert(ctrl.caps.axis_bytes == 2);
    assert(ctrl.caps.buttons == 9);
    assert(ctrl.caps.hats == 0);
    assert(ctrl.caps.input_report_id == 1);

    uint8_t wine_report[11] = {0};
    wine_report[0] = 1;
    write_i16_le(wine_report + 1, 25000);  // stick right
    write_i16_le(wine_report + 3, 0);
    write_i16_le(wine_report + 5, -32768); // touchbar green (raw 0 -> 0x9495)
    write_i16_le(wine_report + 7, 32767);  // whammy max (raw 15 -> clamped 32767)
    uint16_t wine_btns = (1 << 2) | (1 << 5) | (1 << 6) | (1 << 7); // strum up, R, Y, B
    wine_report[9] = wine_btns & 0xFF;
    wine_report[10] = (wine_btns >> 8) & 0xFF;

    memset(&gp, 0, sizeof(gp));
    assert(wii_linux_update(&ctrl, wine_report, sizeof(wine_report), &gp));
    assert(gp.wButtons == (XINPUT_GAMEPAD_DPAD_RIGHT | XINPUT_GAMEPAD_DPAD_UP |
                           XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_Y | XINPUT_GAMEPAD_X));
    assert(gp.sThumbLX == (int16_t)0x9495);
    assert(gp.sThumbRX == 32767);

    // 3. Proton Wii Drums descriptor: 2 x 32-bit axes, single hatswitch item with Report Count = 4, 2 buttons
    const uint8_t proton_wii_drums_desc[] = {
        0x05, 0x01, 0x09, 0x04, 0xA1, 0x01,
        0x85, 0x01,
        0x05, 0x01, 0x09, 0x30, 0x75, 0x20, 0x95, 0x01, 0x81, 0x02,
        0x05, 0x01, 0x09, 0x31, 0x75, 0x20, 0x95, 0x01, 0x81, 0x02,
        0x05, 0x01, 0x09, 0x39, 0x15, 0x01, 0x25, 0x08, 0x75, 0x04, 0x95, 0x04, 0x81, 0x42,
        0x05, 0x09, 0x19, 0x01, 0x29, 0x02, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
        0xC0,
    };
    struct ControllerMap drums = {0};
    drums.caps.console_type = wii_linux;
    drums.caps.device_type = gh_drum;
    parse_wine_sdl_descriptor_bytes(proton_wii_drums_desc, sizeof(proton_wii_drums_desc),
                                    &drums.caps.axes, &drums.caps.axis_bytes, &drums.caps.buttons,
                                    &drums.caps.hats, &drums.caps.pov, &drums.caps.input_report_id);
    assert(drums.caps.axes == 2);
    assert(drums.caps.axis_bytes == 4);
    assert(drums.caps.hats == 4);
    assert(drums.caps.pov == TRUE);
    assert(drums.caps.buttons == 2);

    // 1 + 2*4 + 2 (4 hats) + 1 (2 buttons) = 12 bytes
    uint8_t drum_report[12] = {0};
    drum_report[0] = 1;
    write_i32_le(drum_report + 1, 0);
    write_i32_le(drum_report + 5, 20000); // stick up
    drum_report[9] = 0x3 | (0x3 << 4);    // hat0=right (red), hat1=right (green)
    drum_report[10] = 0x5 | (0x3 << 4);   // hat2=down (orange/RB), hat3=right (kick/LB)
    drum_report[11] = 0x02;               // plus (start)

    memset(&gp, 0, sizeof(gp));
    assert(wii_linux_update(&drums, drum_report, sizeof(drum_report), &gp));
    assert(gp.wButtons == (XINPUT_GAMEPAD_START | XINPUT_GAMEPAD_DPAD_UP |
                           XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_A |
                           XINPUT_GAMEPAD_RIGHT_SHOULDER | XINPUT_GAMEPAD_LEFT_SHOULDER));

    // 4. Wii accelerometer 16-byte compat events (32-bit Wine/Proton) and tilt orientation
    uint8_t ev16[16 * 3] = {0}; // 48 bytes (divisible by both 16 and 24!)
    uint32_t sec = 1796154757u, usec = 123456u;
    uint16_t ev_abs = 3, ev_syn = 0, abs_rx = 3, abs_ry = 4, abs_rz = 5, syn_rep = 0;
    int32_t val;
    // Event 0: ABS_RX = 34 (tilted ~70 deg up: x=34, y=-94, z=0)
    memcpy(ev16 + 0, &sec, 4); memcpy(ev16 + 4, &usec, 4);
    memcpy(ev16 + 8, &ev_abs, 2); memcpy(ev16 + 10, &abs_rx, 2);
    val = 34; memcpy(ev16 + 12, &val, 4);
    // Event 1: ABS_RY = -94
    memcpy(ev16 + 16, &sec, 4); memcpy(ev16 + 20, &usec, 4);
    memcpy(ev16 + 24, &ev_abs, 2); memcpy(ev16 + 26, &abs_ry, 2);
    val = -94; memcpy(ev16 + 28, &val, 4);
    // Event 2: SYN_REPORT
    memcpy(ev16 + 32, &sec, 4); memcpy(ev16 + 36, &usec, 4);
    memcpy(ev16 + 40, &ev_syn, 2); memcpy(ev16 + 42, &syn_rep, 2);

    int ax = 0, ay = 0, az = 0;
    DWORD stride = 0;
    assert(wii_accel_parse_events(ev16, sizeof(ev16), &stride, &ax, &ay, &az) == 16);
    assert(stride == 16 && ax == 34 && ay == -94 && az == 0);
    assert(wii_accel_tilt(ax, ay, az) == 32767);

    // 5. Wii accelerometer 24-byte events (64-bit / WoW64 Wine/Proton)
    uint8_t ev24[24 * 4] = {0};
    uint64_t sec64 = 1796154757ull, usec64 = 654321ull;
    // Held flat against chest (right-handed): x=100, y=0, z=0 -> tilt=0
    memcpy(ev24 + 0, &sec64, 8); memcpy(ev24 + 8, &usec64, 8);
    memcpy(ev24 + 16, &ev_abs, 2); memcpy(ev24 + 18, &abs_rx, 2);
    val = 100; memcpy(ev24 + 20, &val, 4);
    memcpy(ev24 + 24, &sec64, 8); memcpy(ev24 + 32, &usec64, 8);
    memcpy(ev24 + 40, &ev_abs, 2); memcpy(ev24 + 42, &abs_ry, 2);
    val = 0; memcpy(ev24 + 44, &val, 4);
    memcpy(ev24 + 48, &sec64, 8); memcpy(ev24 + 56, &usec64, 8);
    memcpy(ev24 + 64, &ev_abs, 2); memcpy(ev24 + 66, &abs_rz, 2);
    val = 0; memcpy(ev24 + 68, &val, 4);
    memcpy(ev24 + 72, &sec64, 8); memcpy(ev24 + 80, &usec64, 8);
    memcpy(ev24 + 88, &ev_syn, 2); memcpy(ev24 + 90, &syn_rep, 2);

    ax = ay = az = 0;
    stride = 0;
    assert(wii_accel_parse_events(ev24, sizeof(ev24), &stride, &ax, &ay, &az) == 24);
    assert(stride == 24 && ax == 100 && ay == 0 && az == 0);
    assert(wii_accel_tilt(ax, ay, az) == 0);

    // Other orientations: left-handed flat, flat on table, neck down, neck straight up
    assert(wii_accel_tilt(-100, 0, 0) == 0);
    assert(wii_accel_tilt(0, 0, 100) == 0);
    assert(wii_accel_tilt(0, 100, 0) == 0);
    assert(wii_accel_tilt(0, -100, 0) == 32767);
    assert(wii_accel_tilt(50, -87, 0) > 27000); // ~60 degrees

    // 6. Raphnet config interface lookup regardless of Windows SetupAPI enumeration order
    struct hid_device_info raph_cfg_a = {
        .path = "\\\\?\\HID#VID_289B&PID_0080&MI_01#cfgA#{guid}",
        .vendor_id = 0x289b, .product_id = 0x0080,
        .serial_number = L"400978", .interface_number = 1,
        .usage_page = 0xFF00, .usage = 0x01,
    };
    struct hid_device_info unrelated = {
        .path = "\\\\?\\HID#VID_046D&PID_C52B#mouse#{guid}",
        .vendor_id = 0x046d, .product_id = 0xc52b,
        .serial_number = L"", .interface_number = 0,
        .usage_page = 0x01, .usage = 0x02,
    };
    struct hid_device_info raph_cfg_b = {
        .path = "\\\\?\\HID#VID_289B&PID_0080&MI_01#cfgB#{guid}",
        .vendor_id = 0x289b, .product_id = 0x0080,
        .serial_number = L"999999", .interface_number = 1,
        .usage_page = 0xFF00, .usage = 0x01,
    };
    struct hid_device_info raph_pad_a = {
        .path = "\\\\?\\HID#VID_289B&PID_0080&MI_00#padA#{guid}",
        .vendor_id = 0x289b, .product_id = 0x0080,
        .serial_number = L"400978", .interface_number = 0,
        .usage_page = 0x01, .usage = 0x05,
    };
    // Config appears BEFORE gamepad and gamepad is last (cur_dev->next == NULL)
    raph_cfg_a.next = &unrelated;
    unrelated.next = &raph_cfg_b;
    raph_cfg_b.next = &raph_pad_a;
    raph_pad_a.next = NULL;
    enumeration_head = &raph_cfg_a;

    const char *cfg_path = raphnet_find_config_path(&raph_pad_a);
    assert(cfg_path && strcmp(cfg_path, raph_cfg_a.path) == 0);

    // 7. Wine detection via ntdll!wine_get_version (this test runs under Wine)
    assert(IsWine());

    puts("Wii / Wine SDL descriptor and report parsing tests passed");
    return 0;
}
