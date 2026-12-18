// SPDX-License-Identifier: MIT
/*
 * Self-contained 32-bit Windows (i386 WoW64) D3D9 animated presentation probe (#1039).
 *
 * Cross-compiled on an Apple Silicon host by `tools/stage-wine-dxvk.py` with
 * `clang --target=i686-pc-windows-msvc -msse2`, `llvm-dlltool` import libraries,
 * and `lld-link /NODEFAULTLIB` so no Windows SDK or MSVC CRT DLLs are needed.
 *
 * At runtime inside Wine's x86_64 WoW64 prefix with DXVK (`syswow64/d3d9.dll`
 * overridden to native), `d3d9_probe.exe` exercises 32-bit D3D9 -> 32-to-64-bit
 * `winevulkan` thunking -> `VK_EXT_metal_surface` -> ANV, rendering an animated
 * multi-triangle pinwheel for `--seconds` (default 30 s) and writing a JSON report.
 */

#include <stddef.h>
#include <stdint.h>

typedef int BOOL;
typedef unsigned int UINT;
typedef unsigned long DWORD;
typedef unsigned long ULONG;
typedef long LONG;
typedef long HRESULT;
typedef void *HANDLE;
typedef void *HWND;
typedef void *HINSTANCE;
typedef void *HICON;
typedef void *HCURSOR;
typedef void *HBRUSH;
typedef void *HMENU;
typedef uintptr_t UINT_PTR;
typedef intptr_t LONG_PTR;
typedef LONG_PTR LRESULT;
typedef UINT_PTR WPARAM;
typedef LONG_PTR LPARAM;
typedef size_t SIZE_T;

#define WINAPI __stdcall
#define STDMETHODCALLTYPE __stdcall

#define TRUE 1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define STD_OUTPUT_HANDLE ((DWORD)-11)
#define STD_ERROR_HANDLE ((DWORD)-12)
#define GENERIC_WRITE 0x40000000u
#define CREATE_ALWAYS 2u
#define FILE_ATTRIBUTE_NORMAL 0x80u

#define WS_OVERLAPPEDWINDOW 0x00CF0000u
#define WS_VISIBLE 0x10000000u
#define CW_USEDEFAULT ((int)0x80000000)
#define SW_SHOW 5
#define PM_REMOVE 0x0001u
#define WM_DESTROY 0x0002u
#define WM_CLOSE 0x0010u
#define WM_QUIT 0x0012u
#define WM_KEYDOWN 0x0100u
#define VK_ESCAPE 0x1Bu

#define D3D_SDK_VERSION 32u
#define D3DADAPTER_DEFAULT 0u
#define D3DDEVTYPE_HAL 1u
#define D3DCREATE_HARDWARE_VERTEXPROCESSING 0x00000040u
#define D3DSWAPEFFECT_DISCARD 1u
#define D3DFMT_X8R8G8B8 22u
#define D3DPRESENT_INTERVAL_ONE 0x00000001u
#define D3DPRESENT_INTERVAL_IMMEDIATE 0x80000000u
#define D3DCLEAR_TARGET 0x00000001u
#define D3DPT_TRIANGLELIST 4u
#define D3DFVF_XYZRHW 0x004u
#define D3DFVF_DIFFUSE 0x040u
#define D3DRS_CULLMODE 22u
#define D3DRS_LIGHTING 137u
#define D3DCULL_NONE 1u
#define D3DERR_DEVICELOST ((HRESULT)0x88760868L)

#define MAX_DEVICE_IDENTIFIER_STRING 512

typedef struct GUID {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t Data4[8];
} GUID;

typedef union LARGE_INTEGER {
    int64_t QuadPart;
} LARGE_INTEGER;

typedef struct POINT {
    LONG x;
    LONG y;
} POINT;

typedef struct MSG {
    HWND hwnd;
    UINT message;
    WPARAM wParam;
    LPARAM lParam;
    DWORD time;
    POINT pt;
} MSG;

typedef LRESULT (WINAPI *WNDPROC)(HWND, UINT, WPARAM, LPARAM);

typedef struct WNDCLASSA {
    UINT style;
    WNDPROC lpfnWndProc;
    int cbClsExtra;
    int cbWndExtra;
    HINSTANCE hInstance;
    HICON hIcon;
    HCURSOR hCursor;
    HBRUSH hbrBackground;
    const char *lpszMenuName;
    const char *lpszClassName;
} WNDCLASSA;

