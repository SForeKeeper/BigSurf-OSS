// SPDX-License-Identifier: MIT
/*
 * Self-contained Windows x86_64 D3D11 + DXGI animated presentation probe (#1039).
 *
 * Cross-compiled on an Apple Silicon host by `tools/stage-wine-dxvk.py` with
 * `clang --target=x86_64-pc-windows-msvc`, `llvm-dlltool` import libraries, and
 * `lld-link /NODEFAULTLIB` so the build needs neither a Windows SDK nor MSVC CRT
 * libraries (`vcruntime140.dll`, `ucrtbase.dll`).
 *
 * At runtime inside Wine with DXVK (`d3d11.dll`, `dxgi.dll` overridden to native),
 * `d3d11_probe.exe` creates a Win32 window, initializes a hardware D3D11 swapchain,
 * compiles HLSL `vs_4_0` and `ps_4_0` shaders through Wine's `d3dcompiler_47.dll`,
 * renders an animated multi-triangle pinwheel updated each frame via a constant buffer,
 * and presents for `--seconds` (default 30 s) so `DXVK_HUD=fps,frametimes,devinfo`
 * and ANV `VK_EXT_metal_surface` presentation can be verified unattended.
 */

#include <stddef.h>
#include <stdint.h>

typedef int BOOL;
typedef unsigned int UINT;
typedef unsigned long DWORD;
typedef long LONG;
typedef long HRESULT;
typedef uint16_t WCHAR;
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
#define WM_SIZE 0x0005u
#define WM_CLOSE 0x0010u
#define WM_QUIT 0x0012u
#define WM_KEYDOWN 0x0100u
#define VK_ESCAPE 0x1Bu

#define DXGI_FORMAT_R32G32_FLOAT 16u
#define DXGI_FORMAT_R32G32B32A32_FLOAT 2u
#define DXGI_FORMAT_B8G8R8A8_UNORM 87u
#define DXGI_USAGE_RENDER_TARGET_OUTPUT 0x00000020u
#define DXGI_SWAP_EFFECT_DISCARD 0u
#define DXGI_STATUS_OCCLUDED ((HRESULT)0x087A0001L)

#define D3D_DRIVER_TYPE_HARDWARE 1
#define D3D11_SDK_VERSION 7u
#define D3D_FEATURE_LEVEL_11_1 0xb100
#define D3D_FEATURE_LEVEL_11_0 0xb000
#define D3D_FEATURE_LEVEL_10_1 0xa100
#define D3D_FEATURE_LEVEL_10_0 0xa000

#define D3D11_USAGE_DEFAULT 0u
#define D3D11_USAGE_IMMUTABLE 1u
#define D3D11_BIND_VERTEX_BUFFER 0x1u
#define D3D11_BIND_CONSTANT_BUFFER 0x4u
#define D3D11_INPUT_PER_VERTEX_DATA 0u
#define D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST 4u

typedef struct GUID {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t Data4[8];
} GUID;

typedef struct LUID {
    DWORD LowPart;
    LONG HighPart;
} LUID;

typedef union LARGE_INTEGER {
    int64_t QuadPart;
} LARGE_INTEGER;

typedef struct RECT {
    LONG left;
    LONG top;
    LONG right;
    LONG bottom;
} RECT;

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

/* DXGI and D3D11 binary structures matching mingw-w64 dxgi.h / d3d11.h / d3dcommon.h. */

typedef struct DXGI_RATIONAL {
    UINT Numerator;
    UINT Denominator;
} DXGI_RATIONAL;

typedef struct DXGI_MODE_DESC {
    UINT Width;
    UINT Height;
    DXGI_RATIONAL RefreshRate;
    UINT Format;
    UINT ScanlineOrdering;
    UINT Scaling;
} DXGI_MODE_DESC;

typedef struct DXGI_SAMPLE_DESC {
    UINT Count;
    UINT Quality;
} DXGI_SAMPLE_DESC;

typedef struct DXGI_SWAP_CHAIN_DESC {
    DXGI_MODE_DESC BufferDesc;
    DXGI_SAMPLE_DESC SampleDesc;
    UINT BufferUsage;
    UINT BufferCount;
    HWND OutputWindow;
    BOOL Windowed;
    UINT SwapEffect;
    UINT Flags;
} DXGI_SWAP_CHAIN_DESC;

