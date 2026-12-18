// SPDX-License-Identifier: GPL-2.0-or-later
// Publishes a Generic Desktop Game Pad collection with the input layout of the
// Xbox Wireless Controller model 1708 on BLE firmware (045e:0b20). The daemon
// submits the report ID and payload together. Also routes Capture, Home and C
// (pad, BigSurf Ace or nowhere) and counts the presses it sends to Ace.

#include "BTSwitch2HID.h"

#include <ctype.h>
#include <string.h>

// Input report 1 of the model 1708 BLE firmware, re-encoded more compactly
// (Push/Pop, no repeated globals) with the same fields at the same offsets:
//   bytes 1-8   X, Y, Z, Rz, 16 bits each, 0-65535
//   bytes 9-12  Brake, Accelerator (Simulation page), 10 bits + 6 padding each
//   byte 13     hat switch, 1 = north to 8 = northwest, 0 = released
//   bytes 14-15 Buttons 1-15, 1 bit each, 1 padding bit
//   byte 16     padding
// The controller's own descriptor, as hid-generic reads it from firmware
// 5.11.3116.0 (xpadneo issue 314), is byte-identical to the Xbox Series model
// 1914 (045e:0b13) descriptor in xpadneo docs/descriptors/xbxs.md. Linux
// parses it unchanged: hid-microsoft only adds force feedback for both models.
// Two deliberate differences from the controller's descriptor:
//   - Byte 16 bit 0 is a Consumer Record (0x0c/0xb2) field there, although
//     the 1708 has no Share button; here byte 16 is all padding, so no client
//     sees a Record or Share input on this pad.
//   - Output report 3 (rumble) is not declared; the daemon has no rumble path.
// Do not move to 0x0b13 or declare Record again. macOS GameController
// (+[_GCMicrosoftXboxControllerProfile
// logicalDevice:makeControllerInputDescriptionWithIdentifier:bindings:],
// macOS 27.0.1 26A434) adds a Share button only for 0x0b12, 0x0b13 and
// 0x0b23. With a Share button, gamecontrollerd enables the Share system
// gestures, GameController clients such as Chrome start ReplayKit clip
// buffering, and replayd records the game window at 60 fps. Its encoder runs
// in VTEncoderXPCService, where BigSurf's hardware encoder is not registered,
// so Apple's software H.264 encoder falls behind on a 3340x2286 window and
// the queued frames exhausted memory (WindowServer at 29 GB, macOS 26 on the
// Surface, xCloud in Chrome).
// Chrome selects MapperXboxBluetooth for 0x0b20, which reads the same button
// and axis indexes as the Series mapper without the Share button.
// https://github.com/chromium/chromium/blob/dc7cf7323f21fa0c7ba144a433089d41f8bab04d/device/gamepad/gamepad_standard_mappings_mac.mm
// https://github.com/atar-axis/xpadneo/blob/75158dd141051af1fc7c74795a2f1b6dbcc07a59/docs/descriptors/xbxs.md
// https://github.com/atar-axis/xpadneo/issues/314
const uint8_t bt_switch2_hid_descriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x85, BT_SWITCH2_HID_REPORT_ID,
    0x15, 0x00, 0x27, 0xff, 0xff, 0x00, 0x00,              // Stick range 0 to 65535
    0x75, 0x10, 0x95, 0x02,
    0x09, 0x01, 0xa1, 0x00, 0x09, 0x30, 0x09, 0x31, 0x81, 0x02, 0xc0,
    0x09, 0x01, 0xa1, 0x00, 0x09, 0x32, 0x09, 0x35, 0x81, 0x02, 0xc0,
    0x05, 0x02, 0x09, 0xc5, 0x26, 0xff, 0x03,              // LT / Brake
    0x95, 0x01, 0x75, 0x0a, 0x81, 0x02, 0x75, 0x06, 0x81, 0x03,
    0x09, 0xc4, 0x75, 0x0a, 0x81, 0x02, 0x75, 0x06, 0x81, 0x03, // RT / Accelerator
    0x05, 0x01, 0x09, 0x39, 0x15, 0x01, 0x25, 0x08,        // 1 is north, 8 is northwest
    0xa4, 0x35, 0x00, 0x46, 0x3b, 0x01, 0x65, 0x14,        // 0 to 315 degrees
    0x75, 0x04, 0x81, 0x42, 0x81, 0x03, 0xb4,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x0f, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x0f, 0x81, 0x02, 0x95, 0x01, 0x81, 0x03,
    0x75, 0x08, 0x81, 0x03, 0xc0                           // Byte 16 padding
};
const size_t bt_switch2_hid_descriptor_size = sizeof(bt_switch2_hid_descriptor);

