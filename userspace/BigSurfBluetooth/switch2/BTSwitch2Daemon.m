// SPDX-License-Identifier: GPL-2.0-or-later
// Scans through bluetoothd using CoreBluetooth and publishes one IOHIDUserDevice
// for the connected Pro Controller. BLE delegates, timers, Darwin notifications
// and signal sources share one serial queue. main waits for BLE and HID teardown
// on that queue. In --service mode the daemon stays idle until BigSurf Ace
// requests pairing/connect or remembered-mode auto-connect is configured.
// Settings, button routes included, come from org.bigsurf.switch2 at start and
// on org.bigsurf.switch2.settings; presses of Ace-routed buttons go out in the
// notify word of org.bigsurf.switch2.buttons.

#import <Foundation/Foundation.h>
#import <CoreBluetooth/CoreBluetooth.h>
#include <IOKit/hid/IOHIDDeviceKeys.h>
#include <IOKit/hidsystem/IOHIDUserDevice.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "BTSwitch2HID.h"

static CFStringRef const kSwitch2PrefsDomain = CFSTR("org.bigsurf.switch2");
static const char kSwitch2SettingsNotification[] = "org.bigsurf.switch2.settings";
static const char kSwitch2ControlNotification[] = "org.bigsurf.switch2.control";
static const char kSwitch2StateNotification[] = "org.bigsurf.switch2.state";
// Presses of the buttons routed to BigSurf Ace (bt_switch2_encode_ace_press_word).
// Posted on every press and release, apart from the state word, so a press
// costs Ace one notify read and no JSON parse.
static const char kSwitch2ButtonsNotification[] = "org.bigsurf.switch2.buttons";
// Preference keys of the extra-button routes, in BTSwitch2ExtraButton order.
static CFStringRef const kSwitch2RouteKeys[BT_SWITCH2_EXTRA_COUNT] = {
    CFSTR("CaptureRoute"), CFSTR("HomeRoute"), CFSTR("CRoute")
};
// Status JSON keys of the same routes.
static NSString *const kSwitch2RouteJSONKeys[BT_SWITCH2_EXTRA_COUNT] = {
    @"captureRoute", @"homeRoute", @"cRoute"
};
static const char kSwitch2StatusPath[] = "/var/run/bigsurf-switch2.json";
static const char kSwitch2StatusTmpPath[] = "/var/run/bigsurf-switch2.json.tmp";

enum {
    kPairingTimeoutSec = 60,
    kConnectTimeoutSec = 30
};

typedef struct {
    BTSwitch2MappingConfig mapping;
    bool listOnly;
    bool verbose;
    bool serviceMode;
    bool pairOnce;
} Options;

typedef NS_ENUM(NSUInteger, ConnectionMode) {
    ConnectionModeManual,
    ConnectionModeRemembered
};

typedef NS_ENUM(NSUInteger, ServiceScanMode) {
    ScanNone,
    ScanPairing,
    ScanConnect,
    ScanRemembered
};

typedef NS_ENUM(NSUInteger, ConnectionState) {
    ConnectionIdle,
    ConnectionDiscovering,
    ConnectionSubscribing,
    ConnectionInitializing,
    ConnectionStreaming,
    ConnectionClosing
};

typedef NS_ENUM(NSUInteger, InitStep) {
    InitUserLeft,
    InitFactoryLeft,
    InitUserRight,
    InitFactoryRight,
    InitPlayerLED,
    InitFeatureMask,
    InitFeatureEnable,
    InitComplete
};

@interface BTSwitch2Daemon : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate>
- (instancetype)initWithOptions:(Options)options queue:(dispatch_queue_t)queue done:(dispatch_semaphore_t)done;
- (void)start;
- (void)stopWithStatus:(int)status;
@property(nonatomic, readonly) int status;
@end

@implementation BTSwitch2Daemon {
    Options _options;
    BTSwitch2MappingConfig _mappingConfig;
    ConnectionMode _connectionMode;
    ServiceScanMode _scanMode;
    NSString *_rememberedUUID;
    NSString *_controllerName;
    unsigned _pairingRemainingSec;
    int64_t _lastProcessedSeq;
    BOOL _suppressAutoReconnect;
    BOOL _connectingFromPairing;
    BOOL _connectingFromCommand;
    dispatch_queue_t _queue;
    dispatch_semaphore_t _done;
    dispatch_group_t _hidCancellations;
    CBCentralManager *_central;
    CBPeripheral *_peripheral;
    CBCharacteristic *_input;
    CBCharacteristic *_command;
    CBCharacteristic *_response;
    CBUUID *_serviceUUID;
    CBUUID *_inputUUID;
    CBUUID *_proInputUUID;
    CBUUID *_commandUUID;
    CBUUID *_responseUUID;
    NSMutableSet<NSUUID *> *_listed;
    ConnectionState _state;
    BTSwitch2ReportFormat _format;
    BTSwitch2Calibration _calibration;
    InitStep _step;
    BTSwitch2Command _pendingCommand;
    uint32_t _pendingAddress;
    NSData *_pendingWrite;
    NSUInteger _deadlineGeneration;
    dispatch_source_t _keepalive;
    dispatch_source_t _scanTimer;
    int _stateToken;
    int _settingsToken;
    int _controlToken;
    int _buttonsToken;
    BTSwitch2AcePresses _acePresses;
    IOHIDUserDeviceRef _hid;
    BOOL _stopping;
    BOOL _finished;
    BOOL _reportedInputError;
    BOOL _reportedHIDError;
}

static CBUUID *uuid(const char *text) {
    return [CBUUID UUIDWithString:[NSString stringWithUTF8String:text]];
}

static id copyPrefValue(CFStringRef key) {
    return CFBridgingRelease(CFPreferencesCopyValue(key, kSwitch2PrefsDomain,
                                                    kCFPreferencesAnyUser,
                                                    kCFPreferencesCurrentHost));
}

