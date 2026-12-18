// SPDX-License-Identifier: GPL-2.0-or-later
// Describes the virtual gamepad published by the daemon and encodes its reports.

#ifndef BT_SWITCH2_HID_H
#define BT_SWITCH2_HID_H

#include "BTSwitch2Protocol.h"

typedef enum {
    BT_SWITCH2_XBOX_LAYOUT,
    BT_SWITCH2_NINTENDO_LAYOUT
} BTSwitch2Layout;

typedef enum {
    BT_SWITCH2_GRIP_NONE = 0,
    BT_SWITCH2_GRIP_L3,
    BT_SWITCH2_GRIP_R3,
    BT_SWITCH2_GRIP_LB,
    BT_SWITCH2_GRIP_RB,
    BT_SWITCH2_GRIP_A,
    BT_SWITCH2_GRIP_B
} BTSwitch2GripMapping;

// Where a press of one of the extra buttons goes. The preference and status
// strings are "pad", "ace" and "none" (bt_switch2_parse_button_route).
//   PAD  the button's control on the virtual pad: Home is the Xbox Guide
//        (Button 13), C the spare Button 9. Capture has no control on the
//        pad (see the descriptor), so PAD on Capture reports nothing.
//   ACE  withheld from the pad; presses and releases go to BigSurf Ace in
//        the org.bigsurf.switch2.buttons notify word.
//   NONE withheld from the pad and not reported.
typedef enum {
    BT_SWITCH2_ROUTE_PAD = 0,
    BT_SWITCH2_ROUTE_ACE,
    BT_SWITCH2_ROUTE_NONE
} BTSwitch2ButtonRoute;

// The buttons with a route, in the order of BTSwitch2MappingConfig.routes and
// of the fields of the Ace press word.
typedef enum {
    BT_SWITCH2_EXTRA_CAPTURE = 0,
    BT_SWITCH2_EXTRA_HOME,
    BT_SWITCH2_EXTRA_C,
    BT_SWITCH2_EXTRA_COUNT
} BTSwitch2ExtraButton;

// A zeroed config routes every extra button to the pad; the daemon starts
// from bt_switch2_default_button_route instead.
typedef struct {
    BTSwitch2Layout layout;
    unsigned deadzone;
    BTSwitch2GripMapping gl_mapping;
    BTSwitch2GripMapping gr_mapping;
    BTSwitch2ButtonRoute routes[BT_SWITCH2_EXTRA_COUNT];
} BTSwitch2MappingConfig;

// Presses of Ace-routed buttons, kept by the daemon across input reports on
// its queue. A press is counted on the input where the button goes down while
// routed to Ace; a button that becomes Ace-routed while already down counts at
// its next press. Counts wrap at 15 bits.
typedef struct {
    uint32_t down;                                 // extra-button flags down in the last input
    uint32_t held;                                 // the Ace-routed subset of down
    uint16_t presses[BT_SWITCH2_EXTRA_COUNT];      // 0-0x7fff
} BTSwitch2AcePresses;

// Published over the org.bigsurf.switch2.state Darwin notification and JSON
// status file; values match the two-bit state field expected by BigSurf Ace.
typedef enum {
    BT_SWITCH2_SERVICE_IDLE = 0,
    BT_SWITCH2_SERVICE_PAIRING = 1,
    BT_SWITCH2_SERVICE_CONNECTING = 2,
    BT_SWITCH2_SERVICE_CONNECTED = 3
} BTSwitch2ServiceState;

// The pad presents as the Xbox Wireless Controller model 1708 on its BLE
// firmware (USB_DEVICE_ID_MS_XBOX_CONTROLLER_MODEL_1708_BLE in Linux
// hid-ids.h), a model without a Share button. macOS GameController picks the
// Xbox model, and with it the Share control, from the product ID; the
// descriptor in BTSwitch2HID.c explains what goes wrong under 0x0b13.
enum {
    BT_SWITCH2_HID_VENDOR_ID = 0x045e,
    BT_SWITCH2_HID_PRODUCT_ID = 0x0b20,
    BT_SWITCH2_HID_REPORT_ID = 1,
    BT_SWITCH2_HID_REPORT_SIZE = 17
};
extern const uint8_t bt_switch2_hid_descriptor[];
extern const size_t bt_switch2_hid_descriptor_size;

// Writes one complete report including its report ID into caller-owned storage.
// The decoded input, calibration and config need only remain valid during this
// call; a NULL config uses the Xbox layout, default deadzone, raw GL/GR and
// the default button routes. An extra button not routed to PAD is left out.
void bt_switch2_encode_hid_report(const BTSwitch2Input *input, const BTSwitch2Calibration *calibration,
                                  const BTSwitch2MappingConfig *config,
                                  uint8_t out[BT_SWITCH2_HID_REPORT_SIZE]);

// Parses a case-insensitive grip mapping preference name ("none", "l3", "r3",
// "lb", "rb", "a", "b"). Leaves out untouched when name is NULL or unknown.
bool bt_switch2_parse_grip_mapping(const char *name, BTSwitch2GripMapping *out);

// Returns the canonical lowercase preference/JSON string for mapping, or
// "none" for out-of-range values.
const char *bt_switch2_grip_mapping_name(BTSwitch2GripMapping mapping);

// The BTSwitch2Input button flag of an extra button, 0 when out of range.
uint32_t bt_switch2_extra_button_flag(BTSwitch2ExtraButton button);

// Capture goes to Ace (its action defaults to a screenshot there); Home and C
// go to the pad.
BTSwitch2ButtonRoute bt_switch2_default_button_route(BTSwitch2ExtraButton button);

// Parses a case-insensitive route name ("pad", "ace", "none") for button.
// Refuses "pad" for Capture, which has no pad control. Leaves out untouched
// when the name is NULL, unknown or refused.
bool bt_switch2_parse_button_route(BTSwitch2ExtraButton button, const char *name, BTSwitch2ButtonRoute *out);

// Returns the canonical lowercase preference/JSON string for route, or "none"
// for out-of-range values.
const char *bt_switch2_button_route_name(BTSwitch2ButtonRoute route);

// Feeds one input's buttons to the Ace press tracker under config's routes.
// Returns true when a count or a held bit changed, so the caller publishes the
// press word. Called with buttons 0 when the controller goes away, so no
// button stays held in Ace.
bool bt_switch2_track_ace_presses(BTSwitch2AcePresses *presses, uint32_t buttons,
                                  const BTSwitch2MappingConfig *config);

// Packs the notify state word of org.bigsurf.switch2.buttons:
//   bit 0       1 while the daemon publishes (0 = no daemon)
//   bits 1-15   pid & 0x7fff, so Ace sees a restarted daemon count from 0
//   bits 16-31  Capture, 32-47 Home, 48-63 C: bit 15 of each field is held,
//               bits 0-14 the press count
// A notify word keeps only the last value, so Ace runs the difference of the
// counts between two words it reads: posts it coalesces are neither lost nor
// doubled.
uint64_t bt_switch2_encode_ace_press_word(uint32_t pid, const BTSwitch2AcePresses *presses);

// Returns the canonical lowercase JSON state name, or "idle" for out-of-range
// values.
const char *bt_switch2_service_state_name(BTSwitch2ServiceState state);

// Packs daemon liveness, service state, pairing countdown (clamped to 255 s),
// remembered-device flag and PID into the 64-bit Darwin notify state word.
uint64_t bt_switch2_encode_notify_state(uint32_t pid, BTSwitch2ServiceState state,
                                        unsigned remaining_sec, bool has_remembered);

#endif
