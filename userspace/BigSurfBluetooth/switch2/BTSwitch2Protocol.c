// SPDX-License-Identifier: GPL-2.0-or-later
// The daemon selects the wire format by characteristic and uses these decoders
// for GATT input notifications and serialized command replies.

#include "BTSwitch2Protocol.h"

// GATT Attributes identifies the common, Pro-specific and headset channels.
// https://github.com/ndeadly/switch2_controller_research/blob/a3306b473acff0d6844fb1e288883a3940df0baf/bluetooth_interface.md
const char bt_switch2_service_uuid[] = "AB7DE9BE-89FE-49AD-828F-118F09DF7FD0";
const char bt_switch2_input_uuid[] = "AB7DE9BE-89FE-49AD-828F-118F09DF7FD2";
const char bt_switch2_pro_input_uuid[] = "7492866C-EC3E-4619-8258-32755FFCC0F8";
const char bt_switch2_command_uuid[] = "649D4AC9-8EB7-4E6C-AF44-1EA54FE5F005";
const char bt_switch2_response_uuid[] = "C765A961-D9D8-4D36-A20A-5315B111836A";
const char bt_switch2_rumble_uuid[] = "CC483F51-9258-427D-A939-630C31F72B05";
const char bt_switch2_rumble_command_uuid[] = "3DACBC7E-6955-40B5-8EAF-6F9809E8B379";
const char bt_switch2_headset_input_uuid[] = "7492866C-EC3E-4619-8258-32755FFCC0F9";

enum { StickMax = 4095, CommonReportMin = 60, CommandHeaderSize = 8 };
static const BTSwitch2AxisCalibration nominal_axis = {2048, 2047, 2048};
const BTSwitch2Calibration bt_switch2_default_calibration = {
    .left = {{2048, 2047, 2048}, {2048, 2047, 2048}},
    .right = {{2048, 2047, 2048}, {2048, 2047, 2048}}
};

static uint16_t read16(const uint8_t *data) {
    return (uint16_t)(data[0] | (uint16_t)data[1] << 8);
}

static uint32_t read32(const uint8_t *data) {
    return read16(data) | (uint32_t)read16(data + 2) << 16;
}

bool bt_switch2_matches_advertisement(const uint8_t *data, size_t size,
                                      bool has_service, bool has_pro_name) {
    if (!data && size == 0)
        return has_service && has_pro_name;
    // The service is shared by other models. Check VID/PID at fixed offsets
    // through the host-address field. The bridge documents both company IDs.
    // https://github.com/ndeadly/switch2_controller_research/blob/a3306b473acff0d6844fb1e288883a3940df0baf/bluetooth_interface.md#manufacturer-data-format
    // https://github.com/mlstr0m/switch2bridge-macos/blob/809213eb938335e65a1a4be0eabf21b15c9559c7/Switch2Bridge.py
    if (!data || size < 18)
        return false;
    uint16_t company = read16(data);
    return (company == 0x0553 || company == BT_SWITCH2_VENDOR_ID) &&
           read16(data + 5) == BT_SWITCH2_VENDOR_ID && read16(data + 7) == BT_SWITCH2_PRODUCT_ID;
}

static BTSwitch2Stick unpack_stick(const uint8_t *data) {
    return (BTSwitch2Stick){
        .x = (uint16_t)(data[0] | (data[1] & 0x0fu) << 8),
        .y = (uint16_t)(data[1] >> 4 | (uint16_t)data[2] << 4)
    };
}