static bool writeAtomicFile(const char *tmpPath, const char *finalPath, const void *bytes, size_t length) {
    int fd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0)
        return false;
    // Enforce 0644 regardless of launchd umask so non-root UI clients can read it.
    (void)fchmod(fd, 0644);
    const uint8_t *cursor = (const uint8_t *)bytes;
    size_t remaining = length;
    while (remaining > 0) {
        ssize_t written = write(fd, cursor, remaining);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            unlink(tmpPath);
            return false;
        }
        cursor += (size_t)written;
        remaining -= (size_t)written;
    }
    if (close(fd) != 0) {
        unlink(tmpPath);
        return false;
    }
    if (rename(tmpPath, finalPath) != 0) {
        unlink(tmpPath);
        return false;
    }
    return true;
}

- (instancetype)initWithOptions:(Options)options queue:(dispatch_queue_t)queue done:(dispatch_semaphore_t)done {
    self = [super init];
    if (self) {
        _options = options;
        _mappingConfig = options.mapping;
        _connectionMode = ConnectionModeManual;
        _scanMode = ScanNone;
        _stateToken = NOTIFY_TOKEN_INVALID;
        _settingsToken = NOTIFY_TOKEN_INVALID;
        _controlToken = NOTIFY_TOKEN_INVALID;
        _buttonsToken = NOTIFY_TOKEN_INVALID;
        _queue = queue;
        _done = done;
        _hidCancellations = dispatch_group_create();
        _listed = [NSMutableSet set];
        _serviceUUID = uuid(bt_switch2_service_uuid);
        _inputUUID = uuid(bt_switch2_input_uuid);
        _proInputUUID = uuid(bt_switch2_pro_input_uuid);
        _commandUUID = uuid(bt_switch2_command_uuid);
        _responseUUID = uuid(bt_switch2_response_uuid);
    }
    return self;
}

- (void)loadSettings {
    CFPreferencesSynchronize(kSwitch2PrefsDomain, kCFPreferencesAnyUser, kCFPreferencesCurrentHost);

    id modeObj = copyPrefValue(CFSTR("ConnectionMode"));
    if ([modeObj isKindOfClass:[NSString class]] &&
        [(NSString *)modeObj caseInsensitiveCompare:@"remembered"] == NSOrderedSame) {
        _connectionMode = ConnectionModeRemembered;
    } else {
        _connectionMode = ConnectionModeManual;
    }

    id layoutObj = copyPrefValue(CFSTR("Layout"));
    if ([layoutObj isKindOfClass:[NSString class]] &&
        [(NSString *)layoutObj caseInsensitiveCompare:@"nintendo"] == NSOrderedSame) {
        _mappingConfig.layout = BT_SWITCH2_NINTENDO_LAYOUT;
    } else {
        _mappingConfig.layout = BT_SWITCH2_XBOX_LAYOUT;
    }

    id deadzoneObj = copyPrefValue(CFSTR("Deadzone"));
    unsigned deadzone = BT_SWITCH2_DEFAULT_DEADZONE;
    if ([deadzoneObj isKindOfClass:[NSNumber class]]) {
        long long raw = [(NSNumber *)deadzoneObj longLongValue];
        if (raw < 0)
            deadzone = 0;
        else if (raw > BT_SWITCH2_MAX_DEADZONE)
            deadzone = BT_SWITCH2_MAX_DEADZONE;
        else
            deadzone = (unsigned)raw;
    }
    _mappingConfig.deadzone = deadzone;

    BTSwitch2GripMapping gl = BT_SWITCH2_GRIP_NONE;
    id glObj = copyPrefValue(CFSTR("GLMapping"));
    if ([glObj isKindOfClass:[NSString class]])
        bt_switch2_parse_grip_mapping([(NSString *)glObj UTF8String], &gl);
    _mappingConfig.gl_mapping = gl;

    BTSwitch2GripMapping gr = BT_SWITCH2_GRIP_NONE;
    id grObj = copyPrefValue(CFSTR("GRMapping"));
    if ([grObj isKindOfClass:[NSString class]])
        bt_switch2_parse_grip_mapping([(NSString *)grObj UTF8String], &gr);
    _mappingConfig.gr_mapping = gr;

    // A missing or unusable value (Capture on "pad" included) keeps the
    // button's default route, as the other settings keep theirs.
    for (unsigned i = 0; i < BT_SWITCH2_EXTRA_COUNT; ++i) {
        BTSwitch2ButtonRoute route = bt_switch2_default_button_route((BTSwitch2ExtraButton)i);
        id routeObj = copyPrefValue(kSwitch2RouteKeys[i]);
        if ([routeObj isKindOfClass:[NSString class]])
            bt_switch2_parse_button_route((BTSwitch2ExtraButton)i, [(NSString *)routeObj UTF8String], &route);
        _mappingConfig.routes[i] = route;
    }

    id rememberedObj = copyPrefValue(CFSTR("RememberedUUID"));
    if ([rememberedObj isKindOfClass:[NSString class]]) {
        NSString *trimmed = [(NSString *)rememberedObj stringByTrimmingCharactersInSet:
                             [NSCharacterSet whitespaceAndNewlineCharacterSet]];
        _rememberedUUID = trimmed.length ? trimmed : nil;
    } else {
        _rememberedUUID = nil;
    }
}