typedef struct DXGI_ADAPTER_DESC {
    WCHAR Description[128];
    UINT VendorId;
    UINT DeviceId;
    UINT SubSysId;
    UINT Revision;
    SIZE_T DedicatedVideoMemory;
    SIZE_T DedicatedSystemMemory;
    SIZE_T SharedSystemMemory;
    LUID AdapterLuid;
} DXGI_ADAPTER_DESC;

typedef struct D3D11_BUFFER_DESC {
    UINT ByteWidth;
    UINT Usage;
    UINT BindFlags;
    UINT CPUAccessFlags;
    UINT MiscFlags;
    UINT StructureByteStride;
} D3D11_BUFFER_DESC;

typedef struct D3D11_SUBRESOURCE_DATA {
    const void *pSysMem;
    UINT SysMemPitch;
    UINT SysMemSlicePitch;
} D3D11_SUBRESOURCE_DATA;

typedef struct D3D11_INPUT_ELEMENT_DESC {
    const char *SemanticName;
    UINT SemanticIndex;
    UINT Format;
    UINT InputSlot;
    UINT AlignedByteOffset;
    UINT InputSlotClass;
    UINT InstanceDataStepRate;
} D3D11_INPUT_ELEMENT_DESC;

typedef struct D3D11_VIEWPORT {
    float TopLeftX;
    float TopLeftY;
    float Width;
    float Height;
    float MinDepth;
    float MaxDepth;
} D3D11_VIEWPORT;

typedef struct IUnknown IUnknown;
typedef struct ID3D10Blob ID3D10Blob;
typedef struct IDXGIAdapter IDXGIAdapter;
typedef struct IDXGIDevice IDXGIDevice;
typedef struct IDXGISwapChain IDXGISwapChain;
typedef struct ID3D11Resource ID3D11Resource;
typedef struct ID3D11Buffer ID3D11Buffer;
typedef struct ID3D11RenderTargetView ID3D11RenderTargetView;
typedef struct ID3D11InputLayout ID3D11InputLayout;
typedef struct ID3D11VertexShader ID3D11VertexShader;
typedef struct ID3D11PixelShader ID3D11PixelShader;
typedef struct ID3D11Device ID3D11Device;
typedef struct ID3D11DeviceContext ID3D11DeviceContext;

typedef unsigned long ULONG;

typedef struct GenericComVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(void *This, const GUID *riid, void **ppvObject);
    ULONG (STDMETHODCALLTYPE *AddRef)(void *This);
    ULONG (STDMETHODCALLTYPE *Release)(void *This);
} GenericComVtbl;

struct IUnknown { const GenericComVtbl *lpVtbl; };
struct ID3D11Resource { const GenericComVtbl *lpVtbl; };
struct ID3D11Buffer { const GenericComVtbl *lpVtbl; };
struct ID3D11RenderTargetView { const GenericComVtbl *lpVtbl; };
struct ID3D11InputLayout { const GenericComVtbl *lpVtbl; };
struct ID3D11VertexShader { const GenericComVtbl *lpVtbl; };
struct ID3D11PixelShader { const GenericComVtbl *lpVtbl; };

/* ID3D10BlobVtbl (5 slots, mingw-w64 d3dcommon.h). */
typedef struct ID3D10BlobVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ID3D10Blob *This, const GUID *riid, void **ppvObject);
    ULONG (STDMETHODCALLTYPE *AddRef)(ID3D10Blob *This);
    ULONG (STDMETHODCALLTYPE *Release)(ID3D10Blob *This);
    void *(STDMETHODCALLTYPE *GetBufferPointer)(ID3D10Blob *This);
    SIZE_T (STDMETHODCALLTYPE *GetBufferSize)(ID3D10Blob *This);
} ID3D10BlobVtbl;
struct ID3D10Blob { const ID3D10BlobVtbl *lpVtbl; };

/* IDXGIAdapterVtbl (10 slots, mingw-w64 dxgi.h). */
typedef struct IDXGIAdapterVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(IDXGIAdapter *This, const GUID *riid, void **ppvObject);
    ULONG (STDMETHODCALLTYPE *AddRef)(IDXGIAdapter *This);
    ULONG (STDMETHODCALLTYPE *Release)(IDXGIAdapter *This);
    void *slot3_SetPrivateData;
    void *slot4_SetPrivateDataInterface;
    void *slot5_GetPrivateData;
    void *slot6_GetParent;
    void *slot7_EnumOutputs;
    HRESULT (STDMETHODCALLTYPE *GetDesc)(IDXGIAdapter *This, DXGI_ADAPTER_DESC *pDesc);
    void *slot9_CheckInterfaceSupport;
} IDXGIAdapterVtbl;
struct IDXGIAdapter { const IDXGIAdapterVtbl *lpVtbl; };