/* Upstream d3d9types.h wraps its binary structs in `#include <pshpack4.h>`; without 4-byte
 * packing on 32-bit x86, `LARGE_INTEGER` adds 4 bytes of trailing padding to D3DADAPTER_IDENTIFIER9. */
#pragma pack(push, 4)
typedef struct D3DPRESENT_PARAMETERS {
    UINT BackBufferWidth;
    UINT BackBufferHeight;
    UINT BackBufferFormat;
    UINT BackBufferCount;
    UINT MultiSampleType;
    DWORD MultiSampleQuality;
    UINT SwapEffect;
    HWND hDeviceWindow;
    BOOL Windowed;
    BOOL EnableAutoDepthStencil;
    UINT AutoDepthStencilFormat;
    DWORD Flags;
    UINT FullScreen_RefreshRateInHz;
    UINT PresentationInterval;
} D3DPRESENT_PARAMETERS;

typedef struct D3DADAPTER_IDENTIFIER9 {
    char Driver[MAX_DEVICE_IDENTIFIER_STRING];
    char Description[MAX_DEVICE_IDENTIFIER_STRING];
    char DeviceName[32];
    LARGE_INTEGER DriverVersion;
    DWORD VendorId;
    DWORD DeviceId;
    DWORD SubSysId;
    DWORD Revision;
    GUID DeviceIdentifier;
    DWORD WHQLLevel;
} D3DADAPTER_IDENTIFIER9;
#pragma pack(pop)

typedef struct IDirect3D9 IDirect3D9;
typedef struct IDirect3DDevice9 IDirect3DDevice9;

/* IDirect3D9Vtbl (17 slots, mingw-w64 d3d9.h). */
typedef struct IDirect3D9Vtbl {
    void *slots_0_to_1[2];
    ULONG (STDMETHODCALLTYPE *Release)(IDirect3D9 *This);
    void *slots_3_to_4[2];
    HRESULT (STDMETHODCALLTYPE *GetAdapterIdentifier)(IDirect3D9 *This, UINT Adapter, DWORD Flags,
                                                      D3DADAPTER_IDENTIFIER9 *pIdentifier);
    void *slots_6_to_15[10];
    HRESULT (STDMETHODCALLTYPE *CreateDevice)(IDirect3D9 *This, UINT Adapter, UINT DeviceType, HWND hFocusWindow,
                                              DWORD BehaviorFlags, D3DPRESENT_PARAMETERS *pPresentationParameters,
                                              IDirect3DDevice9 **ppReturnedDeviceInterface);
} IDirect3D9Vtbl;
struct IDirect3D9 { const IDirect3D9Vtbl *lpVtbl; };

/* IDirect3DDevice9Vtbl (119 slots, mingw-w64 d3d9.h). */
typedef struct IDirect3DDevice9Vtbl {
    void *slots_0_to_1[2];
    ULONG (STDMETHODCALLTYPE *Release)(IDirect3DDevice9 *This);
    void *slots_3_to_16[14];
    HRESULT (STDMETHODCALLTYPE *Present)(IDirect3DDevice9 *This, const void *pSourceRect, const void *pDestRect,
                                         HWND hDestWindowOverride, const void *pDirtyRegion);
    void *slots_18_to_40[23];
    HRESULT (STDMETHODCALLTYPE *BeginScene)(IDirect3DDevice9 *This);
    HRESULT (STDMETHODCALLTYPE *EndScene)(IDirect3DDevice9 *This);
    HRESULT (STDMETHODCALLTYPE *Clear)(IDirect3DDevice9 *This, DWORD Count, const void *pRects, DWORD Flags,
                                       DWORD Color, float Z, DWORD Stencil);
    void *slots_44_to_56[13];
    HRESULT (STDMETHODCALLTYPE *SetRenderState)(IDirect3DDevice9 *This, DWORD State, DWORD Value);
    void *slots_58_to_82[25];
    HRESULT (STDMETHODCALLTYPE *DrawPrimitiveUP)(IDirect3DDevice9 *This, UINT PrimitiveType, UINT PrimitiveCount,
                                                 const void *pVertexStreamZeroData, UINT VertexStreamZeroStride);
    void *slots_84_to_88[5];
    HRESULT (STDMETHODCALLTYPE *SetFVF)(IDirect3DDevice9 *This, DWORD FVF);
    void *slots_90_to_118[29];
} IDirect3DDevice9Vtbl;
struct IDirect3DDevice9 { const IDirect3DDevice9Vtbl *lpVtbl; };

