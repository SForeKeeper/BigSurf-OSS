// libbsvstub.dylib's interface (#112 stage V0). The Metal plugin dlopens the library beside itself and calls
// BSVStub_Register once per process; the host test does the same.
#pragma once

enum { BSV_STUB_SESSION = 1, BSV_STUB_FACTORY = 2 };

typedef void (*bsv_log_fn)(const char *fmt, ...);

// Registers the stub decoder for avc1, hvc1, hev1, av01 and vp09 at rating 1000 and logs through log. mode is
// BSV_STUB_SESSION (decline in startSession, after logging the format and destination attributes) or
// BSV_STUB_FACTORY (decline in the factory). Returns the number of codecs registered, -1 for a bad argument.
#ifndef BSV_STUB_NO_PROTOTYPES
__attribute__((visibility("default"))) int BSVStub_Register(int mode, bsv_log_fn log);

// Calls seen so far: factory calls, startSession calls, decodeFrame calls.
__attribute__((visibility("default"))) void BSVStub_Counts(unsigned *factory, unsigned *start, unsigned *decode);
#endif