- (void)saveRememberedUUID:(NSString *)uuidString {
    _rememberedUUID = uuidString.length ? [uuidString copy] : nil;
    CFPreferencesSetValue(CFSTR("RememberedUUID"), (__bridge CFPropertyListRef)_rememberedUUID,
                          kSwitch2PrefsDomain, kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
    CFPreferencesSynchronize(kSwitch2PrefsDomain, kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
}

- (BTSwitch2ServiceState)currentServiceState {
    if (_state == ConnectionStreaming)
        return BT_SWITCH2_SERVICE_CONNECTED;
    if (_state == ConnectionDiscovering || _state == ConnectionSubscribing || _state == ConnectionInitializing)
        return BT_SWITCH2_SERVICE_CONNECTING;
    if (_scanMode == ScanPairing)
        return BT_SWITCH2_SERVICE_PAIRING;
    if (_scanMode == ScanConnect)
        return BT_SWITCH2_SERVICE_CONNECTING;
    return BT_SWITCH2_SERVICE_IDLE;
}

- (void)publishState {
    if (!_options.serviceMode || _stopping)
        return;
    BTSwitch2ServiceState svcState = [self currentServiceState];
    unsigned remaining = (_scanMode == ScanPairing && _state == ConnectionIdle) ? _pairingRemainingSec : 0;
    bool hasRemembered = _rememberedUUID.length > 0;
    if (_stateToken != NOTIFY_TOKEN_INVALID) {
        uint64_t encoded = bt_switch2_encode_notify_state((uint32_t)getpid(), svcState, remaining, hasRemembered);
        notify_set_state(_stateToken, encoded);
        notify_post(kSwitch2StateNotification);
    }

    NSString *inputMode = @"";
    if (_state == ConnectionStreaming)
        inputMode = (_format == BT_SWITCH2_COMMON_REPORT) ? @"common" : @"pro";
    NSMutableDictionary *payload = [@{
        @"pid": @(getpid()),
        @"state": [NSString stringWithUTF8String:bt_switch2_service_state_name(svcState)],
        @"pairingRemainingSec": @(remaining),
        @"controllerName": _controllerName ?: @"",
        @"controllerUUID": _peripheral ? (_peripheral.identifier.UUIDString ?: @"") : @"",
        @"rememberedUUID": _rememberedUUID ?: @"",
        @"connectionMode": (_connectionMode == ConnectionModeRemembered) ? @"remembered" : @"manual",
        @"layout": (_mappingConfig.layout == BT_SWITCH2_NINTENDO_LAYOUT) ? @"nintendo" : @"xbox",
        @"deadzone": @(_mappingConfig.deadzone),
        @"glMapping": [NSString stringWithUTF8String:bt_switch2_grip_mapping_name(_mappingConfig.gl_mapping)],
        @"grMapping": [NSString stringWithUTF8String:bt_switch2_grip_mapping_name(_mappingConfig.gr_mapping)],
        @"inputMode": inputMode
    } mutableCopy];
    for (unsigned i = 0; i < BT_SWITCH2_EXTRA_COUNT; ++i)
        payload[kSwitch2RouteJSONKeys[i]] = [NSString stringWithUTF8String:bt_switch2_button_route_name(_mappingConfig.routes[i])];
    NSError *error = nil;
    NSData *json = [NSJSONSerialization dataWithJSONObject:payload
                                                   options:NSJSONWritingSortedKeys
                                                     error:&error];
    if (!json) {
        NSLog(@"bigsurf-switch2: failed to encode status JSON: %@", error.localizedDescription);
        return;
    }
    if (!writeAtomicFile(kSwitch2StatusTmpPath, kSwitch2StatusPath, json.bytes, json.length) && _options.verbose)
        NSLog(@"bigsurf-switch2: failed to write %s (%s)", kSwitch2StatusPath, strerror(errno));
}

// Runs on the daemon queue after an input or a disconnect changed the Ace
// press tracker. Service mode only: without --service nothing observes it.
- (void)publishAcePresses {
    if (!_options.serviceMode || _buttonsToken == NOTIFY_TOKEN_INVALID)
        return;
    notify_set_state(_buttonsToken, bt_switch2_encode_ace_press_word((uint32_t)getpid(), &_acePresses));
    notify_post(kSwitch2ButtonsNotification);
}

- (void)cancelScanTimer {
    if (_scanTimer) {
        dispatch_source_cancel(_scanTimer);
        _scanTimer = nil;
    }
    _pairingRemainingSec = 0;
}

// Invoked on the daemon queue after main has installed its signal sources.
- (void)start {
    if (_stopping)
        return;
    if (_options.serviceMode) {
        notify_register_check(kSwitch2StateNotification, &_stateToken);
        notify_register_check(kSwitch2ButtonsNotification, &_buttonsToken);
        __weak BTSwitch2Daemon *weakSelf = self;
        notify_register_dispatch(kSwitch2SettingsNotification, &_settingsToken, _queue, ^(int token) {
            (void)token;
            [weakSelf handleSettingsNotification];
        });
        notify_register_dispatch(kSwitch2ControlNotification, &_controlToken, _queue, ^(int token) {
            (void)token;
            [weakSelf handleControlNotification];
        });
        [self loadSettings];
        // Record the existing command sequence on startup so a stale command
        // left in preferences before a reboot is never replayed automatically.
        id seqObj = copyPrefValue(CFSTR("PendingCommandSeq"));
        _lastProcessedSeq = [seqObj isKindOfClass:[NSNumber class]] ? [(NSNumber *)seqObj longLongValue] : 0;
        if (_connectionMode == ConnectionModeRemembered && _rememberedUUID.length > 0)
            _scanMode = ScanRemembered;
        else
            _scanMode = ScanNone;
        [self publishState];
        [self publishAcePresses];
    }
    _central = [[CBCentralManager alloc] initWithDelegate:self
                                                  queue:_queue
                                                options:@{CBCentralManagerOptionShowPowerAlertKey: @NO}];
}

- (void)after:(int64_t)delay perform:(void (^)(BTSwitch2Daemon *))action {
    NSUInteger generation = ++_deadlineGeneration;
    __weak BTSwitch2Daemon *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay), _queue, ^{
        BTSwitch2Daemon *daemon = weakSelf;
        if (daemon && daemon->_deadlineGeneration == generation)
            action(daemon);
    });
}

- (void)startScan {
    if (_stopping || _peripheral || _central.state != CBManagerStatePoweredOn || _central.isScanning)
        return;
    if (_options.serviceMode && _scanMode == ScanNone)
        return;
    // The standard Sync-button advertisement identifies the pad in its
    // manufacturer field, so a service-only CoreBluetooth filter can miss it.
    [_central scanForPeripheralsWithServices:nil options:nil];
    if (_options.serviceMode) {
        if (_scanMode == ScanPairing)
            NSLog(@"bigsurf-switch2: scanning for Switch 2 Pro Controllers (pairing window %us)", _pairingRemainingSec);
        else if (_scanMode == ScanConnect || _scanMode == ScanRemembered)
            NSLog(@"bigsurf-switch2: scanning for remembered controller %@", _rememberedUUID);
    } else {
        NSLog(@"bigsurf-switch2: scanning for Switch 2 Pro Controllers");
    }
}