__declspec(dllimport) HINSTANCE WINAPI GetModuleHandleA(const char *lpModuleName);
__declspec(dllimport) char *WINAPI GetCommandLineA(void);
__declspec(dllimport) HANDLE WINAPI GetStdHandle(DWORD nStdHandle);
__declspec(dllimport) BOOL WINAPI WriteFile(HANDLE hFile, const void *lpBuffer, DWORD nNumberOfBytesToWrite,
                                            DWORD *lpNumberOfBytesWritten, void *lpOverlapped);
__declspec(dllimport) HANDLE WINAPI CreateFileA(const char *lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                                                void *lpSecurityAttributes, DWORD dwCreationDisposition,
                                                DWORD dwFlagsAndAttributes, HANDLE hTemplateFile);
__declspec(dllimport) BOOL WINAPI CloseHandle(HANDLE hObject);
__declspec(dllimport) HANDLE WINAPI GetProcessHeap(void);
__declspec(dllimport) void *WINAPI HeapAlloc(HANDLE hHeap, DWORD dwFlags, SIZE_T dwBytes);
__declspec(dllimport) BOOL WINAPI HeapFree(HANDLE hHeap, DWORD dwFlags, void *lpMem);
__declspec(dllimport) BOOL WINAPI QueryPerformanceCounter(LARGE_INTEGER *lpPerformanceCount);
__declspec(dllimport) BOOL WINAPI QueryPerformanceFrequency(LARGE_INTEGER *lpFrequency);
__declspec(dllimport) void WINAPI Sleep(DWORD dwMilliseconds);
__declspec(dllimport) void WINAPI ExitProcess(UINT uExitCode);

__declspec(dllimport) uint16_t WINAPI RegisterClassA(const WNDCLASSA *lpWndClass);
__declspec(dllimport) HWND WINAPI CreateWindowExA(DWORD dwExStyle, const char *lpClassName, const char *lpWindowName,
                                                  DWORD dwStyle, int X, int Y, int nWidth, int nHeight,
                                                  HWND hWndParent, HMENU hMenu, HINSTANCE hInstance, void *lpParam);
__declspec(dllimport) BOOL WINAPI DestroyWindow(HWND hWnd);
__declspec(dllimport) BOOL WINAPI ShowWindow(HWND hWnd, int nCmdShow);
__declspec(dllimport) BOOL WINAPI UpdateWindow(HWND hWnd);
__declspec(dllimport) BOOL WINAPI PeekMessageA(MSG *lpMsg, HWND hWnd, UINT wMsgFilterMin, UINT wMsgFilterMax,
                                               UINT wRemoveMsg);
__declspec(dllimport) BOOL WINAPI TranslateMessage(const MSG *lpMsg);
__declspec(dllimport) LRESULT WINAPI DispatchMessageA(const MSG *lpMsg);
__declspec(dllimport) LRESULT WINAPI DefWindowProcA(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam);
__declspec(dllimport) void WINAPI PostQuitMessage(int nExitCode);

__declspec(dllimport) IDirect3D9 *WINAPI Direct3DCreate9(UINT SDKVersion);

int _fltused = 0;

void *__cdecl memset(void *dst, int c, size_t n)
{
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; i++) {
        p[i] = (uint8_t)c;
        __asm__ volatile("" : : : "memory");
    }
    return dst;
}

void *__cdecl memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) {
        d[i] = s[i];
        __asm__ volatile("" : : : "memory");
    }
    return dst;
}

static size_t cstr_len(const char *s)
{
    size_t n = 0;
    while (s && s[n]) {
        n++;
    }
    return n;
}

static int cstr_eq(const char *a, const char *b)
{
    size_t i = 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) {
            return 0;
        }
        i++;
    }
    return a[i] == b[i];
}

static void write_handle_str(HANDLE h, const char *s)
{
    if (!h || h == INVALID_HANDLE_VALUE || !s) {
        return;
    }
    DWORD written = 0;
    WriteFile(h, s, (DWORD)cstr_len(s), &written, NULL);
}

static void log_err(const char *msg)
{
    write_handle_str(GetStdHandle(STD_ERROR_HANDLE), msg);
}

