// SPDX-License-Identifier: GPL-2.0-or-later
// Feeds BLE wire packets through the production decoder, calibration and HID
// encoder. Runs as a standalone C11 binary under ASan and UBSan.

#include "BTSwitch2HID.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks;

#define CHECK(condition) do { \
    ++checks; \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

static void pack_stick(uint8_t *out, uint16_t x, uint16_t y) {
    out[0] = (uint8_t)x;
    out[1] = (uint8_t)((x >> 8) | (y << 4));
    out[2] = (uint8_t)(y >> 4);
}

static uint16_t hid_word(const uint8_t *report, size_t offset) {
    return (uint16_t)(report[offset] + 256 * report[offset + 1]);
}

static void test_advertisements(void) {
    // Standard controller advertisement in bluetooth_interface.md, with the
    // two company-ID bytes that CoreBluetooth includes in manufacturer data.
    uint8_t data[] = {0x53, 0x05, 1, 0, 3, 0x7e, 0x05, 0x69, 0x20, 0, 1, 0,
                      0, 0, 0, 0, 0, 0, 0x0f, 0, 0, 0, 0, 0, 0, 0};
    CHECK(bt_switch2_matches_advertisement(data, sizeof(data), false, false));
    CHECK(bt_switch2_matches_advertisement(data, 18, true, false));
    for (size_t size = 0; size < 18; ++size)
        CHECK(!bt_switch2_matches_advertisement(data, size, true, true));
    data[0] = 0x7e;
    CHECK(bt_switch2_matches_advertisement(data, sizeof(data), true, false));
    data[0] = 0x52;
    CHECK(!bt_switch2_matches_advertisement(data, sizeof(data), true, true));
    data[0] = 0x53;
    data[5] = 0;
    CHECK(!bt_switch2_matches_advertisement(data, sizeof(data), true, true));
    data[5] = 0x7e;
    const uint8_t other_controllers[] = {0x66, 0x67, 0x73};
    for (size_t i = 0; i < sizeof(other_controllers); ++i) {
        data[7] = other_controllers[i];
        CHECK(!bt_switch2_matches_advertisement(data, sizeof(data), true, true));
    }
    CHECK(bt_switch2_matches_advertisement(NULL, 0, true, true));
    CHECK(!bt_switch2_matches_advertisement(NULL, 0, true, false));
    CHECK(!bt_switch2_matches_advertisement(NULL, 0, false, true));
    CHECK(!bt_switch2_matches_advertisement(NULL, 18, true, true));
}

static void test_report(BTSwitch2ReportFormat format) {
    // The common and Pro channels use different positions at the same length.
    static const struct {
        unsigned common;
        unsigned pro;
        uint32_t flag;
    } bits[] = {
        {3, 1, BT_SWITCH2_A}, {2, 0, BT_SWITCH2_B}, {1, 3, BT_SWITCH2_X}, {0, 2, BT_SWITCH2_Y},
        {22, 12, BT_SWITCH2_L}, {6, 4, BT_SWITCH2_R}, {23, 13, BT_SWITCH2_ZL}, {7, 5, BT_SWITCH2_ZR},
        {8, 14, BT_SWITCH2_MINUS}, {9, 6, BT_SWITCH2_PLUS}, {10, 7, BT_SWITCH2_R3},
        {11, 15, BT_SWITCH2_L3}, {12, 16, BT_SWITCH2_HOME}, {13, 17, BT_SWITCH2_CAPTURE},
        {14, 20, BT_SWITCH2_C}, {25, 19, BT_SWITCH2_GL}, {24, 18, BT_SWITCH2_GR},
        {17, 11, BT_SWITCH2_UP}, {18, 9, BT_SWITCH2_RIGHT},
        {16, 8, BT_SWITCH2_DOWN}, {19, 10, BT_SWITCH2_LEFT}
    };
    bool common = format == BT_SWITCH2_COMMON_REPORT;
    size_t buttons = common ? 4 : 2;
    size_t sticks = common ? 10 : 5;
    uint8_t data[64] = {0};
    pack_stick(data + sticks, 0, 4095);
    pack_stick(data + sticks + 3, 4095, 0);
    BTSwitch2Input input;
    for (size_t i = 0; i < sizeof(bits) / sizeof(bits[0]); ++i) {
        unsigned bit = common ? bits[i].common : bits[i].pro;
        data[buttons + bit / 8] = (uint8_t)(1u << (bit % 8));
        CHECK(bt_switch2_parse_input(format, data, 63, &input));
        CHECK(input.buttons == bits[i].flag);
        data[buttons + bit / 8] = 0;
    }
    CHECK(bt_switch2_parse_input(format, data, 63, &input));
    CHECK(input.buttons == 0);
    CHECK(input.left.x == 0 && input.left.y == 4095);
    CHECK(input.right.x == 4095 && input.right.y == 0);
    data[buttons + (common ? 3 : 2)] = 0x80;
    CHECK(bt_switch2_parse_input(format, data, 63, &input));
    CHECK(input.buttons == 0);

    size_t minimum = common ? 60 : 63;
    input.buttons = BT_SWITCH2_HOME;
    for (size_t size = 0; size < minimum; ++size) {
        CHECK(!bt_switch2_parse_input(format, data, size, &input));
        CHECK(input.buttons == BT_SWITCH2_HOME);
    }
    for (size_t size = minimum; size <= 63; ++size)
        CHECK(bt_switch2_parse_input(format, data, size, &input));
    CHECK(!bt_switch2_parse_input(format, data, sizeof(data), &input));
    CHECK(!bt_switch2_parse_input(format, NULL, 63, &input));
    CHECK(!bt_switch2_parse_input(format, data, 63, NULL));
    CHECK(!bt_switch2_parse_input((BTSwitch2ReportFormat)99, data, 63, &input));
}