- (void)beginPairingWindow {
    [self cancelScanTimer];
    _suppressAutoReconnect = NO;
    _scanMode = ScanPairing;
    _pairingRemainingSec = kPairingTimeoutSec;

    _scanTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _queue);
    dispatch_source_set_timer(_scanTimer, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                              NSEC_PER_SEC, 50 * NSEC_PER_MSEC);
    __weak BTSwitch2Daemon *weakSelf = self;
    dispatch_source_set_event_handler(_scanTimer, ^{
        BTSwitch2Daemon *daemon = weakSelf;
        if (!daemon || daemon->_stopping || daemon->_scanMode != ScanPairing)
            return;
        if (daemon->_pairingRemainingSec > 1) {
            --daemon->_pairingRemainingSec;
            [daemon publishState];
            return;
        }
        [daemon cancelScanTimer];
        daemon->_scanMode = ScanNone;
        [daemon->_central stopScan];
        NSLog(@"bigsurf-switch2: pairing window expired");
        if (daemon->_options.pairOnce && !daemon->_options.serviceMode) {
            [daemon stopWithStatus:1];
            return;
        }
        if (daemon->_options.serviceMode &&
            daemon->_connectionMode == ConnectionModeRemembered &&
            daemon->_rememberedUUID.length > 0 &&
            !daemon->_suppressAutoReconnect) {
            daemon->_scanMode = ScanRemembered;
            [daemon startScan];
        }
        [daemon publishState];
    });
    dispatch_activate(_scanTimer);

    if (_peripheral) {
        _connectingFromPairing = NO;
        _connectingFromCommand = NO;
        [self endConnection:@"disconnecting current controller to pair"];
    } else {
        [self startScan];
    }
    [self publishState];
}

- (void)beginConnectWindow {
    if (_rememberedUUID.length == 0) {
        NSLog(@"bigsurf-switch2: connect ignored because no controller is remembered");
        [self publishState];
        return;
    }
    if (_peripheral && _state == ConnectionStreaming &&
        [_peripheral.identifier.UUIDString caseInsensitiveCompare:_rememberedUUID] == NSOrderedSame) {
        [self publishState];
        return;
    }
    [self cancelScanTimer];
    _suppressAutoReconnect = NO;
    _scanMode = ScanConnect;

    _scanTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _queue);
    dispatch_source_set_timer(_scanTimer, dispatch_time(DISPATCH_TIME_NOW, kConnectTimeoutSec * (int64_t)NSEC_PER_SEC),
                              DISPATCH_TIME_FOREVER, 100 * NSEC_PER_MSEC);
    __weak BTSwitch2Daemon *weakSelf = self;
    dispatch_source_set_event_handler(_scanTimer, ^{
        BTSwitch2Daemon *daemon = weakSelf;
        if (!daemon || daemon->_stopping || daemon->_scanMode != ScanConnect)
            return;
        [daemon cancelScanTimer];
        daemon->_scanMode = ScanNone;
        [daemon->_central stopScan];
        NSLog(@"bigsurf-switch2: targeted connect to %@ timed out", daemon->_rememberedUUID);
        if (daemon->_connectionMode == ConnectionModeRemembered &&
            daemon->_rememberedUUID.length > 0 &&
            !daemon->_suppressAutoReconnect) {
            daemon->_scanMode = ScanRemembered;
            [daemon startScan];
        }
        [daemon publishState];
    });
    dispatch_activate(_scanTimer);

    if (_peripheral) {
        _connectingFromPairing = NO;
        _connectingFromCommand = NO;
        [self endConnection:@"disconnecting current controller before targeted connect"];
    } else {
        [self startScan];
    }
    [self publishState];
}

- (void)handleSettingsNotification {
    if (_stopping || !_options.serviceMode)
        return;
    [self loadSettings];
    _suppressAutoReconnect = NO;
    if (!_peripheral) {
        if (_connectionMode == ConnectionModeRemembered && _rememberedUUID.length > 0) {
            if (_scanMode == ScanNone) {
                _scanMode = ScanRemembered;
                [self startScan];
            }
        } else if (_scanMode == ScanRemembered) {
            _scanMode = ScanNone;
            [_central stopScan];
        }
    }
    [self publishState];
}