static void log_out(const char *msg)
{
    write_handle_str(GetStdHandle(STD_OUTPUT_HANDLE), msg);
}

typedef struct BufWriter {
    char *buf;
    size_t cap;
    size_t len;
} BufWriter;

static void bw_putc(BufWriter *w, char c)
{
    if (w->len + 1 < w->cap) {
        w->buf[w->len++] = c;
        w->buf[w->len] = '\0';
    }
}

static void bw_puts(BufWriter *w, const char *s)
{
    while (s && *s) {
        bw_putc(w, *s++);
    }
}

/* Uses 32-bit unsigned division only so 32-bit i686 codegen never calls CRT `__aulldiv`. */
static void bw_put_u32(BufWriter *w, uint32_t v)
{
    char tmp[16];
    int n = 0;
    if (v == 0) {
        bw_putc(w, '0');
        return;
    }
    while (v > 0 && n < (int)sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) {
        bw_putc(w, tmp[--n]);
    }
}

static void bw_put_hex32(BufWriter *w, uint32_t v)
{
    const char *hex = "0123456789abcdef";
    bw_puts(w, "0x");
    for (int shift = 28; shift >= 0; shift -= 4) {
        bw_putc(w, hex[(v >> shift) & 0xfu]);
    }
}

static void bw_put_fixed3(BufWriter *w, double v)
{
    if (v < 0.0) {
        v = 0.0;
    }
    if (v > 4000000.0) {
        v = 4000000.0;
    }
    uint32_t scaled = (uint32_t)(int32_t)(v * 1000.0 + 0.5);
    bw_put_u32(w, scaled / 1000u);
    bw_putc(w, '.');
    uint32_t frac = scaled % 1000u;
    bw_putc(w, (char)('0' + (frac / 100u) % 10u));
    bw_putc(w, (char)('0' + (frac / 10u) % 10u));
    bw_putc(w, (char)('0' + (frac % 10u)));
}

static void bw_put_json_escaped(BufWriter *w, const char *s)
{
    while (s && *s) {
        unsigned char c = (unsigned char)*s++;
        if (c == '"' || c == '\\') {
            bw_putc(w, '\\');
            bw_putc(w, (char)c);
        } else if (c >= 0x20 && c < 0x7f) {
            bw_putc(w, (char)c);
        } else {
            bw_putc(w, '?');
        }
    }
}

static double u64_to_f64(uint64_t v)
{
    return (double)(int32_t)(uint32_t)(v >> 32) * 4294967296.0 +
           ((v & 0x80000000u) ? 2147483648.0 + (double)(int32_t)(v & 0x7fffffffu) : (double)(int32_t)(v & 0x7fffffffu));
}

static float probe_sinf(float x)
{
    const float two_pi = 6.283185307f;
    const float pi = 3.1415926535f;
    const float half_pi = 1.5707963268f;
    int k = (int)(x / two_pi);
    x -= (float)k * two_pi;
    if (x > pi) {
        x -= two_pi;
    } else if (x < -pi) {
        x += two_pi;
    }
    if (x > half_pi) {
        x = pi - x;
    } else if (x < -half_pi) {
        x = -pi - x;
    }
    float x2 = x * x;
    return x * (1.0f - x2 * (0.16666667f - x2 * (0.00833333f - x2 * 0.00019841f)));
}

static float probe_cosf(float x)
{
    return probe_sinf(x + 1.5707963268f);
}

typedef struct ProbeConfig {
    uint32_t seconds;
    uint32_t max_frames;
    uint32_t width;
    uint32_t height;
    uint32_t vsync;
    char json_path[512];
} ProbeConfig;

static const char *next_token(const char *p, char *out, size_t out_cap)
{
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (!*p) {
        out[0] = '\0';
        return p;
    }
    size_t n = 0;
    if (*p == '"') {
        p++;
        while (*p && *p != '"') {
            if (n + 1 < out_cap) {
                out[n++] = *p;
            }
            p++;
        }
        if (*p == '"') {
            p++;
        }
    } else {
        while (*p && *p != ' ' && *p != '\t') {
            if (n + 1 < out_cap) {
                out[n++] = *p;
            }
            p++;
        }
    }
    out[n] = '\0';
    return p;
}