static void fill_calibration(uint8_t *data) {
    pack_stick(data, 1900, 2300);
    pack_stick(data + 3, 1000, 700);
    pack_stick(data + 6, 1500, 900);
}

static void test_calibration(void) {
    // Erased user blocks and unphysical travel leave the live value intact.
    uint8_t data[11] = {0};
    fill_calibration(data);
    BTSwitch2StickCalibration cal = bt_switch2_default_calibration.left;
    CHECK(!bt_switch2_parse_calibration(data, 8, &cal));
    CHECK(cal.x.center == 2048);
    CHECK(bt_switch2_parse_calibration(data, sizeof(data), &cal));
    CHECK(cal.x.center == 1900 && cal.x.positive == 1000 && cal.x.negative == 1500);
    CHECK(cal.y.center == 2300 && cal.y.positive == 700 && cal.y.negative == 900);
    CHECK(bt_switch2_normalize_axis(1900, cal.x, 0) == 0);
    CHECK(bt_switch2_normalize_axis(2900, cal.x, 25) == INT16_MAX);
    CHECK(bt_switch2_normalize_axis(400, cal.x, 25) == INT16_MIN);
    CHECK(bt_switch2_normalize_axis(4095, cal.x, 25) == INT16_MAX);
    CHECK(bt_switch2_normalize_axis(0, cal.x, 25) == INT16_MIN);
    CHECK(bt_switch2_normalize_axis(2150, cal.x, 25) == 0);
    CHECK(bt_switch2_normalize_axis(2151, cal.x, 25) == 43);
    CHECK(bt_switch2_normalize_axis(1525, cal.x, 25) == 0);
    CHECK(bt_switch2_normalize_axis(1524, cal.x, 25) == -29);
    CHECK(bt_switch2_normalize_axis(1950, cal.x, 5) == 0);
    CHECK(bt_switch2_normalize_axis(1950, cal.x, 0) > 0);
    CHECK(bt_switch2_normalize_axis(2150, cal.x, UINT32_MAX) == 0);
    memset(data, 0xff, sizeof(data));
    CHECK(!bt_switch2_parse_calibration(data, sizeof(data), &cal));
    CHECK(cal.x.center == 1900);
    memset(data, 0, sizeof(data));
    CHECK(!bt_switch2_parse_calibration(data, sizeof(data), &cal));
    fill_calibration(data);
    pack_stick(data + 3, 3000, 700);
    CHECK(!bt_switch2_parse_calibration(data, sizeof(data), &cal));
    CHECK(cal.x.positive == 1000);
    CHECK(bt_switch2_normalize_axis(2048, (BTSwitch2AxisCalibration){0}, 5) == 0);
    CHECK(bt_switch2_normalize_axis(UINT16_MAX, (BTSwitch2AxisCalibration){0}, 5) == INT16_MAX);
    CHECK(bt_switch2_normalize_axis(0, bt_switch2_default_calibration.right.y, 5) == INT16_MIN);
}