/* IDXGIDeviceVtbl (12 slots, mingw-w64 dxgi.h). */
typedef struct IDXGIDeviceVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(IDXGIDevice *This, const GUID *riid, void **ppvObject);
    ULONG (STDMETHODCALLTYPE *AddRef)(IDXGIDevice *This);
    ULONG (STDMETHODCALLTYPE *Release)(IDXGIDevice *This);
    void *slot3_SetPrivateData;
    void *slot4_SetPrivateDataInterface;
    void *slot5_GetPrivateData;
    void *slot6_GetParent;
    HRESULT (STDMETHODCALLTYPE *GetAdapter)(IDXGIDevice *This, IDXGIAdapter **pAdapter);
    void *slots_8_to_11[4];
} IDXGIDeviceVtbl;
struct IDXGIDevice { const IDXGIDeviceVtbl *lpVtbl; };

/* IDXGISwapChainVtbl (18 slots, mingw-w64 dxgi.h). */
typedef struct IDXGISwapChainVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(IDXGISwapChain *This, const GUID *riid, void **ppvObject);
    ULONG (STDMETHODCALLTYPE *AddRef)(IDXGISwapChain *This);
    ULONG (STDMETHODCALLTYPE *Release)(IDXGISwapChain *This);
    void *slot3_SetPrivateData;
    void *slot4_SetPrivateDataInterface;
    void *slot5_GetPrivateData;
    void *slot6_GetParent;
    void *slot7_GetDevice;
    HRESULT (STDMETHODCALLTYPE *Present)(IDXGISwapChain *This, UINT SyncInterval, UINT Flags);
    HRESULT (STDMETHODCALLTYPE *GetBuffer)(IDXGISwapChain *This, UINT Buffer, const GUID *riid, void **ppSurface);
    void *slot10_SetFullscreenState;
    void *slot11_GetFullscreenState;
    void *slot12_GetDesc;
    HRESULT (STDMETHODCALLTYPE *ResizeBuffers)(IDXGISwapChain *This, UINT BufferCount, UINT Width, UINT Height,
                                               UINT NewFormat, UINT SwapChainFlags);
    void *slots_14_to_17[4];
} IDXGISwapChainVtbl;
struct IDXGISwapChain { const IDXGISwapChainVtbl *lpVtbl; };

/* ID3D11DeviceVtbl (43 slots, mingw-w64 d3d11.h). */
typedef struct ID3D11DeviceVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ID3D11Device *This, const GUID *riid, void **ppvObject);
    ULONG (STDMETHODCALLTYPE *AddRef)(ID3D11Device *This);
    ULONG (STDMETHODCALLTYPE *Release)(ID3D11Device *This);
    HRESULT (STDMETHODCALLTYPE *CreateBuffer)(ID3D11Device *This, const D3D11_BUFFER_DESC *pDesc,
                                              const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Buffer **ppBuffer);
    void *slot4_CreateTexture1D;
    void *slot5_CreateTexture2D;
    void *slot6_CreateTexture3D;
    void *slot7_CreateShaderResourceView;
    void *slot8_CreateUnorderedAccessView;
    HRESULT (STDMETHODCALLTYPE *CreateRenderTargetView)(ID3D11Device *This, ID3D11Resource *pResource,
                                                        const void *pDesc, ID3D11RenderTargetView **ppRTView);
    void *slot10_CreateDepthStencilView;
    HRESULT (STDMETHODCALLTYPE *CreateInputLayout)(ID3D11Device *This, const D3D11_INPUT_ELEMENT_DESC *pInputElementDescs,
                                                   UINT NumElements, const void *pShaderBytecodeWithInputSignature,
                                                   SIZE_T BytecodeLength, ID3D11InputLayout **ppInputLayout);
    HRESULT (STDMETHODCALLTYPE *CreateVertexShader)(ID3D11Device *This, const void *pShaderBytecode,
                                                    SIZE_T BytecodeLength, void *pClassLinkage,
                                                    ID3D11VertexShader **ppVertexShader);
    void *slot13_CreateGeometryShader;
    void *slot14_CreateGeometryShaderWithStreamOutput;
    HRESULT (STDMETHODCALLTYPE *CreatePixelShader)(ID3D11Device *This, const void *pShaderBytecode,
                                                   SIZE_T BytecodeLength, void *pClassLinkage,
                                                   ID3D11PixelShader **ppPixelShader);
    void *slots_16_to_42[27];
} ID3D11DeviceVtbl;
struct ID3D11Device { const ID3D11DeviceVtbl *lpVtbl; };