static uint32_t parse_u32(const char *s, uint32_t fallback)
{
    if (!s || !*s) {
        return fallback;
    }
    uint32_t v = 0;
    for (size_t i = 0; s[i]; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return fallback;
        }
        v = v * 10u + (uint32_t)(s[i] - '0');
    }
    return v;
}

static void parse_cmdline(ProbeConfig *cfg)
{
    cfg->seconds = 30;
    cfg->max_frames = 0;
    cfg->width = 1280;
    cfg->height = 720;
    cfg->vsync = 1;
    cfg->json_path[0] = '\0';

    const char *p = GetCommandLineA();
    char tok[512];
    char val[512];
    p = next_token(p, tok, sizeof(tok));
    while (*p) {
        p = next_token(p, tok, sizeof(tok));
        if (!tok[0]) {
            break;
        }
        if (cstr_eq(tok, "--seconds")) {
            p = next_token(p, val, sizeof(val));
            cfg->seconds = parse_u32(val, cfg->seconds);
        } else if (cstr_eq(tok, "--frames")) {
            p = next_token(p, val, sizeof(val));
            cfg->max_frames = parse_u32(val, cfg->max_frames);
        } else if (cstr_eq(tok, "--width")) {
            p = next_token(p, val, sizeof(val));
            uint32_t w = parse_u32(val, cfg->width);
            if (w >= 64) {
                cfg->width = w;
            }
        } else if (cstr_eq(tok, "--height")) {
            p = next_token(p, val, sizeof(val));
            uint32_t h = parse_u32(val, cfg->height);
            if (h >= 64) {
                cfg->height = h;
            }
        } else if (cstr_eq(tok, "--vsync")) {
            p = next_token(p, val, sizeof(val));
            cfg->vsync = parse_u32(val, cfg->vsync) ? 1u : 0u;
        } else if (cstr_eq(tok, "--json")) {
            p = next_token(p, cfg->json_path, sizeof(cfg->json_path));
        }
    }
}

static volatile int g_should_close = 0;

static LRESULT WINAPI probe_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
    switch (msg) {
    case WM_CLOSE:
        g_should_close = 1;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        g_should_close = 1;
        PostQuitMessage(0);
        return 0;
    case WM_KEYDOWN:
        if (wparam == VK_ESCAPE) {
            g_should_close = 1;
            PostQuitMessage(0);
            return 0;
        }
        break;
    default:
        break;
    }
    return DefWindowProcA(hwnd, msg, wparam, lparam);
}

typedef struct D3D9Vertex {
    float x, y, z, rhw;
    DWORD color;
} D3D9Vertex;

static void sort_u32(uint32_t *arr, uint32_t n)
{
    for (uint32_t gap = n / 2u; gap > 0u; gap /= 2u) {
        for (uint32_t i = gap; i < n; i++) {
            uint32_t temp = arr[i];
            uint32_t j = i;
            while (j >= gap && arr[j - gap] > temp) {
                arr[j] = arr[j - gap];
                j -= gap;
            }
            arr[j] = temp;
        }
    }
}

#define MAX_RECORDED_FRAMES 32768u

/*
 * Win32 32-bit console entry point (`/ENTRY:mainCRTStartup`).
 * Runs single-threaded inside Wine's WoW64 environment and terminates via ExitProcess(0).
 */