static void test_commands(void) {
    static const uint8_t init[] = {0x0c, 0x91, 1, 2, 0, 4, 0, 0, 0xa7, 0, 0, 0};
    static const uint8_t led[] = {9, 0x91, 1, 7, 0, 4, 0, 0, 1, 0, 0, 0};
    static const uint8_t spi[] = {2, 0x91, 1, 4, 0, 8, 0, 0, 11, 0x7e, 0, 0, 0xe8, 0x30, 1, 0};
    uint8_t frame[BT_SWITCH2_COMMAND_MAX_SIZE];
    CHECK(bt_switch2_build_command(BT_SWITCH2_FEATURE_INIT, 0, frame) == sizeof(init));
    CHECK(memcmp(frame, init, sizeof(init)) == 0);
    CHECK(bt_switch2_build_command(BT_SWITCH2_FEATURE_ENABLE, 0, frame) == sizeof(init));
    CHECK(frame[3] == 4);
    frame[3] = 2;
    CHECK(memcmp(frame, init, sizeof(init)) == 0);
    CHECK(bt_switch2_build_command(BT_SWITCH2_PLAYER_LED, 0, frame) == sizeof(led));
    CHECK(memcmp(frame, led, sizeof(led)) == 0);
    CHECK(bt_switch2_build_command(BT_SWITCH2_READ_CALIBRATION, BT_SWITCH2_FACTORY_RIGHT, frame) == sizeof(spi));
    CHECK(memcmp(frame, spi, sizeof(spi)) == 0);
    CHECK(bt_switch2_build_command(BT_SWITCH2_READ_CALIBRATION, 0, frame) == 0);
    CHECK(bt_switch2_build_command((BTSwitch2Command)99, 0, frame) == 0);

    uint8_t reply[27] = {2, 1, 1, 4, 0x10, 0x78, 0, 0, 11, 0, 0, 0, 0xe8, 0x30, 1, 0};
    fill_calibration(reply + 16);
    BTSwitch2StickCalibration cal = {0};
    for (size_t size = 0; size < sizeof(reply); ++size)
        CHECK(!bt_switch2_parse_calibration_reply(BT_SWITCH2_FACTORY_RIGHT, reply, size, &cal));
    CHECK(!bt_switch2_parse_calibration_reply(BT_SWITCH2_FACTORY_LEFT, reply, sizeof(reply), &cal));
    CHECK(cal.x.center == 0);
    CHECK(bt_switch2_parse_calibration_reply(BT_SWITCH2_FACTORY_RIGHT, reply, sizeof(reply), &cal));
    CHECK(cal.x.center == 1900 && cal.y.negative == 900);
    reply[8] = 10;
    CHECK(!bt_switch2_command_replied(BT_SWITCH2_READ_CALIBRATION, BT_SWITCH2_FACTORY_RIGHT, reply, sizeof(reply)));
    uint8_t ack[] = {0x0c, 1, 1, 4, 0x10, 0x78, 0, 0};
    CHECK(bt_switch2_command_replied(BT_SWITCH2_FEATURE_ENABLE, 0, ack, sizeof(ack)));
    CHECK(!bt_switch2_command_replied(BT_SWITCH2_FEATURE_INIT, 0, ack, sizeof(ack)));
    ack[1] = 2;
    CHECK(!bt_switch2_command_replied(BT_SWITCH2_FEATURE_ENABLE, 0, ack, sizeof(ack)));
}

static void encode(const BTSwitch2Input *input, BTSwitch2Layout layout, uint8_t *report) {
    BTSwitch2MappingConfig config = {
        .layout = layout,
        .deadzone = BT_SWITCH2_DEFAULT_DEADZONE,
        .gl_mapping = BT_SWITCH2_GRIP_NONE,
        .gr_mapping = BT_SWITCH2_GRIP_NONE
    };
    bt_switch2_encode_hid_report(input, &bt_switch2_default_calibration, &config, report);
}