static void write16(uint8_t *out, uint16_t value) {
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
}

static int16_t invert_y(int16_t axis) {
    if (axis == INT16_MIN)
        return INT16_MAX;
    if (axis == INT16_MAX)
        return INT16_MIN;
    return (int16_t)-axis;
}

static uint8_t hat_value(uint32_t buttons) {
    // Opposite directions on one axis cancel, leaving the other axis intact.
    static const uint8_t hats[3][3] = {{8, 1, 2}, {7, 0, 3}, {6, 5, 4}};
    int horizontal = !!(buttons & BT_SWITCH2_RIGHT) - !!(buttons & BT_SWITCH2_LEFT);
    int vertical = !!(buttons & BT_SWITCH2_DOWN) - !!(buttons & BT_SWITCH2_UP);
    return hats[vertical + 1][horizontal + 1];
}

static uint16_t hid_axis(int16_t value) {
    return (uint16_t)((int32_t)value - INT16_MIN);
}

static unsigned grip_button_bit(BTSwitch2GripMapping mapping, unsigned raw_bit) {
    // Remapped targets use Xbox HID button bit positions regardless of face
    // layout so A/B/LB/RB/L3/R3 match the virtual Xbox descriptor.
    switch (mapping) {
    case BT_SWITCH2_GRIP_A: return 0;
    case BT_SWITCH2_GRIP_B: return 1;
    case BT_SWITCH2_GRIP_LB: return 6;
    case BT_SWITCH2_GRIP_RB: return 7;
    case BT_SWITCH2_GRIP_L3: return 13;
    case BT_SWITCH2_GRIP_R3: return 14;
    case BT_SWITCH2_GRIP_NONE:
    default:
        return raw_bit;
    }
}

