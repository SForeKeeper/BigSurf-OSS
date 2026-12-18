// SPDX-License-Identifier: GPL-2.0-or-later
// Decodes Nintendo BLE advertisements, replies and notifications into the
// physical controls used by the virtual gamepad. The daemon owns all buffers.

#ifndef BT_SWITCH2_PROTOCOL_H
#define BT_SWITCH2_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern const char bt_switch2_service_uuid[];
extern const char bt_switch2_input_uuid[];
extern const char bt_switch2_pro_input_uuid[];
extern const char bt_switch2_command_uuid[];
extern const char bt_switch2_response_uuid[];
extern const char bt_switch2_rumble_uuid[];
extern const char bt_switch2_rumble_command_uuid[];
extern const char bt_switch2_headset_input_uuid[];

enum {
    BT_SWITCH2_VENDOR_ID = 0x057e,
    BT_SWITCH2_PRODUCT_ID = 0x2069,
    BT_SWITCH2_FACTORY_LEFT = 0x130a8,
    BT_SWITCH2_FACTORY_RIGHT = 0x130e8,
    BT_SWITCH2_USER_LEFT = 0x1fc042,
    BT_SWITCH2_USER_RIGHT = 0x1fc062,
    BT_SWITCH2_CALIBRATION_READ_SIZE = 11,
    BT_SWITCH2_COMMAND_MAX_SIZE = 16,
    BT_SWITCH2_REPORT_SIZE = 63,
    BT_SWITCH2_DEFAULT_DEADZONE = 5,
    BT_SWITCH2_MAX_DEADZONE = 25
};

// Flags use the common BLE report bit positions. The Pro-specific decoder maps
// its compact button field into the same representation.
enum {
    BT_SWITCH2_Y = 1u << 0,
    BT_SWITCH2_X = 1u << 1,
    BT_SWITCH2_B = 1u << 2,
    BT_SWITCH2_A = 1u << 3,
    BT_SWITCH2_R = 1u << 6,
    BT_SWITCH2_ZR = 1u << 7,
    BT_SWITCH2_MINUS = 1u << 8,
    BT_SWITCH2_PLUS = 1u << 9,
    BT_SWITCH2_R3 = 1u << 10,
    BT_SWITCH2_L3 = 1u << 11,
    BT_SWITCH2_HOME = 1u << 12,
    BT_SWITCH2_CAPTURE = 1u << 13,
    BT_SWITCH2_C = 1u << 14,
    BT_SWITCH2_DOWN = 1u << 16,
    BT_SWITCH2_UP = 1u << 17,
    BT_SWITCH2_RIGHT = 1u << 18,
    BT_SWITCH2_LEFT = 1u << 19,
    BT_SWITCH2_L = 1u << 22,
    BT_SWITCH2_ZL = 1u << 23,
    BT_SWITCH2_GR = 1u << 24,
    BT_SWITCH2_GL = 1u << 25
};

typedef enum {
    BT_SWITCH2_COMMON_REPORT,
    BT_SWITCH2_PRO_REPORT
} BTSwitch2ReportFormat;

typedef enum {
    BT_SWITCH2_FEATURE_INIT,
    BT_SWITCH2_FEATURE_ENABLE,
    BT_SWITCH2_PLAYER_LED,
    BT_SWITCH2_READ_CALIBRATION
} BTSwitch2Command;

typedef struct {
    uint16_t x;
    uint16_t y;
} BTSwitch2Stick;

typedef struct {
    uint32_t buttons;
    BTSwitch2Stick left;
    BTSwitch2Stick right;
} BTSwitch2Input;

// Travel is the positive distance in raw 12-bit counts on each side of center.
typedef struct {
    uint16_t center;
    uint16_t positive;
    uint16_t negative;
} BTSwitch2AxisCalibration;

typedef struct {
    BTSwitch2AxisCalibration x;
    BTSwitch2AxisCalibration y;
} BTSwitch2StickCalibration;

typedef struct {
    BTSwitch2StickCalibration left;
    BTSwitch2StickCalibration right;
} BTSwitch2Calibration;

extern const BTSwitch2Calibration bt_switch2_default_calibration;

// Expects the full CoreBluetooth manufacturer blob, including its company ID.
// An advertisement without that field must identify both service and Pro name.
bool bt_switch2_matches_advertisement(const uint8_t *data, size_t size,
                                      bool has_service, bool has_pro_name);

// The selected GATT characteristic determines format. Leaves out untouched
// when the borrowed packet cannot hold a complete report for that format.
bool bt_switch2_parse_input(BTSwitch2ReportFormat format, const uint8_t *data, size_t size,
                           BTSwitch2Input *out);

// Copies one SPI calibration block into out. A short, blank or out-of-range
// block leaves the caller's active calibration untouched.
bool bt_switch2_parse_calibration(const uint8_t *data, size_t size, BTSwitch2StickCalibration *out);

// Applies a per-direction percentage deadzone and rescales the remaining
// travel to the full signed HID range. Invalid calibration uses nominal travel.
int16_t bt_switch2_normalize_axis(uint16_t raw, BTSwitch2AxisCalibration calibration, unsigned deadzone);

// Returns the number of bytes written, or zero for an invalid command/address.
// Only calibration commands use address. Use PLAYER_LED for the keep-alive.
size_t bt_switch2_build_command(BTSwitch2Command command, uint32_t address,
                               uint8_t out[BT_SWITCH2_COMMAND_MAX_SIZE]);

// Correlates a successful reply to the command and, for SPI, its echoed address.
bool bt_switch2_command_replied(BTSwitch2Command command, uint32_t address,
                               const uint8_t *data, size_t size);

// Validates the SPI reply before copying its calibration out. Failure leaves
// out untouched, so the caller can try a factory block or keep nominal travel.
bool bt_switch2_parse_calibration_reply(uint32_t address, const uint8_t *data, size_t size,
                                       BTSwitch2StickCalibration *out);

#endif