static void test_hid(void) {
    // Input bytes are shared with IOHIDUserDevice, so check the descriptor's
    // total input width as well as the production encoder's field values.
    // Every Data input must come from Generic Desktop, Simulation or Button:
    // a Consumer Record field, or any other usage page, would let macOS or
    // Chrome see a Share control, which turns on ReplayKit clip recording.
    size_t bits = 0;
    unsigned width = 0, count = 0, reportID = 0, page = 0, saved_page = 0;
    for (size_t i = 0; i < bt_switch2_hid_descriptor_size;) {
        uint8_t tag = bt_switch2_hid_descriptor[i++];
        unsigned length = tag & 3u;
        if (length == 3)
            length = 4;
        CHECK(i + length <= bt_switch2_hid_descriptor_size);
        uint8_t value = length ? bt_switch2_hid_descriptor[i] : 0;
        switch (tag) {
        case 0x75: width = value; break;
        case 0x95: count = value; break;
        case 0x85: reportID = value; break;
        case 0x05: page = value; break;
        case 0xa4: saved_page = page; break;
        case 0xb4: page = saved_page; break;
        case 0x0b: CHECK(false); break;  // Extended usages name their own page.
        case 0x81:
            bits += width * count;
            if (!(value & 0x01))
                CHECK(page == 0x01 || page == 0x02 || page == 0x09);
            break;
        default: break;
        }
        CHECK(tag != 0x91 && tag != 0xb1);  // Input fields only.
        CHECK(page != 0x0c);
        i += length;
    }
    CHECK(reportID == BT_SWITCH2_HID_REPORT_ID);
    CHECK(bits == 8 * (BT_SWITCH2_HID_REPORT_SIZE - 1));
    CHECK(bt_switch2_hid_descriptor[1] == 1 && bt_switch2_hid_descriptor[3] == 5);

    uint8_t report[BT_SWITCH2_HID_REPORT_SIZE];
    uint8_t neutral[BT_SWITCH2_HID_REPORT_SIZE];
    BTSwitch2Input input = {.left = {2048, 2048}, .right = {2048, 2048}};
    encode(&input, BT_SWITCH2_XBOX_LAYOUT, neutral);
    CHECK(neutral[0] == BT_SWITCH2_HID_REPORT_ID);
    for (size_t i = 1; i < 9; i += 2)
        CHECK(hid_word(neutral, i) == 0x8000);
    for (size_t i = 9; i < sizeof(neutral); ++i)
        CHECK(neutral[i] == 0);
    const struct {
        uint32_t button;
        unsigned xbox;
        unsigned nintendo;
    } buttons[] = {
        {BT_SWITCH2_B, 0, 1}, {BT_SWITCH2_A, 1, 0}, {BT_SWITCH2_Y, 3, 4}, {BT_SWITCH2_X, 4, 3},
        {BT_SWITCH2_GL, 2, 2}, {BT_SWITCH2_GR, 5, 5}, {BT_SWITCH2_L, 6, 6}, {BT_SWITCH2_R, 7, 7},
        {BT_SWITCH2_C, 8, 8}, {BT_SWITCH2_MINUS, 10, 10}, {BT_SWITCH2_PLUS, 11, 11},
        {BT_SWITCH2_HOME, 12, 12}, {BT_SWITCH2_L3, 13, 13}, {BT_SWITCH2_R3, 14, 14}
    };
    // Each button changes only its own bit: sticks, triggers, hat and the
    // padding byte stay at their neutral values.
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
        input.buttons = buttons[i].button;
        encode(&input, BT_SWITCH2_XBOX_LAYOUT, report);
        CHECK(hid_word(report, 14) == 1u << buttons[i].xbox);
        CHECK(memcmp(report, neutral, 14) == 0 && report[16] == 0);
        encode(&input, BT_SWITCH2_NINTENDO_LAYOUT, report);
        CHECK(hid_word(report, 14) == 1u << buttons[i].nintendo);
        CHECK(memcmp(report, neutral, 14) == 0 && report[16] == 0);
    }
    // Capture has no control on the virtual pad in either layout.
    input.buttons = BT_SWITCH2_CAPTURE;
    encode(&input, BT_SWITCH2_XBOX_LAYOUT, report);
    CHECK(memcmp(report, neutral, sizeof(report)) == 0);
    encode(&input, BT_SWITCH2_NINTENDO_LAYOUT, report);
    CHECK(memcmp(report, neutral, sizeof(report)) == 0);
    const uint32_t hats[] = {BT_SWITCH2_UP, BT_SWITCH2_UP | BT_SWITCH2_RIGHT, BT_SWITCH2_RIGHT,
                             BT_SWITCH2_DOWN | BT_SWITCH2_RIGHT, BT_SWITCH2_DOWN,
                             BT_SWITCH2_DOWN | BT_SWITCH2_LEFT, BT_SWITCH2_LEFT, BT_SWITCH2_UP | BT_SWITCH2_LEFT};
    for (unsigned i = 0; i < sizeof(hats) / sizeof(hats[0]); ++i) {
        input.buttons = hats[i];
        encode(&input, BT_SWITCH2_XBOX_LAYOUT, report);
        CHECK(report[13] == i + 1 && hid_word(report, 14) == 0 && report[16] == 0);
        CHECK(memcmp(report, neutral, 13) == 0);
    }
    input.buttons = BT_SWITCH2_LEFT | BT_SWITCH2_RIGHT | BT_SWITCH2_UP | BT_SWITCH2_DOWN;
    encode(&input, BT_SWITCH2_XBOX_LAYOUT, report);
    CHECK(report[13] == 0);
    input.buttons = BT_SWITCH2_ZL;
    input.left = (BTSwitch2Stick){0, 4095};
    input.right = (BTSwitch2Stick){4095, 0};
    encode(&input, BT_SWITCH2_XBOX_LAYOUT, report);
    CHECK(hid_word(report, 1) == 0 && hid_word(report, 3) == 0);
    CHECK(hid_word(report, 5) == 0xffff && hid_word(report, 7) == 0xffff);
    CHECK(hid_word(report, 14) == 0 && hid_word(report, 9) == 1023 && hid_word(report, 11) == 0);
    input.buttons = BT_SWITCH2_ZR;
    encode(&input, BT_SWITCH2_NINTENDO_LAYOUT, report);
    CHECK(hid_word(report, 9) == 0 && hid_word(report, 11) == 1023);
    CHECK(report[13] == 0 && hid_word(report, 14) == 0 && report[16] == 0);
}