void bt_switch2_encode_hid_report(const BTSwitch2Input *input, const BTSwitch2Calibration *calibration,
                                  const BTSwitch2MappingConfig *config,
                                  uint8_t out[BT_SWITCH2_HID_REPORT_SIZE]) {
    static const BTSwitch2MappingConfig default_config = {
        .layout = BT_SWITCH2_XBOX_LAYOUT,
        .deadzone = BT_SWITCH2_DEFAULT_DEADZONE,
        .gl_mapping = BT_SWITCH2_GRIP_NONE,
        .gr_mapping = BT_SWITCH2_GRIP_NONE,
        .routes = {BT_SWITCH2_ROUTE_ACE, BT_SWITCH2_ROUTE_PAD, BT_SWITCH2_ROUTE_PAD}
    };
    const BTSwitch2MappingConfig *effective = config ? config : &default_config;
    static const uint32_t xbox_faces[] = {BT_SWITCH2_B, BT_SWITCH2_A, BT_SWITCH2_Y, BT_SWITCH2_X};
    static const uint32_t nintendo_faces[] = {BT_SWITCH2_A, BT_SWITCH2_B, BT_SWITCH2_X, BT_SWITCH2_Y};
    static const unsigned face_bits[] = {0, 1, 3, 4};
    // GL (bit 2), GR (bit 5) and C (bit 8) use otherwise spare Button usages.
    // GL and GR are applied below so grip remapping replaces their raw bits.
    // Nintendo Capture is not reported: the only Xbox control it could be is
    // Record/Share, which the descriptor leaves out (see its comment).
    static const uint32_t other_buttons[15] = {
        [6] = BT_SWITCH2_L, [7] = BT_SWITCH2_R, [8] = BT_SWITCH2_C,
        [10] = BT_SWITCH2_MINUS, [11] = BT_SWITCH2_PLUS, [12] = BT_SWITCH2_HOME,
        [13] = BT_SWITCH2_L3, [14] = BT_SWITCH2_R3
    };
    // Home and C routed to Ace or nowhere never reach the pad: with Home
    // withheld, macOS sees no Guide press and does not open the Games app.
    uint32_t down = input->buttons;
    for (unsigned i = 0; i < BT_SWITCH2_EXTRA_COUNT; ++i) {
        if (effective->routes[i] != BT_SWITCH2_ROUTE_PAD)
            down &= ~bt_switch2_extra_button_flag((BTSwitch2ExtraButton)i);
    }
    const uint32_t *faces = effective->layout == BT_SWITCH2_NINTENDO_LAYOUT ? nintendo_faces : xbox_faces;
    uint16_t buttons = 0;
    for (unsigned i = 0; i < sizeof(xbox_faces) / sizeof(xbox_faces[0]); ++i) {
        if (down & faces[i])
            buttons |= (uint16_t)(1u << face_bits[i]);
    }
    for (unsigned i = 0; i < sizeof(other_buttons) / sizeof(other_buttons[0]); ++i) {
        if (down & other_buttons[i])
            buttons |= (uint16_t)(1u << i);
    }
    if (down & BT_SWITCH2_GL)
        buttons |= (uint16_t)(1u << grip_button_bit(effective->gl_mapping, 2));
    if (down & BT_SWITCH2_GR)
        buttons |= (uint16_t)(1u << grip_button_bit(effective->gr_mapping, 5));
    out[0] = BT_SWITCH2_HID_REPORT_ID;
    write16(out + 1, hid_axis(bt_switch2_normalize_axis(input->left.x, calibration->left.x, effective->deadzone)));
    write16(out + 3, hid_axis(invert_y(bt_switch2_normalize_axis(input->left.y, calibration->left.y, effective->deadzone))));
    write16(out + 5, hid_axis(bt_switch2_normalize_axis(input->right.x, calibration->right.x, effective->deadzone)));
    write16(out + 7, hid_axis(invert_y(bt_switch2_normalize_axis(input->right.y, calibration->right.y, effective->deadzone))));
    write16(out + 9, down & BT_SWITCH2_ZL ? 1023 : 0);
    write16(out + 11, down & BT_SWITCH2_ZR ? 1023 : 0);
    out[13] = hat_value(down);
    write16(out + 14, buttons);
    out[16] = 0;
}

static bool ascii_ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool bt_switch2_parse_grip_mapping(const char *name, BTSwitch2GripMapping *out) {
    if (!name || !out)
        return false;
    static const struct {
        const char *name;
        BTSwitch2GripMapping value;
    } table[] = {
        {"none", BT_SWITCH2_GRIP_NONE},
        {"l3", BT_SWITCH2_GRIP_L3},
        {"r3", BT_SWITCH2_GRIP_R3},
        {"lb", BT_SWITCH2_GRIP_LB},
        {"rb", BT_SWITCH2_GRIP_RB},
        {"a", BT_SWITCH2_GRIP_A},
        {"b", BT_SWITCH2_GRIP_B}
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (ascii_ieq(name, table[i].name)) {
            *out = table[i].value;
            return true;
        }
    }
    return false;
}

const char *bt_switch2_grip_mapping_name(BTSwitch2GripMapping mapping) {
    switch (mapping) {
    case BT_SWITCH2_GRIP_L3: return "l3";
    case BT_SWITCH2_GRIP_R3: return "r3";
    case BT_SWITCH2_GRIP_LB: return "lb";
    case BT_SWITCH2_GRIP_RB: return "rb";
    case BT_SWITCH2_GRIP_A: return "a";
    case BT_SWITCH2_GRIP_B: return "b";
    case BT_SWITCH2_GRIP_NONE:
    default:
        return "none";
    }
}

uint32_t bt_switch2_extra_button_flag(BTSwitch2ExtraButton button) {
    switch (button) {
    case BT_SWITCH2_EXTRA_CAPTURE: return BT_SWITCH2_CAPTURE;
    case BT_SWITCH2_EXTRA_HOME: return BT_SWITCH2_HOME;
    case BT_SWITCH2_EXTRA_C: return BT_SWITCH2_C;
    default: return 0;
    }
}