/* ID3D11DeviceContextVtbl (115 slots, mingw-w64 d3d11.h). */
typedef struct ID3D11DeviceContextVtbl {
    void *slots_0_to_1[2];
    ULONG (STDMETHODCALLTYPE *Release)(ID3D11DeviceContext *This);
    void *slots_3_to_6[4];
    void (STDMETHODCALLTYPE *VSSetConstantBuffers)(ID3D11DeviceContext *This, UINT StartSlot, UINT NumBuffers,
                                                   ID3D11Buffer *const *ppConstantBuffers);
    void *slot8_PSSetShaderResources;
    void (STDMETHODCALLTYPE *PSSetShader)(ID3D11DeviceContext *This, ID3D11PixelShader *pPixelShader,
                                          void *const *ppClassInstances, UINT NumClassInstances);
    void *slot10_PSSetSamplers;
    void (STDMETHODCALLTYPE *VSSetShader)(ID3D11DeviceContext *This, ID3D11VertexShader *pVertexShader,
                                          void *const *ppClassInstances, UINT NumClassInstances);
    void *slot12_DrawIndexed;
    void (STDMETHODCALLTYPE *Draw)(ID3D11DeviceContext *This, UINT VertexCount, UINT StartVertexLocation);
    void *slots_14_to_15[2];
    void (STDMETHODCALLTYPE *PSSetConstantBuffers)(ID3D11DeviceContext *This, UINT StartSlot, UINT NumBuffers,
                                                   ID3D11Buffer *const *ppConstantBuffers);
    void (STDMETHODCALLTYPE *IASetInputLayout)(ID3D11DeviceContext *This, ID3D11InputLayout *pInputLayout);
    void (STDMETHODCALLTYPE *IASetVertexBuffers)(ID3D11DeviceContext *This, UINT StartSlot, UINT NumBuffers,
                                                 ID3D11Buffer *const *ppVertexBuffers, const UINT *pStrides,
                                                 const UINT *pOffsets);
    void *slots_19_to_23[5];
    void (STDMETHODCALLTYPE *IASetPrimitiveTopology)(ID3D11DeviceContext *This, UINT Topology);
    void *slots_25_to_32[8];
    void (STDMETHODCALLTYPE *OMSetRenderTargets)(ID3D11DeviceContext *This, UINT NumViews,
                                                 ID3D11RenderTargetView *const *ppRenderTargetViews,
                                                 void *pDepthStencilView);
    void *slots_34_to_43[10];
    void (STDMETHODCALLTYPE *RSSetViewports)(ID3D11DeviceContext *This, UINT NumViewports,
                                             const D3D11_VIEWPORT *pViewports);
    void *slots_45_to_47[3];
    void (STDMETHODCALLTYPE *UpdateSubresource)(ID3D11DeviceContext *This, ID3D11Resource *pDstResource,
                                                UINT DstSubresource, const void *pDstBox, const void *pSrcData,
                                                UINT SrcRowPitch, UINT SrcDepthPitch);
    void *slot49_CopyStructureCount;
    void (STDMETHODCALLTYPE *ClearRenderTargetView)(ID3D11DeviceContext *This, ID3D11RenderTargetView *pRenderTargetView,
                                                    const float ColorRGBA[4]);
    void *slots_51_to_114[64];
} ID3D11DeviceContextVtbl;
struct ID3D11DeviceContext { const ID3D11DeviceContextVtbl *lpVtbl; };

static const GUID kIID_IDXGIDevice = {
    0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}
};
static const GUID kIID_ID3D11Texture2D = {
    0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}
};

/* Win32 / D3D11 / D3DCompiler DLL imports resolved via llvm-dlltool import libraries. */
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
__declspec(dllimport) BOOL WINAPI GetClientRect(HWND hWnd, RECT *lpRect);

__declspec(dllimport) HRESULT WINAPI D3D11CreateDeviceAndSwapChain(
    IDXGIAdapter *pAdapter, int DriverType, HINSTANCE Software, UINT Flags, const int *pFeatureLevels,
    UINT FeatureLevels, UINT SDKVersion, const DXGI_SWAP_CHAIN_DESC *pSwapChainDesc, IDXGISwapChain **ppSwapChain,
    ID3D11Device **ppDevice, int *pFeatureLevel, ID3D11DeviceContext **ppImmediateContext);

