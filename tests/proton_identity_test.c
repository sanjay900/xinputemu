#include "../dumbxinputemu/dinput_input.c"
#include <assert.h>

int main(void)
{
    struct hid_device_info pad0 = {
        .path = "\\\\?\\HID#VID_1209&PID_2883&MI_00#39028&00000000000028831209&0&0&0#{guid}",
        .vendor_id = 0x1209, .product_id = 0x2883,
        .serial_number = L"00000000000028831209",
        .manufacturer_string = L"Maker A", .product_string = L"Guitar A",
        .usage_page = 1, .usage = 5,
    };
    struct hid_device_info pad1 = {
        .path = "\\\\?\\HID#VID_1209&PID_2883&MI_00#39028&00010000000028831209&0&1&0#{guid}",
        .vendor_id = 0x1209, .product_id = 0x2883,
        .serial_number = L"00010000000028831209",
        .manufacturer_string = L"Maker B", .product_string = L"Guitar B",
        .usage_page = 1, .usage = 5,
    };
    struct hid_device_info config0 = {
        .path = "\\\\?\\HID#VID_1209&PID_2883&MI_01#39028&SERIALA&0&0&0#{guid}",
        .vendor_id = 0x1209, .product_id = 0x2883,
        .serial_number = L"SERIALA",
        .manufacturer_string = L"Maker A", .product_string = L"Guitar A",
        .usage_page = 0xff00, .usage = 1,
    };
    struct hid_device_info config1 = {
        .path = "\\\\?\\HID#VID_1209&PID_2883&MI_01#39028&SERIALB&0&1&0#{guid}",
        .vendor_id = 0x1209, .product_id = 0x2883,
        .serial_number = L"SERIALB",
        .manufacturer_string = L"Maker B", .product_string = L"Guitar B",
        .usage_page = 0xff00, .usage = 1,
    };

    pad0.next = &pad1;
    pad1.next = &config1;
    config1.next = &config0;
    enumeration_head = &pad0;
    struct proton_interface_identity identity;
    assert(proton_interface_identity(&pad0, &identity) && identity.synthetic_serial);
    assert(proton_interface_identity(&config0, &identity) && !identity.synthetic_serial);
    const wchar_t *match0 = proton_santroller_fallback_serial(&pad0);
    const wchar_t *match1 = proton_santroller_fallback_serial(&pad1);
    assert(match0 && wcscmp(match0, L"SERIALA") == 0);
    assert(match1 && wcscmp(match1, L"SERIALB") == 0);

    config0.product_string = L"Wrong guitar";
    assert(proton_santroller_fallback_serial(&pad0) == NULL);
    config0.product_string = L"Guitar A";

    struct hid_device_info duplicate = config0;
    config0.next = &duplicate;
    assert(proton_santroller_fallback_serial(&pad0) == NULL);
    config0.next = NULL;

    struct hid_device_info duplicate_pad = pad0;
    duplicate_pad.next = pad0.next;
    pad0.next = &duplicate_pad;
    assert(proton_santroller_fallback_serial(&pad0) == NULL);
    pad0.next = &pad1;

    char *synthetic_path = pad0.path;
    pad0.path = "\\\\?\\HID#VID_1209&PID_2883&MI_00#39028&real-serial&0&0&0#{guid}";
    pad0.serial_number = L"real-serial";
    assert(proton_santroller_fallback_serial(&pad0) == NULL);
    pad0.path = synthetic_path;
    pad0.serial_number = L"00000000000028831209";
    config0.serial_number = L"different-serial";
    assert(proton_santroller_fallback_serial(&pad0) == NULL);

    puts("Proton interface matching tests passed");
    return 0;
}