// Runs the production encoder and press tracker under button routes: a button
// routed to Ace or nowhere is absent from the pad report, and the press word
// counts each Ace-routed press once however long the button is held.
static void test_button_routes(void) {
    BTSwitch2MappingConfig config = {.layout = BT_SWITCH2_XBOX_LAYOUT, .deadzone = BT_SWITCH2_DEFAULT_DEADZONE};
    for (unsigned i = 0; i < BT_SWITCH2_EXTRA_COUNT; ++i)
        config.routes[i] = bt_switch2_default_button_route((BTSwitch2ExtraButton)i);
    CHECK(config.routes[BT_SWITCH2_EXTRA_CAPTURE] == BT_SWITCH2_ROUTE_ACE);
    CHECK(config.routes[BT_SWITCH2_EXTRA_HOME] == BT_SWITCH2_ROUTE_PAD);
    CHECK(config.routes[BT_SWITCH2_EXTRA_C] == BT_SWITCH2_ROUTE_PAD);

    uint8_t report[BT_SWITCH2_HID_REPORT_SIZE], neutral[BT_SWITCH2_HID_REPORT_SIZE];
    BTSwitch2Input input = {.left = {2048, 2048}, .right = {2048, 2048}};
    bt_switch2_encode_hid_report(&input, &bt_switch2_default_calibration, &config, neutral);
    const struct {
        BTSwitch2ExtraButton button;
        uint32_t flag;
        int bit;  // pad bit under PAD, -1 for none
    } extras[] = {
        {BT_SWITCH2_EXTRA_CAPTURE, BT_SWITCH2_CAPTURE, -1},
        {BT_SWITCH2_EXTRA_HOME, BT_SWITCH2_HOME, 12},
        {BT_SWITCH2_EXTRA_C, BT_SWITCH2_C, 8}
    };
    const BTSwitch2ButtonRoute routes[] = {BT_SWITCH2_ROUTE_PAD, BT_SWITCH2_ROUTE_ACE, BT_SWITCH2_ROUTE_NONE};
    for (size_t e = 0; e < sizeof(extras) / sizeof(extras[0]); ++e) {
        CHECK(bt_switch2_extra_button_flag(extras[e].button) == extras[e].flag);
        for (size_t r = 0; r < sizeof(routes) / sizeof(routes[0]); ++r) {
            BTSwitch2MappingConfig routed = config;
            routed.routes[extras[e].button] = routes[r];
            // The button pressed together with A: A still reaches the pad.
            input.buttons = extras[e].flag | BT_SWITCH2_A;
            bt_switch2_encode_hid_report(&input, &bt_switch2_default_calibration, &routed, report);
            unsigned expected = 1u << 1;
            if (routes[r] == BT_SWITCH2_ROUTE_PAD && extras[e].bit >= 0)
                expected |= 1u << extras[e].bit;
            CHECK(hid_word(report, 14) == expected);
            CHECK(memcmp(report, neutral, 14) == 0 && report[16] == 0);
        }
    }
    // NULL config: Capture to Ace, Home to the pad.
    input.buttons = BT_SWITCH2_HOME | BT_SWITCH2_CAPTURE;
    bt_switch2_encode_hid_report(&input, &bt_switch2_default_calibration, NULL, report);
    CHECK(hid_word(report, 14) == 1u << 12);

    // Route names: Capture refuses "pad", and a refused or unknown name
    // leaves the old route.
    BTSwitch2ButtonRoute parsed = BT_SWITCH2_ROUTE_NONE;
    CHECK(!bt_switch2_parse_button_route(BT_SWITCH2_EXTRA_CAPTURE, "pad", &parsed) && parsed == BT_SWITCH2_ROUTE_NONE);
    CHECK(bt_switch2_parse_button_route(BT_SWITCH2_EXTRA_CAPTURE, "ACE", &parsed) && parsed == BT_SWITCH2_ROUTE_ACE);
    CHECK(bt_switch2_parse_button_route(BT_SWITCH2_EXTRA_HOME, "pad", &parsed) && parsed == BT_SWITCH2_ROUTE_PAD);
    CHECK(bt_switch2_parse_button_route(BT_SWITCH2_EXTRA_C, "none", &parsed) && parsed == BT_SWITCH2_ROUTE_NONE);
    CHECK(!bt_switch2_parse_button_route(BT_SWITCH2_EXTRA_C, "guide", &parsed) && parsed == BT_SWITCH2_ROUTE_NONE);
    CHECK(!bt_switch2_parse_button_route(BT_SWITCH2_EXTRA_C, NULL, &parsed));
    CHECK(!bt_switch2_parse_button_route(BT_SWITCH2_EXTRA_COUNT, "ace", &parsed));
    for (size_t r = 0; r < sizeof(routes) / sizeof(routes[0]); ++r) {
        CHECK(bt_switch2_parse_button_route(BT_SWITCH2_EXTRA_HOME, bt_switch2_button_route_name(routes[r]), &parsed));
        CHECK(parsed == routes[r]);
    }

    // Press tracking under the default routes plus Home on Ace.
    BTSwitch2MappingConfig ace = config;
    ace.routes[BT_SWITCH2_EXTRA_HOME] = BT_SWITCH2_ROUTE_ACE;
    BTSwitch2AcePresses presses = {0};
    const uint32_t pid = 0x12345;
    CHECK(bt_switch2_encode_ace_press_word(pid, &presses) == (1u | ((pid & 0x7fffu) << 1)));
    CHECK(!bt_switch2_track_ace_presses(&presses, 0, &ace));
    // Capture down for three inputs: one press, held until release.
    CHECK(bt_switch2_track_ace_presses(&presses, BT_SWITCH2_CAPTURE, &ace));
    CHECK(!bt_switch2_track_ace_presses(&presses, BT_SWITCH2_CAPTURE | BT_SWITCH2_A, &ace));
    CHECK(!bt_switch2_track_ace_presses(&presses, BT_SWITCH2_CAPTURE, &ace));
    uint64_t word = bt_switch2_encode_ace_press_word(pid, &presses);
    CHECK(((word >> 16) & 0xffffu) == (0x8000u | 1u));
    CHECK((word >> 32) == 0);
    CHECK(bt_switch2_track_ace_presses(&presses, 0, &ace));
    word = bt_switch2_encode_ace_press_word(pid, &presses);
    CHECK(((word >> 16) & 0xffffu) == 1u);
    // A double press counts two; Home on Ace counts in its own field.
    CHECK(bt_switch2_track_ace_presses(&presses, BT_SWITCH2_CAPTURE | BT_SWITCH2_HOME, &ace));
    CHECK(bt_switch2_track_ace_presses(&presses, 0, &ace));
    CHECK(bt_switch2_track_ace_presses(&presses, BT_SWITCH2_CAPTURE, &ace));
    word = bt_switch2_encode_ace_press_word(pid, &presses);
    CHECK(((word >> 16) & 0xffffu) == (0x8000u | 3u));
    CHECK(((word >> 32) & 0xffffu) == 1u);
    // C on the pad and Home on none are not counted.
    BTSwitch2MappingConfig off = ace;
    off.routes[BT_SWITCH2_EXTRA_HOME] = BT_SWITCH2_ROUTE_NONE;
    CHECK(bt_switch2_track_ace_presses(&presses, 0, &off));
    CHECK(!bt_switch2_track_ace_presses(&presses, BT_SWITCH2_HOME | BT_SWITCH2_C, &off));
    word = bt_switch2_encode_ace_press_word(pid, &presses);
    CHECK(((word >> 32) & 0xffffu) == 1u && (word >> 48) == 0);
    // Home becomes Ace-routed while down: held, but no press until the next one.
    CHECK(bt_switch2_track_ace_presses(&presses, BT_SWITCH2_HOME, &ace));
    word = bt_switch2_encode_ace_press_word(pid, &presses);
    CHECK(((word >> 32) & 0xffffu) == (0x8000u | 1u));
    // A route moved away from Ace while held releases it in the word.
    CHECK(bt_switch2_track_ace_presses(&presses, BT_SWITCH2_HOME, &off));
    word = bt_switch2_encode_ace_press_word(pid, &presses);
    CHECK(((word >> 32) & 0xffffu) == 1u);
    // The count wraps at 15 bits without touching the held bit or the next field.
    presses = (BTSwitch2AcePresses){0};
    presses.presses[BT_SWITCH2_EXTRA_CAPTURE] = 0x7fff;
    CHECK(bt_switch2_track_ace_presses(&presses, BT_SWITCH2_CAPTURE, &ace));
    word = bt_switch2_encode_ace_press_word(pid, &presses);
    CHECK(((word >> 16) & 0xffffu) == 0x8000u && (word >> 32) == 0);
}