__declspec(dllimport) HRESULT WINAPI D3DCompile(
    const void *pSrcData, SIZE_T SrcDataSize, const char *pSourceName, const void *pDefines, void *pInclude,
    const char *pEntrypoint, const char *pTarget, UINT Flags1, UINT Flags2, ID3D10Blob **ppCode,
    ID3D10Blob **ppErrorMsgs);

/* MSVC COFF targets emit an undefined reference to `_fltused` whenever floating-point
 * instructions appear in a translation unit. */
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

static void bw_put_u64(BufWriter *w, uint64_t v)
{
    char tmp[32];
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

/* Formats a non-negative double with 3 fractional digits without CRT sprintf. */
static void bw_put_fixed3(BufWriter *w, double v)
{
    if (v < 0.0) {
        v = 0.0;
    }
    uint64_t scaled = (uint64_t)(v * 1000.0 + 0.5);
    bw_put_u64(w, scaled / 1000u);
    bw_putc(w, '.');
    uint64_t frac = scaled % 1000u;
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
    return (double)(uint32_t)(v >> 32) * 4294967296.0 + (double)(uint32_t)(v & 0xffffffffu);
}

/* Range-reduced minimax sine approximation (accurate to ~1e-6) for background clear animation. */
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
    p = next_token(p, tok, sizeof(tok)); /* skip argv[0] */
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
static volatile int g_resized = 0;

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
    case WM_SIZE:
        g_resized = 1;
        break;
    default:
        break;
    }
    return DefWindowProcA(hwnd, msg, wparam, lparam);
}

static const char kShaderSource[] =
    "cbuffer FrameCB : register(b0) {\n"
    "    float4 u_params;\n"
    "};\n"
    "struct VSIn {\n"
    "    float2 pos : POSITION;\n"
    "    float4 col : COLOR0;\n"
    "};\n"
    "struct VSOut {\n"
    "    float4 pos : SV_POSITION;\n"
    "    float4 col : COLOR0;\n"
    "    float2 uv  : TEXCOORD0;\n"
    "};\n"
    "VSOut vs_main(VSIn v) {\n"
    "    VSOut o;\n"
    "    float a = u_params.x * 1.4;\n"
    "    float s = sin(a), c = cos(a);\n"
    "    float2 r = float2(v.pos.x * c - v.pos.y * s, v.pos.x * s + v.pos.y * c);\n"
    "    r.x /= max(u_params.y, 0.1);\n"
    "    o.pos = float4(r, 0.5, 1.0);\n"
    "    o.col = v.col;\n"
    "    o.uv = v.pos;\n"
    "    return o;\n"
    "}\n"
    "float4 ps_main(VSOut i) : SV_TARGET {\n"
    "    float wave = 0.78 + 0.22 * sin(u_params.x * 3.2 + i.uv.x * 4.5 + i.uv.y * 4.5);\n"
    "    return float4(i.col.rgb * wave, 1.0);\n"
    "}\n";

typedef struct Vertex {
    float pos[2];
    float col[4];
} Vertex;

static const Vertex kPinwheelVertices[9] = {
    {{ 0.00f,  0.00f}, {1.00f, 0.95f, 0.85f, 1.0f}},
    {{ 0.72f,  0.18f}, {0.98f, 0.28f, 0.24f, 1.0f}},
    {{ 0.26f,  0.68f}, {1.00f, 0.62f, 0.16f, 1.0f}},

    {{ 0.00f,  0.00f}, {0.90f, 0.98f, 1.00f, 1.0f}},
    {{-0.52f,  0.52f}, {0.16f, 0.82f, 0.54f, 1.0f}},
    {{-0.72f, -0.14f}, {0.12f, 0.66f, 0.96f, 1.0f}},

    {{ 0.00f,  0.00f}, {0.96f, 0.90f, 1.00f, 1.0f}},
    {{-0.12f, -0.74f}, {0.58f, 0.34f, 0.98f, 1.0f}},
    {{ 0.56f, -0.48f}, {0.96f, 0.24f, 0.68f, 1.0f}},
};