- (void)handleControlNotification {
    if (_stopping || !_options.serviceMode)
        return;
    CFPreferencesSynchronize(kSwitch2PrefsDomain, kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
    id seqObj = copyPrefValue(CFSTR("PendingCommandSeq"));
    int64_t seq = [seqObj isKindOfClass:[NSNumber class]] ? [(NSNumber *)seqObj longLongValue] : 0;
    if (seq <= _lastProcessedSeq)
        return;
    _lastProcessedSeq = seq;

    id cmdObj = copyPrefValue(CFSTR("PendingCommand"));
    NSString *command = [cmdObj isKindOfClass:[NSString class]] ? [(NSString *)cmdObj lowercaseString] : @"";
    [self loadSettings];

    if ([command isEqualToString:@"pair"]) {
        [self beginPairingWindow];
    } else if ([command isEqualToString:@"connect"]) {
        [self beginConnectWindow];
    } else if ([command isEqualToString:@"cancel"]) {
        [self cancelScanTimer];
        _scanMode = ScanNone;
        [_central stopScan];
        if (_peripheral && _state != ConnectionStreaming && _state != ConnectionClosing) {
            _connectingFromPairing = NO;
            _connectingFromCommand = NO;
            [self endConnection:@"connection cancelled"];
        }
        [self publishState];
    } else if ([command isEqualToString:@"disconnect"]) {
        _suppressAutoReconnect = YES;
        [self cancelScanTimer];
        _scanMode = ScanNone;
        _connectingFromPairing = NO;
        _connectingFromCommand = NO;
        [_central stopScan];
        if (_peripheral)
            [self endConnection:@"disconnected by request"];
        [self publishState];
    } else if ([command isEqualToString:@"forget"]) {
        _suppressAutoReconnect = YES;
        [self cancelScanTimer];
        _scanMode = ScanNone;
        _connectingFromPairing = NO;
        _connectingFromCommand = NO;
        [_central stopScan];
        [self saveRememberedUUID:nil];
        if (_peripheral)
            [self endConnection:@"controller forgotten"];
        [self publishState];
    } else {
        NSLog(@"bigsurf-switch2: ignored unknown control command '%@'", command);
    }
}

- (void)finishStop {
    if (_finished)
        return;
    _finished = YES;
    ++_deadlineGeneration;
    [self cancelScanTimer];
    if (_options.serviceMode) {
        if (_settingsToken != NOTIFY_TOKEN_INVALID) {
            notify_cancel(_settingsToken);
            _settingsToken = NOTIFY_TOKEN_INVALID;
        }
        if (_controlToken != NOTIFY_TOKEN_INVALID) {
            notify_cancel(_controlToken);
            _controlToken = NOTIFY_TOKEN_INVALID;
        }
        if (_stateToken != NOTIFY_TOKEN_INVALID) {
            notify_set_state(_stateToken, 0);
            notify_post(kSwitch2StateNotification);
            notify_cancel(_stateToken);
            _stateToken = NOTIFY_TOKEN_INVALID;
        }
        if (_buttonsToken != NOTIFY_TOKEN_INVALID) {
            notify_set_state(_buttonsToken, 0);
            notify_post(kSwitch2ButtonsNotification);
            notify_cancel(_buttonsToken);
            _buttonsToken = NOTIFY_TOKEN_INVALID;
        }
        unlink(kSwitch2StatusPath);
    }
    _peripheral.delegate = nil;
    _peripheral = nil;
    _controllerName = nil;
    _central.delegate = nil;
    dispatch_semaphore_t done = _done;
    dispatch_group_notify(_hidCancellations, _queue, ^{
        dispatch_semaphore_signal(done);
    });
}

- (void)removeGamepad {
    if (_hid) {
        IOHIDUserDeviceCancel(_hid);
        _hid = NULL;
    }
}

- (void)clearSession {
    ++_deadlineGeneration;
    if (_keepalive) {
        dispatch_source_cancel(_keepalive);
        _keepalive = nil;
    }
    [self removeGamepad];
    // No input follows a lost session, so release whatever Ace still holds.
    if (bt_switch2_track_ace_presses(&_acePresses, 0, &_mappingConfig))
        [self publishAcePresses];
    _input = nil;
    _command = nil;
    _response = nil;
    _pendingWrite = nil;
    _reportedInputError = NO;
    _reportedHIDError = NO;
}

// Signals and terminal framework errors arrive on the daemon queue. Await
// disconnect when Bluetooth can deliver it, with a bound for adapter loss.
- (void)stopWithStatus:(int)status {
    if (_stopping)
        return;
    _stopping = YES;
    _status = status;
    [self cancelScanTimer];
    [_central stopScan];
    [self clearSession];
    if (_peripheral && _peripheral.state != CBPeripheralStateDisconnected) {
        [_central cancelPeripheralConnection:_peripheral];
        [self after:NSEC_PER_SEC perform:^(BTSwitch2Daemon *daemon) {
            [daemon finishStop];
        }];
    } else {
        [self finishStop];
    }
}

- (void)endConnection:(NSString *)reason {
    NSLog(@"bigsurf-switch2: %@", reason);
    [self clearSession];
    _state = ConnectionClosing;
    [_central cancelPeripheralConnection:_peripheral];
}

- (void)requireProgress {
    [self after:10 * NSEC_PER_SEC perform:^(BTSwitch2Daemon *daemon) {
        [daemon endConnection:@"BLE connection setup timed out"];
    }];
}

// CBCentralManager and CBPeripheral delegate callbacks run on _queue.
- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    if (_stopping)
        return;
    switch (central.state) {
    case CBManagerStatePoweredOn:
        if (_options.serviceMode) {
            if (_scanMode == ScanNone &&
                _connectionMode == ConnectionModeRemembered &&
                _rememberedUUID.length > 0 &&
                !_suppressAutoReconnect) {
                _scanMode = ScanRemembered;
            }
            if (_scanMode != ScanNone)
                [self startScan];
            [self publishState];
        } else if (_options.pairOnce) {
            [self beginPairingWindow];
        } else {
            [self startScan];
        }
        break;
    case CBManagerStateUnauthorized:
        NSLog(@"bigsurf-switch2: Bluetooth access denied");
        [self stopWithStatus:1];
        break;
    case CBManagerStateUnsupported:
        NSLog(@"bigsurf-switch2: Bluetooth LE unavailable");
        [self stopWithStatus:1];
        break;
    default:
        [self clearSession];
        _peripheral.delegate = nil;
        _peripheral = nil;
        _controllerName = nil;
        _state = ConnectionIdle;
        if (central.state == CBManagerStatePoweredOff)
            NSLog(@"bigsurf-switch2: waiting for Bluetooth to power on");
        [self publishState];
        break;
    }
}