// Input Report 0x09 numbers its buttons differently from common Report 0x05.
// https://github.com/ndeadly/switch2_controller_research/blob/a3306b473acff0d6844fb1e288883a3940df0baf/hid_reports.md#input-report-0x09
static uint32_t pro_buttons(const uint8_t *data) {
    static const uint32_t by_bit[] = {
        BT_SWITCH2_B, BT_SWITCH2_A, BT_SWITCH2_Y, BT_SWITCH2_X,
        BT_SWITCH2_R, BT_SWITCH2_ZR, BT_SWITCH2_PLUS, BT_SWITCH2_R3,
        BT_SWITCH2_DOWN, BT_SWITCH2_RIGHT, BT_SWITCH2_LEFT, BT_SWITCH2_UP,
        BT_SWITCH2_L, BT_SWITCH2_ZL, BT_SWITCH2_MINUS, BT_SWITCH2_L3,
        BT_SWITCH2_HOME, BT_SWITCH2_CAPTURE, BT_SWITCH2_GR, BT_SWITCH2_GL, BT_SWITCH2_C
    };
    uint32_t packed = read16(data) | (uint32_t)data[2] << 16;
    uint32_t buttons = 0;
    for (unsigned bit = 0; bit < sizeof(by_bit) / sizeof(by_bit[0]); ++bit) {
        if (packed & (UINT32_C(1) << bit))
            buttons |= by_bit[bit];
    }
    return buttons;
}

bool bt_switch2_parse_input(BTSwitch2ReportFormat format, const uint8_t *data, size_t size,
                           BTSwitch2Input *out) {
    if (!data || !out)
        return false;
    switch (format) {
    case BT_SWITCH2_COMMON_REPORT:
        // BLE strips the report ID. The 60-byte common body ends at the gyro;
        // the three optional trailing bytes carry GameCube triggers and padding.
        // https://github.com/Peterksharma/switch2mac/blob/a8f2e61e85c3e4a43df3e6ed2f1467327df03d72/Sources/FinallyTheControllerWorks/Protocol/Switch2Protocol.swift
        if (size < CommonReportMin || size > BT_SWITCH2_REPORT_SIZE)
            return false;
        *out = (BTSwitch2Input){read32(data + 4) & UINT32_C(0x03cf7fcf),
                               unpack_stick(data + 10), unpack_stick(data + 13)};
        return true;
    case BT_SWITCH2_PRO_REPORT:
        if (size != BT_SWITCH2_REPORT_SIZE)
            return false;
        *out = (BTSwitch2Input){pro_buttons(data + 2), unpack_stick(data + 5), unpack_stick(data + 8)};
        return true;
    }
    return false;
}

static bool valid_axis(BTSwitch2AxisCalibration axis) {
    return axis.center <= StickMax && axis.negative > 0 && axis.positive > 0 &&
           axis.negative <= axis.center && axis.positive <= StickMax - axis.center;
}

bool bt_switch2_parse_calibration(const uint8_t *data, size_t size, BTSwitch2StickCalibration *out) {
    // The first three packed pairs hold center, positive travel and negative
    // travel. An erased user block contains 0xff and fails the endpoint checks.
    // https://github.com/trevlars/switch2-controllers-linux/blob/a0a36e6b88ed5500f60cac29815aabad0d8956bd/ngc/protocol.py
    if (!data || !out || size < 9)
        return false;
    BTSwitch2Stick center = unpack_stick(data);
    BTSwitch2Stick positive = unpack_stick(data + 3);
    BTSwitch2Stick negative = unpack_stick(data + 6);
    BTSwitch2StickCalibration calibration = {
        .x = {center.x, positive.x, negative.x},
        .y = {center.y, positive.y, negative.y}
    };
    if (!valid_axis(calibration.x) || !valid_axis(calibration.y))
        return false;
    *out = calibration;
    return true;
}

int16_t bt_switch2_normalize_axis(uint16_t raw, BTSwitch2AxisCalibration calibration, unsigned deadzone) {
    if (!valid_axis(calibration))
        calibration = nominal_axis;
    if (deadzone > BT_SWITCH2_MAX_DEADZONE)
        deadzone = BT_SWITCH2_MAX_DEADZONE;
    int32_t delta = (int32_t)raw - calibration.center;
    bool negative = delta < 0;
    int32_t distance = negative ? -delta : delta;
    int32_t travel = negative ? calibration.negative : calibration.positive;
    int32_t threshold = (travel * (int32_t)deadzone) / 100;
    if (distance <= threshold)
        return 0;
    if (distance >= travel)
        return negative ? INT16_MIN : INT16_MAX;
    int32_t limit = negative ? INT16_MIN : INT16_MAX;
    return (int16_t)((distance - threshold) * limit / (travel - threshold));
}