static HRESULT create_backbuffer_rtv(IDXGISwapChain *swapchain, ID3D11Device *device,
                                     ID3D11RenderTargetView **out_rtv)
{
    ID3D11Resource *backbuffer = NULL;
    HRESULT hr = swapchain->lpVtbl->GetBuffer(swapchain, 0, &kIID_ID3D11Texture2D, (void **)&backbuffer);
    if (hr < 0 || !backbuffer) {
        return hr < 0 ? hr : -1;
    }
    hr = device->lpVtbl->CreateRenderTargetView(device, backbuffer, NULL, out_rtv);
    backbuffer->lpVtbl->Release(backbuffer);
    return hr;
}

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
 * Win32 console entry point invoked directly by the PE loader (`/ENTRY:mainCRTStartup`).
 * Runs single-threaded on the main GUI/render thread, pumping Win32 window messages each
 * frame and terminating via ExitProcess(0) once the requested duration or frame count finishes.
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
    wc.lpszClassName = "BigSurfD3D11ProbeWnd";
    if (!RegisterClassA(&wc)) {
        log_err("d3d11_probe: RegisterClassA failed\n");
        ExitProcess(2);
    }

    HWND hwnd = CreateWindowExA(
        0, wc.lpszClassName, "BigSurf D3D11 DXVK->ANV Probe",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, (int)cfg.width, (int)cfg.height,
        NULL, NULL, hinst, NULL);
    if (!hwnd) {
        log_err("d3d11_probe: CreateWindowExA failed\n");
        ExitProcess(3);
    }
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    DXGI_SWAP_CHAIN_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.BufferDesc.Width = cfg.width;
    sd.BufferDesc.Height = cfg.height;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.OutputWindow = hwnd;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const int feature_levels[4] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    int chosen_fl = 0;
    IDXGISwapChain *swapchain = NULL;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *ctx = NULL;

    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
        feature_levels, 4, D3D11_SDK_VERSION, &sd,
        &swapchain, &device, &chosen_fl, &ctx);
    if (hr < 0 || !swapchain || !device || !ctx) {
        log_err("d3d11_probe: D3D11CreateDeviceAndSwapChain failed\n");
        DestroyWindow(hwnd);
        ExitProcess(4);
    }

    char adapter_name[128];
    adapter_name[0] = '\0';
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    IDXGIDevice *dxgi_dev = NULL;
    if (device->lpVtbl->QueryInterface(device, &kIID_IDXGIDevice, (void **)&dxgi_dev) >= 0 && dxgi_dev) {
        IDXGIAdapter *adapter = NULL;
        if (dxgi_dev->lpVtbl->GetAdapter(dxgi_dev, &adapter) >= 0 && adapter) {
            DXGI_ADAPTER_DESC adesc;
            memset(&adesc, 0, sizeof(adesc));
            if (adapter->lpVtbl->GetDesc(adapter, &adesc) >= 0) {
                vendor_id = adesc.VendorId;
                device_id = adesc.DeviceId;
                size_t pos = 0;
                for (size_t i = 0; i < 127 && adesc.Description[i] != 0; i++) {
                    uint16_t wc_ch = adesc.Description[i];
                    adapter_name[pos++] = (wc_ch >= 0x20 && wc_ch < 0x7f) ? (char)wc_ch : '?';
                }
                adapter_name[pos] = '\0';
            }
            adapter->lpVtbl->Release(adapter);
        }
        dxgi_dev->lpVtbl->Release(dxgi_dev);
    }

    ID3D10Blob *vs_blob = NULL;
    ID3D10Blob *ps_blob = NULL;
    ID3D10Blob *err_blob = NULL;
    hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, "probe.hlsl", NULL, NULL,
                    "vs_main", "vs_4_0", 0, 0, &vs_blob, &err_blob);
    if (err_blob) {
        err_blob->lpVtbl->Release(err_blob);
        err_blob = NULL;
    }
    if (hr < 0 || !vs_blob) {
        log_err("d3d11_probe: D3DCompile(vs_4_0) failed\n");
        ExitProcess(5);
    }
    hr = D3DCompile(kShaderSource, sizeof(kShaderSource) - 1, "probe.hlsl", NULL, NULL,
                    "ps_main", "ps_4_0", 0, 0, &ps_blob, &err_blob);
    if (err_blob) {
        err_blob->lpVtbl->Release(err_blob);
        err_blob = NULL;
    }
    if (hr < 0 || !ps_blob) {
        log_err("d3d11_probe: D3DCompile(ps_4_0) failed\n");
        ExitProcess(6);
    }

    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    ID3D11InputLayout *layout = NULL;
    hr = device->lpVtbl->CreateVertexShader(
        device, vs_blob->lpVtbl->GetBufferPointer(vs_blob), vs_blob->lpVtbl->GetBufferSize(vs_blob), NULL, &vs);
    if (hr < 0 || !vs) {
        log_err("d3d11_probe: CreateVertexShader failed\n");
        ExitProcess(7);
    }
    hr = device->lpVtbl->CreatePixelShader(
        device, ps_blob->lpVtbl->GetBufferPointer(ps_blob), ps_blob->lpVtbl->GetBufferSize(ps_blob), NULL, &ps);
    if (hr < 0 || !ps) {
        log_err("d3d11_probe: CreatePixelShader failed\n");
        ExitProcess(8);
    }

    const D3D11_INPUT_ELEMENT_DESC elems[2] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    hr = device->lpVtbl->CreateInputLayout(
        device, elems, 2, vs_blob->lpVtbl->GetBufferPointer(vs_blob), vs_blob->lpVtbl->GetBufferSize(vs_blob), &layout);
    vs_blob->lpVtbl->Release(vs_blob);
    ps_blob->lpVtbl->Release(ps_blob);
    if (hr < 0 || !layout) {
        log_err("d3d11_probe: CreateInputLayout failed\n");
        ExitProcess(9);
    }

    D3D11_BUFFER_DESC vbd;
    memset(&vbd, 0, sizeof(vbd));
    vbd.ByteWidth = sizeof(kPinwheelVertices);
    vbd.Usage = D3D11_USAGE_IMMUTABLE;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vb_init = {kPinwheelVertices, 0, 0};
    ID3D11Buffer *vb = NULL;
    if (device->lpVtbl->CreateBuffer(device, &vbd, &vb_init, &vb) < 0 || !vb) {
        log_err("d3d11_probe: CreateBuffer(VB) failed\n");
        ExitProcess(10);
    }

    D3D11_BUFFER_DESC cbd;
    memset(&cbd, 0, sizeof(cbd));
    cbd.ByteWidth = 16;
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ID3D11Buffer *cb = NULL;
    if (device->lpVtbl->CreateBuffer(device, &cbd, NULL, &cb) < 0 || !cb) {
        log_err("d3d11_probe: CreateBuffer(CB) failed\n");
        ExitProcess(11);
    }

    ID3D11RenderTargetView *rtv = NULL;
    if (create_backbuffer_rtv(swapchain, device, &rtv) < 0 || !rtv) {
        log_err("d3d11_probe: CreateRenderTargetView failed\n");
        ExitProcess(12);
    }

    UINT cur_w = cfg.width;
    UINT cur_h = cfg.height;
    HANDLE heap = GetProcessHeap();
    uint32_t *frame_us = (uint32_t *)HeapAlloc(heap, 0, MAX_RECORDED_FRAMES * sizeof(uint32_t));
    uint32_t recorded_frames = 0;
    uint64_t total_frames = 0;

    LARGE_INTEGER qpc_freq_li, qpc_start_li, qpc_prev_li;
    QueryPerformanceFrequency(&qpc_freq_li);
    QueryPerformanceCounter(&qpc_start_li);
    qpc_prev_li = qpc_start_li;
    double qpc_freq = u64_to_f64((uint64_t)qpc_freq_li.QuadPart);
    if (qpc_freq <= 0.0) {
        qpc_freq = 1000000.0;
    }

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

        if (g_resized) {
            g_resized = 0;
            RECT rc;
            if (GetClientRect(hwnd, &rc)) {
                UINT nw = (UINT)(rc.right - rc.left);
                UINT nh = (UINT)(rc.bottom - rc.top);
                if (nw > 0 && nh > 0 && (nw != cur_w || nh != cur_h)) {
                    ctx->lpVtbl->OMSetRenderTargets(ctx, 0, NULL, NULL);
                    if (rtv) {
                        rtv->lpVtbl->Release(rtv);
                        rtv = NULL;
                    }
                    if (swapchain->lpVtbl->ResizeBuffers(swapchain, 0, nw, nh, DXGI_FORMAT_B8G8R8A8_UNORM, 0) >= 0) {
                        cur_w = nw;
                        cur_h = nh;
                    }
                    if (create_backbuffer_rtv(swapchain, device, &rtv) < 0 || !rtv) {
                        log_err("d3d11_probe: RTV recreate after resize failed\n");
                        ExitProcess(13);
                    }
                }
            }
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

        float t = (float)elapsed_s;
        float clear_rgba[4] = {
            0.07f + 0.04f * probe_sinf(t * 0.9f),
            0.10f + 0.05f * probe_sinf(t * 1.3f + 1.0f),
            0.16f + 0.06f * probe_sinf(t * 1.7f + 2.0f),
            1.0f,
        };
        float cb_data[4] = {
            t,
            cur_h > 0 ? (float)cur_w / (float)cur_h : 1.0f,
            (float)(uint32_t)total_frames,
            0.0f,
        };
        ctx->lpVtbl->UpdateSubresource(ctx, (ID3D11Resource *)cb, 0, NULL, cb_data, 0, 0);

        D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)cur_w, (float)cur_h, 0.0f, 1.0f};
        UINT stride = sizeof(Vertex);
        UINT offset = 0;
        ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &rtv, NULL);
        ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
        ctx->lpVtbl->ClearRenderTargetView(ctx, rtv, clear_rgba);
        ctx->lpVtbl->IASetInputLayout(ctx, layout);
        ctx->lpVtbl->IASetVertexBuffers(ctx, 0, 1, &vb, &stride, &offset);
        ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->lpVtbl->VSSetShader(ctx, vs, NULL, 0);
        ctx->lpVtbl->VSSetConstantBuffers(ctx, 0, 1, &cb);
        ctx->lpVtbl->PSSetShader(ctx, ps, NULL, 0);
        ctx->lpVtbl->PSSetConstantBuffers(ctx, 0, 1, &cb);
        ctx->lpVtbl->Draw(ctx, 9, 0);

        hr = swapchain->lpVtbl->Present(swapchain, cfg.vsync, 0);
        if (hr == DXGI_STATUS_OCCLUDED) {
            Sleep(16);
        } else if (hr < 0) {
            log_err("d3d11_probe: IDXGISwapChain::Present failed\n");
            ExitProcess(14);
        }

        LARGE_INTEGER after_li;
        QueryPerformanceCounter(&after_li);
        double dt_us = u64_to_f64((uint64_t)(after_li.QuadPart - qpc_prev_li.QuadPart)) * 1000000.0 / qpc_freq;
        qpc_prev_li = after_li;
        total_frames++;
        if (frame_us && total_frames > 1 && recorded_frames < MAX_RECORDED_FRAMES) {
            frame_us[recorded_frames++] = (uint32_t)(dt_us + 0.5);
        }
    }

    LARGE_INTEGER end_li;
    QueryPerformanceCounter(&end_li);
    double total_s = u64_to_f64((uint64_t)(end_li.QuadPart - qpc_start_li.QuadPart)) / qpc_freq;
    double avg_fps = total_s > 0.0 ? u64_to_f64(total_frames) / total_s : 0.0;

    double min_ms = 0.0, p50_ms = 0.0, p95_ms = 0.0, p99_ms = 0.0, max_ms = 0.0;
    if (frame_us && recorded_frames > 0) {
        sort_u32(frame_us, recorded_frames);
        min_ms = (double)frame_us[0] / 1000.0;
        p50_ms = (double)frame_us[(recorded_frames * 50u) / 100u] / 1000.0;
        p95_ms = (double)frame_us[(recorded_frames * 95u) / 100u] / 1000.0;
        p99_ms = (double)frame_us[(recorded_frames * 99u) / 100u] / 1000.0;
        max_ms = (double)frame_us[recorded_frames - 1u] / 1000.0;
    }

    char report[1024];
    BufWriter bw = {report, sizeof(report), 0};
    bw_puts(&bw, "{\n  \"api\": \"d3d11\",\n  \"arch\": \"x86_64\",\n  \"adapter\": \"");
    bw_put_json_escaped(&bw, adapter_name);
    bw_puts(&bw, "\",\n  \"vendor_id\": \"");
    bw_put_hex32(&bw, vendor_id);
    bw_puts(&bw, "\",\n  \"device_id\": \"");
    bw_put_hex32(&bw, device_id);
    bw_puts(&bw, "\",\n  \"feature_level\": \"");
    bw_put_hex32(&bw, (uint32_t)chosen_fl);
    bw_puts(&bw, "\",\n  \"frames\": ");
    bw_put_u64(&bw, total_frames);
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
    ctx->lpVtbl->OMSetRenderTargets(ctx, 0, NULL, NULL);
    if (rtv) {
        rtv->lpVtbl->Release(rtv);
    }
    if (cb) {
        cb->lpVtbl->Release(cb);
    }
    if (vb) {
        vb->lpVtbl->Release(vb);
    }
    if (layout) {
        layout->lpVtbl->Release(layout);
    }
    if (ps) {
        ps->lpVtbl->Release(ps);
    }
    if (vs) {
        vs->lpVtbl->Release(vs);
    }
    ctx->lpVtbl->Release(ctx);
    swapchain->lpVtbl->Release(swapchain);
    device->lpVtbl->Release(device);
    if (!g_should_close) {
        DestroyWindow(hwnd);
    }
    ExitProcess(0);
}