static void test_grip_mappings(void) {
    const struct {
        BTSwitch2GripMapping mapping;
        const char *name;
        unsigned gl_bit;
        unsigned gr_bit;
    } cases[] = {
        {BT_SWITCH2_GRIP_NONE, "none", 2, 5},
        {BT_SWITCH2_GRIP_L3, "l3", 13, 13},
        {BT_SWITCH2_GRIP_R3, "r3", 14, 14},
        {BT_SWITCH2_GRIP_LB, "lb", 6, 6},
        {BT_SWITCH2_GRIP_RB, "rb", 7, 7},
        {BT_SWITCH2_GRIP_A, "a", 0, 0},
        {BT_SWITCH2_GRIP_B, "b", 1, 1}
    };
    uint8_t report[BT_SWITCH2_HID_REPORT_SIZE];
    BTSwitch2Input input = {.left = {2048, 2048}, .right = {2048, 2048}};

    // NULL config uses Xbox defaults and preserves raw GL/GR bits.
    input.buttons = BT_SWITCH2_GL | BT_SWITCH2_GR;
    bt_switch2_encode_hid_report(&input, &bt_switch2_default_calibration, NULL, report);
    CHECK(hid_word(report, 14) == ((1u << 2) | (1u << 5)));

    const BTSwitch2Layout layouts[] = {BT_SWITCH2_XBOX_LAYOUT, BT_SWITCH2_NINTENDO_LAYOUT};
    for (size_t l = 0; l < sizeof(layouts) / sizeof(layouts[0]); ++l) {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            BTSwitch2MappingConfig config = {
                .layout = layouts[l],
                .deadzone = BT_SWITCH2_DEFAULT_DEADZONE,
                .gl_mapping = cases[i].mapping,
                .gr_mapping = cases[i].mapping
            };
            input.buttons = BT_SWITCH2_GL;
            bt_switch2_encode_hid_report(&input, &bt_switch2_default_calibration, &config, report);
            CHECK(hid_word(report, 14) == (1u << cases[i].gl_bit));

            input.buttons = BT_SWITCH2_GR;
            bt_switch2_encode_hid_report(&input, &bt_switch2_default_calibration, &config, report);
            CHECK(hid_word(report, 14) == (1u << cases[i].gr_bit));

            CHECK(strcmp(bt_switch2_grip_mapping_name(cases[i].mapping), cases[i].name) == 0);
            BTSwitch2GripMapping parsed = BT_SWITCH2_GRIP_B;
            CHECK(bt_switch2_parse_grip_mapping(cases[i].name, &parsed));
            CHECK(parsed == cases[i].mapping);
        }
    }

    // Independent GL and GR remaps combine cleanly with each other and physical buttons.
    BTSwitch2MappingConfig combo = {
        .layout = BT_SWITCH2_XBOX_LAYOUT,
        .deadzone = BT_SWITCH2_DEFAULT_DEADZONE,
        .gl_mapping = BT_SWITCH2_GRIP_A,
        .gr_mapping = BT_SWITCH2_GRIP_RB
    };
    input.buttons = BT_SWITCH2_GL | BT_SWITCH2_GR | BT_SWITCH2_L;
    bt_switch2_encode_hid_report(&input, &bt_switch2_default_calibration, &combo, report);
    CHECK(hid_word(report, 14) == ((1u << 0) | (1u << 6) | (1u << 7)));

    // Out-of-range enum values fall back to raw GL/GR and "none".
    BTSwitch2MappingConfig invalid = {
        .layout = BT_SWITCH2_XBOX_LAYOUT,
        .deadzone = BT_SWITCH2_DEFAULT_DEADZONE,
        .gl_mapping = (BTSwitch2GripMapping)99,
        .gr_mapping = (BTSwitch2GripMapping)-1
    };
    input.buttons = BT_SWITCH2_GL | BT_SWITCH2_GR;
    bt_switch2_encode_hid_report(&input, &bt_switch2_default_calibration, &invalid, report);
    CHECK(hid_word(report, 14) == ((1u << 2) | (1u << 5)));
    CHECK(strcmp(bt_switch2_grip_mapping_name((BTSwitch2GripMapping)99), "none") == 0);

    // Case-insensitive parsing and invalid inputs leave out untouched.
    BTSwitch2GripMapping parsed = BT_SWITCH2_GRIP_RB;
    CHECK(bt_switch2_parse_grip_mapping("L3", &parsed) && parsed == BT_SWITCH2_GRIP_L3);
    CHECK(bt_switch2_parse_grip_mapping("None", &parsed) && parsed == BT_SWITCH2_GRIP_NONE);
    parsed = BT_SWITCH2_GRIP_LB;
    CHECK(!bt_switch2_parse_grip_mapping(NULL, &parsed) && parsed == BT_SWITCH2_GRIP_LB);
    CHECK(!bt_switch2_parse_grip_mapping("", &parsed) && parsed == BT_SWITCH2_GRIP_LB);
    CHECK(!bt_switch2_parse_grip_mapping("x", &parsed) && parsed == BT_SWITCH2_GRIP_LB);
    CHECK(!bt_switch2_parse_grip_mapping("l3", NULL));
}