- (void)centralManager:(CBCentralManager *)central didDiscoverPeripheral:(CBPeripheral *)peripheral
     advertisementData:(NSDictionary<NSString *, id> *)advertisement RSSI:(NSNumber *)rssi {
    if (_stopping || _peripheral)
        return;
    if (_options.serviceMode) {
        if (_scanMode == ScanNone) {
            [central stopScan];
            return;
        }
        // Only an active pairing window may connect to an unknown peripheral.
        if (_scanMode == ScanRemembered || _scanMode == ScanConnect) {
            if (!_rememberedUUID.length ||
                [peripheral.identifier.UUIDString caseInsensitiveCompare:_rememberedUUID] != NSOrderedSame) {
                return;
            }
        }
    }
    NSData *manufacturer = advertisement[CBAdvertisementDataManufacturerDataKey];
    NSArray<CBUUID *> *services = advertisement[CBAdvertisementDataServiceUUIDsKey];
    NSArray<CBUUID *> *overflow = advertisement[CBAdvertisementDataOverflowServiceUUIDsKey];
    NSString *name = advertisement[CBAdvertisementDataLocalNameKey] ?: peripheral.name ?: @"";
    BOOL proName = [name caseInsensitiveCompare:@"Pro Controller"] == NSOrderedSame ||
                   [name caseInsensitiveCompare:@"Pro Controller 2"] == NSOrderedSame ||
                   [name caseInsensitiveCompare:@"Switch 2 Pro Controller"] == NSOrderedSame;
    if (!bt_switch2_matches_advertisement(manufacturer.bytes, manufacturer.length,
                                          [services containsObject:_serviceUUID] || [overflow containsObject:_serviceUUID],
                                          proName))
        return;
    if (_options.listOnly) {
        if (![_listed containsObject:peripheral.identifier]) {
            [_listed addObject:peripheral.identifier];
            printf("057E:2069  %s  %s  RSSI %d dBm\n", peripheral.identifier.UUIDString.UTF8String,
                   name.length ? name.UTF8String : "Switch 2 Pro Controller", rssi.intValue);
            fflush(stdout);
        }
        return;
    }
    NSNumber *connectable = advertisement[CBAdvertisementDataIsConnectable];
    if (connectable && !connectable.boolValue)
        return;
    _connectingFromPairing = (_scanMode == ScanPairing) || _options.pairOnce;
    _connectingFromCommand = (_scanMode == ScanConnect);
    if (_scanMode == ScanPairing || _scanMode == ScanConnect)
        [self cancelScanTimer];
    _peripheral = peripheral;
    _controllerName = name.length ? [name copy] : @"Switch 2 Pro Controller";
    _state = ConnectionDiscovering;
    _calibration = bt_switch2_default_calibration;
    [central stopScan];
    NSLog(@"bigsurf-switch2: connecting to %@", peripheral.identifier.UUIDString);
    [central connectPeripheral:peripheral options:nil];
    [self requireProgress];
    [self publishState];
}

- (void)centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)peripheral {
    if (peripheral != _peripheral || _stopping || _state != ConnectionDiscovering)
        return;
    (void)central;
    peripheral.delegate = self;
    [peripheral discoverServices:@[_serviceUUID]];
    [self requireProgress];
}

- (void)disconnected:(CBPeripheral *)peripheral error:(NSError *)error {
    if (peripheral != _peripheral)
        return;
    [self clearSession];
    peripheral.delegate = nil;
    _peripheral = nil;
    _controllerName = nil;
    _state = ConnectionIdle;
    if (_stopping) {
        [self finishStop];
        return;
    }
    NSLog(@"bigsurf-switch2: disconnected%@", error ? [@": " stringByAppendingString:error.localizedDescription] : @"");

    if (_options.serviceMode) {
        if (_connectingFromPairing || _connectingFromCommand) {
            _connectingFromPairing = NO;
            _connectingFromCommand = NO;
            _scanMode = ScanNone;
            [self cancelScanTimer];
        }
        if (_scanMode == ScanPairing || _scanMode == ScanConnect) {
            // A new pair/connect command disconnected the previous controller.
            [self startScan];
        } else if (_connectionMode == ConnectionModeRemembered &&
                   _rememberedUUID.length > 0 &&
                   !_suppressAutoReconnect) {
            _scanMode = ScanRemembered;
            [self after:NSEC_PER_SEC perform:^(BTSwitch2Daemon *daemon) {
                if (daemon->_scanMode == ScanRemembered)
                    [daemon startScan];
            }];
        }
        [self publishState];
        return;
    }

    if (_options.pairOnce) {
        [self stopWithStatus:0];
        return;
    }
    [self after:NSEC_PER_SEC perform:^(BTSwitch2Daemon *daemon) {
        [daemon startScan];
    }];
}

- (void)centralManager:(CBCentralManager *)central didDisconnectPeripheral:(CBPeripheral *)peripheral
                 error:(NSError *)error {
    (void)central;
    [self disconnected:peripheral error:error];
}