BTSwitch2ButtonRoute bt_switch2_default_button_route(BTSwitch2ExtraButton button) {
    return button == BT_SWITCH2_EXTRA_CAPTURE ? BT_SWITCH2_ROUTE_ACE : BT_SWITCH2_ROUTE_PAD;
}

bool bt_switch2_parse_button_route(BTSwitch2ExtraButton button, const char *name, BTSwitch2ButtonRoute *out) {
    if (!name || !out || (unsigned)button >= BT_SWITCH2_EXTRA_COUNT)
        return false;
    BTSwitch2ButtonRoute route;
    if (ascii_ieq(name, "pad"))
        route = BT_SWITCH2_ROUTE_PAD;
    else if (ascii_ieq(name, "ace"))
        route = BT_SWITCH2_ROUTE_ACE;
    else if (ascii_ieq(name, "none"))
        route = BT_SWITCH2_ROUTE_NONE;
    else
        return false;
    if (button == BT_SWITCH2_EXTRA_CAPTURE && route == BT_SWITCH2_ROUTE_PAD)
        return false;
    *out = route;
    return true;
}

const char *bt_switch2_button_route_name(BTSwitch2ButtonRoute route) {
    switch (route) {
    case BT_SWITCH2_ROUTE_PAD: return "pad";
    case BT_SWITCH2_ROUTE_ACE: return "ace";
    case BT_SWITCH2_ROUTE_NONE:
    default:
        return "none";
    }
}

bool bt_switch2_track_ace_presses(BTSwitch2AcePresses *presses, uint32_t buttons,
                                  const BTSwitch2MappingConfig *config) {
    bool changed = false;
    uint32_t down = 0, held = 0;
    for (unsigned i = 0; i < BT_SWITCH2_EXTRA_COUNT; ++i) {
        uint32_t flag = bt_switch2_extra_button_flag((BTSwitch2ExtraButton)i);
        if (!(buttons & flag))
            continue;
        down |= flag;
        if (config->routes[i] != BT_SWITCH2_ROUTE_ACE)
            continue;
        held |= flag;
        if (!(presses->down & flag)) {
            presses->presses[i] = (uint16_t)((presses->presses[i] + 1u) & 0x7fffu);
            changed = true;
        }
    }
    changed = changed || held != presses->held;
    presses->down = down;
    presses->held = held;
    return changed;
}

uint64_t bt_switch2_encode_ace_press_word(uint32_t pid, const BTSwitch2AcePresses *presses) {
    uint64_t word = 1u | ((uint64_t)(pid & 0x7fffu) << 1);
    for (unsigned i = 0; i < BT_SWITCH2_EXTRA_COUNT; ++i) {
        uint64_t field = presses->presses[i] & 0x7fffu;
        if (presses->held & bt_switch2_extra_button_flag((BTSwitch2ExtraButton)i))
            field |= 0x8000u;
        word |= field << (16 + 16 * i);
    }
    return word;
}

const char *bt_switch2_service_state_name(BTSwitch2ServiceState state) {
    switch (state) {
    case BT_SWITCH2_SERVICE_PAIRING: return "pairing";
    case BT_SWITCH2_SERVICE_CONNECTING: return "connecting";
    case BT_SWITCH2_SERVICE_CONNECTED: return "connected";
    case BT_SWITCH2_SERVICE_IDLE:
    default:
        return "idle";
    }
}

uint64_t bt_switch2_encode_notify_state(uint32_t pid, BTSwitch2ServiceState state,
                                        unsigned remaining_sec, bool has_remembered) {
    uint64_t state_bits = ((uint64_t)state & 3u) << 1;
    uint64_t remaining_bits = (uint64_t)(remaining_sec > 0xffu ? 0xffu : remaining_sec) << 8;
    uint64_t remembered_bit = has_remembered ? (1ull << 16) : 0ull;
    return ((uint64_t)pid << 32) | 1ull | state_bits | remaining_bits | remembered_bit;
}