void __cdecl mainCRTStartup(void)
{
    ProbeConfig cfg;
    parse_cmdline(&cfg);

    HINSTANCE hinst = GetModuleHandleA(NULL);
    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = probe_wndproc;
    wc.hInstance = hinst;
    wc.lpszClassName = "BigSurfD3D9ProbeWnd";
    if (!RegisterClassA(&wc)) {
        log_err("d3d9_probe: RegisterClassA failed\n");
        ExitProcess(2);
    }

    HWND hwnd = CreateWindowExA(
        0, wc.lpszClassName, "BigSurf D3D9 WoW64 DXVK->ANV Probe",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, (int)cfg.width, (int)cfg.height,
        NULL, NULL, hinst, NULL);
    if (!hwnd) {
        log_err("d3d9_probe: CreateWindowExA failed\n");
        ExitProcess(3);
    }
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    IDirect3D9 *d3d9 = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d9) {
        log_err("d3d9_probe: Direct3DCreate9 failed\n");
        DestroyWindow(hwnd);
        ExitProcess(4);
    }

    D3DADAPTER_IDENTIFIER9 ident;
    memset(&ident, 0, sizeof(ident));
    d3d9->lpVtbl->GetAdapterIdentifier(d3d9, D3DADAPTER_DEFAULT, 0, &ident);

    D3DPRESENT_PARAMETERS pp;
    memset(&pp, 0, sizeof(pp));
    pp.BackBufferWidth = cfg.width;
    pp.BackBufferHeight = cfg.height;
    pp.BackBufferFormat = D3DFMT_X8R8G8B8;
    pp.BackBufferCount = 2;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = hwnd;
    pp.Windowed = TRUE;
    pp.PresentationInterval = cfg.vsync ? D3DPRESENT_INTERVAL_ONE : D3DPRESENT_INTERVAL_IMMEDIATE;

    IDirect3DDevice9 *dev = NULL;
    HRESULT hr = d3d9->lpVtbl->CreateDevice(
        d3d9, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
        D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    if (hr < 0 || !dev) {
        log_err("d3d9_probe: IDirect3D9::CreateDevice failed\n");
        d3d9->lpVtbl->Release(d3d9);
        DestroyWindow(hwnd);
        ExitProcess(5);
    }

    dev->lpVtbl->SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
    dev->lpVtbl->SetRenderState(dev, D3DRS_LIGHTING, FALSE);

    HANDLE heap = GetProcessHeap();
    uint32_t *frame_us = (uint32_t *)HeapAlloc(heap, 0, MAX_RECORDED_FRAMES * sizeof(uint32_t));
    uint32_t recorded_frames = 0;
    uint32_t total_frames = 0;

    LARGE_INTEGER qpc_freq_li, qpc_start_li, qpc_prev_li;
    QueryPerformanceFrequency(&qpc_freq_li);
    QueryPerformanceCounter(&qpc_start_li);
    qpc_prev_li = qpc_start_li;
    double qpc_freq = u64_to_f64((uint64_t)qpc_freq_li.QuadPart);
    if (qpc_freq <= 0.0) {
        qpc_freq = 1000000.0;
    }

    const float base_pts[9][2] = {
        { 0.00f,  0.00f}, { 0.68f,  0.16f}, { 0.24f,  0.64f},
        { 0.00f,  0.00f}, {-0.50f,  0.50f}, {-0.68f, -0.14f},
        { 0.00f,  0.00f}, {-0.12f, -0.70f}, { 0.52f, -0.44f},
    };
    const DWORD base_cols[9] = {
        0xFFFFF2D8u, 0xFFFA473Du, 0xFFFF9E29u,
        0xFFE6FAFFu, 0xFF29D18Au, 0xFF1FA8F5u,
        0xFFF5E6FFu, 0xFF9457FAu, 0xFFF53DADu,
    };

    float cx = 0.5f * (float)(int32_t)cfg.width;
    float cy = 0.5f * (float)(int32_t)cfg.height;
    float radius = 0.45f * (float)(int32_t)(cfg.height < cfg.width ? cfg.height : cfg.width);

    while (!g_should_close) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_should_close = 1;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (g_should_close) {
            break;
        }

        LARGE_INTEGER now_li;
        QueryPerformanceCounter(&now_li);
        double elapsed_s = u64_to_f64((uint64_t)(now_li.QuadPart - qpc_start_li.QuadPart)) / qpc_freq;
        if (cfg.seconds > 0 && elapsed_s >= (double)cfg.seconds && total_frames > 0) {
            break;
        }
        if (cfg.max_frames > 0 && total_frames >= cfg.max_frames) {
            break;
        }

        float a = (float)elapsed_s * 1.4f;
        float s = probe_sinf(a);
        float c = probe_cosf(a);
        D3D9Vertex verts[9];
        for (int i = 0; i < 9; i++) {
            float rx = base_pts[i][0] * c - base_pts[i][1] * s;
            float ry = base_pts[i][0] * s + base_pts[i][1] * c;
            verts[i].x = cx + rx * radius;
            verts[i].y = cy - ry * radius;
            verts[i].z = 0.5f;
            verts[i].rhw = 1.0f;
            verts[i].color = base_cols[i];
        }

        uint32_t bg_b = (uint32_t)(int32_t)(38.0f + 14.0f * probe_sinf((float)elapsed_s * 1.5f));
        DWORD clear_col = 0xFF121A00u | (bg_b & 0xFFu);
        dev->lpVtbl->Clear(dev, 0, NULL, D3DCLEAR_TARGET, clear_col, 1.0f, 0);
        if (dev->lpVtbl->BeginScene(dev) >= 0) {
            dev->lpVtbl->SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
            dev->lpVtbl->DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 3, verts, sizeof(D3D9Vertex));
            dev->lpVtbl->EndScene(dev);
        }

        hr = dev->lpVtbl->Present(dev, NULL, NULL, NULL, NULL);
        if (hr == D3DERR_DEVICELOST) {
            Sleep(16);
        } else if (hr < 0) {
            log_err("d3d9_probe: IDirect3DDevice9::Present failed\n");
            ExitProcess(6);
        }

        LARGE_INTEGER after_li;
        QueryPerformanceCounter(&after_li);
        double dt_us = u64_to_f64((uint64_t)(after_li.QuadPart - qpc_prev_li.QuadPart)) * 1000000.0 / qpc_freq;
        qpc_prev_li = after_li;
        total_frames++;
        if (frame_us && total_frames > 1 && recorded_frames < MAX_RECORDED_FRAMES) {
            frame_us[recorded_frames++] = (uint32_t)(int32_t)(dt_us + 0.5);
        }
    }

    LARGE_INTEGER end_li;
    QueryPerformanceCounter(&end_li);
    double total_s = u64_to_f64((uint64_t)(end_li.QuadPart - qpc_start_li.QuadPart)) / qpc_freq;
    double avg_fps = total_s > 0.0 ? (double)(int32_t)total_frames / total_s : 0.0;

    double min_ms = 0.0, p50_ms = 0.0, p95_ms = 0.0, p99_ms = 0.0, max_ms = 0.0;
    if (frame_us && recorded_frames > 0) {
        sort_u32(frame_us, recorded_frames);
        min_ms = (double)(int32_t)frame_us[0] / 1000.0;
        p50_ms = (double)(int32_t)frame_us[(recorded_frames * 50u) / 100u] / 1000.0;
        p95_ms = (double)(int32_t)frame_us[(recorded_frames * 95u) / 100u] / 1000.0;
        p99_ms = (double)(int32_t)frame_us[(recorded_frames * 99u) / 100u] / 1000.0;
        max_ms = (double)(int32_t)frame_us[recorded_frames - 1u] / 1000.0;
    }

    char report[1024];
    BufWriter bw = {report, sizeof(report), 0};
    bw_puts(&bw, "{\n  \"api\": \"d3d9\",\n  \"arch\": \"i386-wow64\",\n  \"adapter\": \"");
    bw_put_json_escaped(&bw, ident.Description);
    bw_puts(&bw, "\",\n  \"vendor_id\": \"");
    bw_put_hex32(&bw, ident.VendorId);
    bw_puts(&bw, "\",\n  \"device_id\": \"");
    bw_put_hex32(&bw, ident.DeviceId);
    bw_puts(&bw, "\",\n  \"frames\": ");
    bw_put_u32(&bw, total_frames);
    bw_puts(&bw, ",\n  \"elapsed_s\": ");
    bw_put_fixed3(&bw, total_s);
    bw_puts(&bw, ",\n  \"avg_fps\": ");
    bw_put_fixed3(&bw, avg_fps);
    bw_puts(&bw, ",\n  \"frametime_ms\": {\"min\": ");
    bw_put_fixed3(&bw, min_ms);
    bw_puts(&bw, ", \"p50\": ");
    bw_put_fixed3(&bw, p50_ms);
    bw_puts(&bw, ", \"p95\": ");
    bw_put_fixed3(&bw, p95_ms);
    bw_puts(&bw, ", \"p99\": ");
    bw_put_fixed3(&bw, p99_ms);
    bw_puts(&bw, ", \"max\": ");
    bw_put_fixed3(&bw, max_ms);
    bw_puts(&bw, "}\n}\n");

    log_out(report);
    if (cfg.json_path[0] != '\0') {
        HANDLE jf = CreateFileA(cfg.json_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (jf != INVALID_HANDLE_VALUE) {
            write_handle_str(jf, report);
            CloseHandle(jf);
        }
    }

    if (frame_us) {
        HeapFree(heap, 0, frame_us);
    }
    dev->lpVtbl->Release(dev);
    d3d9->lpVtbl->Release(d3d9);
    if (!g_should_close) {
        DestroyWindow(hwnd);
    }
    ExitProcess(0);
}