- (void)centralManager:(CBCentralManager *)central didFailToConnectPeripheral:(CBPeripheral *)peripheral
                 error:(NSError *)error {
    (void)central;
    [self disconnected:peripheral error:error];
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error {
    if (peripheral != _peripheral || _state != ConnectionDiscovering || _stopping)
        return;
    if (!error) {
        for (CBService *service in peripheral.services) {
            if ([service.UUID isEqual:_serviceUUID]) {
                [peripheral discoverCharacteristics:@[_inputUUID, _proInputUUID, _commandUUID, _responseUUID]
                                          forService:service];
                [self requireProgress];
                return;
            }
        }
    }
    [self endConnection:error.localizedDescription ?: @"Nintendo GATT service missing"];
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverCharacteristicsForService:(CBService *)service
              error:(NSError *)error {
    if (peripheral != _peripheral || _state != ConnectionDiscovering || _stopping)
        return;
    CBCharacteristic *common = nil;
    CBCharacteristic *pro = nil;
    for (CBCharacteristic *characteristic in service.characteristics) {
        CBCharacteristicProperties properties = characteristic.properties;
        if ([characteristic.UUID isEqual:_inputUUID] && (properties & CBCharacteristicPropertyNotify))
            common = characteristic;
        else if ([characteristic.UUID isEqual:_proInputUUID] && (properties & CBCharacteristicPropertyNotify))
            pro = characteristic;
        else if ([characteristic.UUID isEqual:_commandUUID] && (properties & CBCharacteristicPropertyWriteWithoutResponse))
            _command = characteristic;
        else if ([characteristic.UUID isEqual:_responseUUID] && (properties & CBCharacteristicPropertyNotify))
            _response = characteristic;
    }
    _input = common ?: pro;
    _format = common ? BT_SWITCH2_COMMON_REPORT : BT_SWITCH2_PRO_REPORT;
    if (error || !_input || !_command || !_response) {
        [self endConnection:error.localizedDescription ?: @"Nintendo GATT characteristics missing"];
        return;
    }
    _state = ConnectionSubscribing;
    [peripheral setNotifyValue:YES forCharacteristic:_response];
    [peripheral setNotifyValue:YES forCharacteristic:_input];
    [self requireProgress];
}

- (void)peripheral:(CBPeripheral *)peripheral didUpdateNotificationStateForCharacteristic:(CBCharacteristic *)characteristic
              error:(NSError *)error {
    if (peripheral != _peripheral || _state != ConnectionSubscribing || _stopping)
        return;
    if (error || !characteristic.isNotifying) {
        [self endConnection:error.localizedDescription ?: @"Nintendo GATT subscription refused"];
        return;
    }
    // The write has no ATT reply. Its Nintendo acknowledgement can arrive
    // as soon as the frame is written, so wait for the subscription callback.
    if (_input.isNotifying && _response.isNotifying) {
        _state = ConnectionInitializing;
        _step = InitUserLeft;
        [self sendInitStep];
    }
}

- (void)writePendingFrame {
    if (_pendingWrite && _peripheral.canSendWriteWithoutResponse) {
        [_peripheral writeValue:_pendingWrite forCharacteristic:_command type:CBCharacteristicWriteWithoutResponse];
        _pendingWrite = nil;
    }
}

- (void)peripheralIsReadyToSendWriteWithoutResponse:(CBPeripheral *)peripheral {
    if (peripheral == _peripheral && _state == ConnectionInitializing && !_stopping)
        [self writePendingFrame];
}

// Read user calibration with a factory fallback for each stick, set the
// player LED, then complete the feature-mask handshake before publishing HID.
- (void)sendInitStep {
    static const uint32_t addresses[] = {
        BT_SWITCH2_USER_LEFT, BT_SWITCH2_FACTORY_LEFT, BT_SWITCH2_USER_RIGHT, BT_SWITCH2_FACTORY_RIGHT
    };
    static const BTSwitch2Command commands[] = {
        BT_SWITCH2_PLAYER_LED, BT_SWITCH2_FEATURE_INIT, BT_SWITCH2_FEATURE_ENABLE
    };
    if (_step == InitComplete) {
        [self startStreaming];
        return;
    }
    BOOL calibration = _step < InitPlayerLED;
    _pendingCommand = calibration ? BT_SWITCH2_READ_CALIBRATION : commands[_step - InitPlayerLED];
    _pendingAddress = calibration ? addresses[_step] : 0;
    uint8_t frame[BT_SWITCH2_COMMAND_MAX_SIZE];
    size_t length = bt_switch2_build_command(_pendingCommand, _pendingAddress, frame);
    _pendingWrite = [NSData dataWithBytes:frame length:length];
    [self after:2 * NSEC_PER_SEC perform:^(BTSwitch2Daemon *daemon) {
        if (calibration || daemon->_step == InitPlayerLED) {
            [daemon completeInitStep:nil];
        } else {
            [daemon endConnection:@"Nintendo feature command timed out"];
        }
    }];
    [self writePendingFrame];
}

- (void)completeInitStep:(NSData *)reply {
    _pendingWrite = nil;
    if (_step < InitPlayerLED) {
        BOOL left = _step <= InitFactoryLeft;
        BTSwitch2StickCalibration *stick = left ? &_calibration.left : &_calibration.right;
        bool valid = bt_switch2_parse_calibration_reply(_pendingAddress, reply.bytes, reply.length, stick);
        if (_options.verbose && (valid || _step == InitFactoryLeft || _step == InitFactoryRight))
            NSLog(@"bigsurf-switch2: %@ stick calibration %@", left ? @"left" : @"right",
                  valid ? @"loaded" : @"unavailable, using defaults");
        if (valid && (_step == InitUserLeft || _step == InitUserRight))
            ++_step;
    }
    ++_step;
    [self sendInitStep];
}

- (void)startStreaming {
    ++_deadlineGeneration;
    // IOHIDUserDevice::newTransportString replaces the transport with
    // "Virtual" for unprivileged clients. Use the privileged Bluetooth HID
    // identity from tools/flex-touchpad-tool.c so the Xbox personality can bind.
    NSDictionary *properties = @{
        @kIOHIDReportDescriptorKey: [NSData dataWithBytes:bt_switch2_hid_descriptor length:bt_switch2_hid_descriptor_size],
        @kIOHIDProductKey: @"BigSurf Switch 2 Pro Controller",
        @kIOHIDTransportKey: @"Bluetooth Low Energy",
        @kIOHIDVendorIDKey: @(BT_SWITCH2_HID_VENDOR_ID),
        @kIOHIDProductIDKey: @(BT_SWITCH2_HID_PRODUCT_ID),
        @kIOHIDLocationIDKey: @0x42533201,
        @kIOHIDSerialNumberKey: _peripheral.identifier.UUIDString,
        @"HIDVirtualDevice": @NO
    };
    _hid = IOHIDUserDeviceCreateWithProperties(kCFAllocatorDefault, (__bridge CFDictionaryRef)properties,
                                              IOHIDUserDeviceOptionsCreateOnActivate);
    if (!_hid) {
        NSLog(@"bigsurf-switch2: could not create the virtual HID gamepad");
        [self stopWithStatus:1];
        return;
    }
    // Release the create reference after the kernel event source has drained,
    // even if a reconnect has already installed a different virtual device.
    IOHIDUserDeviceRef device = _hid;
    dispatch_group_t cancellations = _hidCancellations;
    dispatch_group_enter(cancellations);
    IOHIDUserDeviceSetDispatchQueue(device, _queue);
    IOHIDUserDeviceSetCancelHandler(device, ^{
        CFRelease(device);
        dispatch_group_leave(cancellations);
    });
    IOHIDUserDeviceActivate(device);
    _state = ConnectionStreaming;
    if (_connectingFromPairing) {
        _connectingFromPairing = NO;
        if (_options.serviceMode || _options.pairOnce)
            [self saveRememberedUUID:_peripheral.identifier.UUIDString];
    }
    _connectingFromCommand = NO;
    _scanMode = ScanNone;
    NSLog(@"bigsurf-switch2: virtual gamepad connected (%@ input)", _input.UUID.UUIDString);
    [self publishState];

    _keepalive = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _queue);
    dispatch_source_set_timer(_keepalive, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                              NSEC_PER_SEC, 20 * NSEC_PER_MSEC);
    __weak BTSwitch2Daemon *weakSelf = self;
    dispatch_source_set_event_handler(_keepalive, ^{ [weakSelf sendKeepalive]; });
    dispatch_activate(_keepalive);
}

- (void)sendKeepalive {
    if (_state != ConnectionStreaming || !_peripheral.canSendWriteWithoutResponse)
        return;
    uint8_t frame[BT_SWITCH2_COMMAND_MAX_SIZE];
    size_t length = bt_switch2_build_command(BT_SWITCH2_PLAYER_LED, 0, frame);
    [_peripheral writeValue:[NSData dataWithBytes:frame length:length]
          forCharacteristic:_command type:CBCharacteristicWriteWithoutResponse];
}

- (void)peripheral:(CBPeripheral *)peripheral didUpdateValueForCharacteristic:(CBCharacteristic *)characteristic
              error:(NSError *)error {
    if (peripheral != _peripheral || _stopping || error)
        return;
    NSData *data = characteristic.value;
    if (characteristic == _response && _state == ConnectionInitializing && !_pendingWrite &&
        bt_switch2_command_replied(_pendingCommand, _pendingAddress, data.bytes, data.length)) {
        [self completeInitStep:data];
    }
    if (characteristic != _input || _state != ConnectionStreaming)
        return;
    BTSwitch2Input input;
    if (!bt_switch2_parse_input(_format, data.bytes, data.length, &input)) {
        if (_options.verbose && !_reportedInputError) {
            _reportedInputError = YES;
            NSLog(@"bigsurf-switch2: discarded invalid %lu-byte input notification", (unsigned long)data.length);
        }
        return;
    }
    if (bt_switch2_track_ace_presses(&_acePresses, input.buttons, &_mappingConfig))
        [self publishAcePresses];
    uint8_t report[BT_SWITCH2_HID_REPORT_SIZE];
    bt_switch2_encode_hid_report(&input, &_calibration, &_mappingConfig, report);
    IOReturn result = IOHIDUserDeviceHandleReportWithTimeStamp(_hid, mach_absolute_time(), report, sizeof(report));
    if (result != kIOReturnSuccess && !_reportedHIDError) {
        _reportedHIDError = YES;
        NSLog(@"bigsurf-switch2: submitting HID report failed (0x%08x)", (unsigned)result);
    }
}
@end

static void usage(FILE *stream) {
    fputs("Usage: bigsurf-switch2 [--service] [--pair-once] [--nintendo-layout] [--deadzone N] [--list-only] [--verbose|-v] [--help]\n"
          "  --service          Run as a launchd service (idle by default, controlled via BigSurf Ace IPC).\n"
          "  --pair-once        Scan for 60 seconds, remember the first controller that connects, and exit on disconnect.\n"
          "  --nintendo-layout  Map face buttons by Nintendo labels (default Xbox positions).\n"
          "  --deadzone N       Stick deadzone in percent, 0-25 (default 5).\n"
          "  --list-only        Print discovered controllers until stopped.\n"
          "  --verbose, -v      Log calibration and input diagnostics.\n"
          "  --help             Show this message.\n", stream);
}

static bool parse_deadzone(const char *value, unsigned *out) {
    if (!*value)
        return false;
    unsigned percent = 0;
    for (; *value; ++value) {
        if (*value < '0' || *value > '9')
            return false;
        percent = percent * 10 + (unsigned)(*value - '0');
        if (percent > BT_SWITCH2_MAX_DEADZONE)
            return false;
    }
    *out = percent;
    return true;
}

int main(int argc, char **argv) {
    Options options = {
        .mapping = {
            .layout = BT_SWITCH2_XBOX_LAYOUT,
            .deadzone = BT_SWITCH2_DEFAULT_DEADZONE,
            .gl_mapping = BT_SWITCH2_GRIP_NONE,
            .gr_mapping = BT_SWITCH2_GRIP_NONE,
            .routes = {BT_SWITCH2_ROUTE_ACE, BT_SWITCH2_ROUTE_PAD, BT_SWITCH2_ROUTE_PAD}
        }
    };
    for (int i = 1; i < argc; ++i) {
        const char *option = argv[i];
        if (!strcmp(option, "--help")) {
            usage(stdout);
            return 0;
        }
        if (!strcmp(option, "--service")) {
            options.serviceMode = true;
        } else if (!strcmp(option, "--pair-once")) {
            options.pairOnce = true;
        } else if (!strcmp(option, "--nintendo-layout")) {
            options.mapping.layout = BT_SWITCH2_NINTENDO_LAYOUT;
        } else if (!strcmp(option, "--deadzone") && i + 1 < argc &&
                   parse_deadzone(argv[i + 1], &options.mapping.deadzone)) {
            ++i;
        } else if (!strcmp(option, "--list-only")) {
            options.listOnly = true;
        } else if (!strcmp(option, "--verbose") || !strcmp(option, "-v")) {
            options.verbose = true;
        } else {
            usage(stderr);
            return 2;
        }
    }
    @autoreleasepool {
        dispatch_queue_t queue = dispatch_queue_create("org.bigsurf.switch2", DISPATCH_QUEUE_SERIAL);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        BTSwitch2Daemon *daemon = [[BTSwitch2Daemon alloc] initWithOptions:options queue:queue done:done];
        signal(SIGINT, SIG_IGN);
        signal(SIGTERM, SIG_IGN);
        dispatch_source_t interrupt = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, queue);
        dispatch_source_t terminate = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, queue);
        dispatch_block_t stop = ^{ [daemon stopWithStatus:0]; };
        dispatch_source_set_event_handler(interrupt, stop);
        dispatch_source_set_event_handler(terminate, stop);
        dispatch_activate(interrupt);
        dispatch_activate(terminate);
        dispatch_async(queue, ^{ [daemon start]; });
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
        dispatch_source_cancel(interrupt);
        dispatch_source_cancel(terminate);
        return daemon.status;
    }
}