static void test_service_state_encoding(void) {
    CHECK(strcmp(bt_switch2_service_state_name(BT_SWITCH2_SERVICE_IDLE), "idle") == 0);
    CHECK(strcmp(bt_switch2_service_state_name(BT_SWITCH2_SERVICE_PAIRING), "pairing") == 0);
    CHECK(strcmp(bt_switch2_service_state_name(BT_SWITCH2_SERVICE_CONNECTING), "connecting") == 0);
    CHECK(strcmp(bt_switch2_service_state_name(BT_SWITCH2_SERVICE_CONNECTED), "connected") == 0);
    CHECK(strcmp(bt_switch2_service_state_name((BTSwitch2ServiceState)99), "idle") == 0);

    uint64_t idle = bt_switch2_encode_notify_state(1234, BT_SWITCH2_SERVICE_IDLE, 0, false);
    CHECK((idle >> 32) == 1234u);
    CHECK((idle & 1u) == 1u);
    CHECK(((idle >> 1) & 3u) == 0u);
    CHECK(((idle >> 8) & 0xffu) == 0u);
    CHECK(((idle >> 16) & 1u) == 0u);

    uint64_t pairing = bt_switch2_encode_notify_state(0x12345678u, BT_SWITCH2_SERVICE_PAIRING, 60, true);
    CHECK((pairing >> 32) == 0x12345678u);
    CHECK((pairing & 1u) == 1u);
    CHECK(((pairing >> 1) & 3u) == 1u);
    CHECK(((pairing >> 8) & 0xffu) == 60u);
    CHECK(((pairing >> 16) & 1u) == 1u);

    uint64_t connecting = bt_switch2_encode_notify_state(42, BT_SWITCH2_SERVICE_CONNECTING, 15, true);
    CHECK(((connecting >> 1) & 3u) == 2u);
    CHECK(((connecting >> 8) & 0xffu) == 15u);
    CHECK(((connecting >> 16) & 1u) == 1u);

    uint64_t connected = bt_switch2_encode_notify_state(99999, BT_SWITCH2_SERVICE_CONNECTED, 0, true);
    CHECK((connected >> 32) == 99999u);
    CHECK(((connected >> 1) & 3u) == 3u);
    CHECK(((connected >> 8) & 0xffu) == 0u);
    CHECK(((connected >> 16) & 1u) == 1u);

    // Bounds check: remaining_sec > 255 clamps to 255 without spilling into bit 16.
    uint64_t clamped = bt_switch2_encode_notify_state(1, BT_SWITCH2_SERVICE_PAIRING, 1000, false);
    CHECK(((clamped >> 8) & 0xffu) == 255u);
    CHECK(((clamped >> 16) & 1u) == 0u);

    // Bounds check: out-of-range state is masked to 2 bits and never corrupts upper fields.
    uint64_t masked = bt_switch2_encode_notify_state(7, (BTSwitch2ServiceState)0xff, 5, false);
    CHECK((masked >> 32) == 7u);
    CHECK((masked & 1u) == 1u);
    CHECK(((masked >> 1) & 3u) == 3u);
    CHECK(((masked >> 8) & 0xffu) == 5u);
    CHECK(((masked >> 16) & 1u) == 0u);
}

int main(void) {
    test_advertisements();
    test_report(BT_SWITCH2_COMMON_REPORT);
    test_report(BT_SWITCH2_PRO_REPORT);
    test_calibration();
    test_commands();
    test_hid();
    test_button_routes();
    test_grip_mappings();
    test_service_state_encoding();
    printf("PASS BTSwitch2Tests checks=%u\n", checks);
    return 0;
}