typedef struct {
    uint8_t command;
    uint8_t subcommand;
} CommandCode;

// Switch2Protocol.buildCommand and ControllerSession.stepFeatures define the
// Bluetooth header and the Pro feature mask. stepPlayerLEDs and maintainTick
// use the same player-light frame during initialization and idle streaming.
// https://github.com/Peterksharma/switch2mac/blob/a8f2e61e85c3e4a43df3e6ed2f1467327df03d72/Sources/FinallyTheControllerWorks/Protocol/Switch2Protocol.swift
// https://github.com/Peterksharma/switch2mac/blob/a8f2e61e85c3e4a43df3e6ed2f1467327df03d72/Sources/FinallyTheControllerWorks/Bluetooth/ControllerSession.swift
static const CommandCode codes[] = {
    [BT_SWITCH2_FEATURE_INIT] = {0x0c, 0x02},
    [BT_SWITCH2_FEATURE_ENABLE] = {0x0c, 0x04},
    [BT_SWITCH2_PLAYER_LED] = {0x09, 0x07},
    [BT_SWITCH2_READ_CALIBRATION] = {0x02, 0x04}
};

size_t bt_switch2_build_command(BTSwitch2Command command, uint32_t address,
                               uint8_t out[BT_SWITCH2_COMMAND_MAX_SIZE]) {
    if (!out || (unsigned)command >= sizeof(codes) / sizeof(codes[0]))
        return 0;
    bool read = command == BT_SWITCH2_READ_CALIBRATION;
    if (read && address != BT_SWITCH2_USER_LEFT && address != BT_SWITCH2_USER_RIGHT &&
        address != BT_SWITCH2_FACTORY_LEFT && address != BT_SWITCH2_FACTORY_RIGHT)
        return 0;
    uint8_t payload_size = read ? 8 : 4;
    out[0] = codes[command].command;
    out[1] = 0x91;
    out[2] = 0x01;
    out[3] = codes[command].subcommand;
    out[4] = 0;
    out[5] = payload_size;
    out[6] = 0;
    out[7] = 0;
    out[8] = read ? BT_SWITCH2_CALIBRATION_READ_SIZE : command == BT_SWITCH2_PLAYER_LED ? 1 : 0xa7;
    out[9] = read ? 0x7e : 0;
    out[10] = 0;
    out[11] = 0;
    if (read) {
        for (unsigned i = 0; i < 4; ++i)
            out[12 + i] = (uint8_t)(address >> (i * 8));
    }
    return CommandHeaderSize + payload_size;
}

bool bt_switch2_command_replied(BTSwitch2Command command, uint32_t address,
                               const uint8_t *data, size_t size) {
    // Match the echoed subcommand and SPI address so a late reply cannot
    // satisfy the next request on the same notification channel.
    // https://github.com/ndeadly/switch2_controller_research/blob/a3306b473acff0d6844fb1e288883a3940df0baf/commands.md#subcommand-0x04---memory-read
    if (!data || size < CommandHeaderSize || (unsigned)command >= sizeof(codes) / sizeof(codes[0]) ||
        data[0] != codes[command].command || data[1] != 0x01 || data[3] != codes[command].subcommand)
        return false;
    if (command != BT_SWITCH2_READ_CALIBRATION)
        return true;
    return size >= 16 + BT_SWITCH2_CALIBRATION_READ_SIZE &&
           data[8] == BT_SWITCH2_CALIBRATION_READ_SIZE && read32(data + 12) == address;
}

bool bt_switch2_parse_calibration_reply(uint32_t address, const uint8_t *data, size_t size,
                                       BTSwitch2StickCalibration *out) {
    return bt_switch2_command_replied(BT_SWITCH2_READ_CALIBRATION, address, data, size) &&
           bt_switch2_parse_calibration(data + 16, size - 16, out);
}
