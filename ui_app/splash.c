/*
 * splash.c - borderless GDI+ splash window shown before the wizard.
 *
 * The window is a plain WS_POPUP window painted in WM_PAINT; scaling and
 * decoding are handled by GDI+ so PNG/JPG/BMP all work without extra code.
 * The message loop inside splash_run() is bounded by the requested duration,
 * which keeps the "appear -> work -> disappear" sequence deterministic.
 */

#include "splash.h"

#include <objidl.h>          /* PROPID must exist before gdiplus.h */
#include <gdiplus.h>

#include <wchar.h>

#define SPLASH_CLASS_NAME L"InstallerSplashWindow"
#define SPLASH_IDLE_MS    20u

typedef struct SplashState {
    GpImage *image;
    int width;
    int height;
    BOOL dismissed;
} SplashState;

static SplashState g_splash;

static BOOL splash_image_path(wchar_t *path, size_t capacity)
{
    static const wchar_t *const extensions[] = {
        L".png", L".jpg", L".jpeg", L".bmp"
    };
    wchar_t base[MAX_PATH];
    wchar_t *dot = NULL;
    DWORD length;
    size_t i;

    length = GetModuleFileNameW(NULL, base, (DWORD)(sizeof base / sizeof base[0]));
    if (length == 0 || length >= (DWORD)(sizeof base / sizeof base[0])) {
        return FALSE;
    }
    for (i = 0; i < length; ++i) {
        if (base[i] == L'\\') {
            dot = NULL;
        } else if (base[i] == L'.') {
            dot = base + i;
        }
    }
    if (dot != NULL) {
        *dot = L'\0';
    }
    for (i = 0; i < sizeof extensions / sizeof extensions[0]; ++i) {
        if (swprintf(path, capacity, L"%ls%ls", base, extensions[i]) < 0) {
            return FALSE;
        }
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) {
            return TRUE;
        }
    }
    return FALSE;
}

static LRESULT CALLBACK splash_window_proc(HWND window, UINT message,
                                           WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(window, &paint);
        GpGraphics *graphics = NULL;

        if (g_splash.image != NULL &&
            GdipCreateFromHDC(dc, &graphics) == 0) {
            GdipGraphicsClear(graphics, 0xFFFFFFFFu);
            (void)GdipSetInterpolationMode(graphics,
                                           InterpolationModeHighQualityBicubic);
            (void)GdipSetSmoothingMode(graphics, SmoothingModeHighQuality);
            (void)GdipDrawImageRectI(graphics, g_splash.image, 0, 0,
                                     g_splash.width, g_splash.height);
            GdipDeleteGraphics(graphics);
        } else {
            RECT area;

            GetClientRect(window, &area);
            FillRect(dc, &area, (HBRUSH)GetStockObject(WHITE_BRUSH));
        }
        EndPaint(window, &paint);
        return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_KEYDOWN:
    case WM_CLOSE:
        g_splash.dismissed = TRUE;
        return 0;
    case WM_DESTROY:
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

static BOOL splash_register_class(HINSTANCE instance)
{
    WNDCLASSEXW wc;

    ZeroMemory(&wc, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = splash_window_proc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = NULL;
    wc.lpszClassName = SPLASH_CLASS_NAME;
    if (RegisterClassExW(&wc) != 0) {
        return TRUE;
    }
    return GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

void splash_run(unsigned int duration_ms)
{
    wchar_t path[MAX_PATH];
    GdiplusStartupInput startup_input;
    ULONG_PTR token = 0;
    HINSTANCE instance = GetModuleHandleW(NULL);
    HWND window;
    UINT image_width = 0;
    UINT image_height = 0;
    RECT work;
    int width;
    int height;
    int max_width;
    int max_height;
    int x;
    int y;
    DWORD start;
    MSG message;

    if (duration_ms == 0u || !splash_image_path(path, MAX_PATH)) {
        return;
    }

    ZeroMemory(&g_splash, sizeof g_splash);
    ZeroMemory(&startup_input, sizeof startup_input);
    startup_input.GdiplusVersion = 1;
    if (GdiplusStartup(&token, &startup_input, NULL) != 0) {
        return;
    }
    if (GdipLoadImageFromFile(path, &g_splash.image) != 0 ||
        g_splash.image == NULL) {
        GdiplusShutdown(token);
        return;
    }
    if (GdipGetImageWidth(g_splash.image, &image_width) != 0 ||
        GdipGetImageHeight(g_splash.image, &image_height) != 0 ||
        image_width == 0u || image_height == 0u) {
        GdipDisposeImage(g_splash.image);
        GdiplusShutdown(token);
        return;
    }

    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        SetRect(&work, 0, 0, GetSystemMetrics(SM_CXSCREEN),
                GetSystemMetrics(SM_CYSCREEN));
    }
    width = (int)image_width;
    height = (int)image_height;
    max_width = (work.right - work.left) * 3 / 4;
    max_height = (work.bottom - work.top) * 3 / 4;
    if (max_width > 0 && width > max_width) {
        height = height * max_width / width;
        width = max_width;
        if (height < 1) {
            height = 1;
        }
    }
    if (max_height > 0 && height > max_height) {
        width = width * max_height / height;
        height = max_height;
        if (width < 1) {
            width = 1;
        }
    }
    g_splash.width = width;
    g_splash.height = height;

    if (!splash_register_class(instance)) {
        GdipDisposeImage(g_splash.image);
        GdiplusShutdown(token);
        return;
    }
    x = work.left + ((work.right - work.left) - width) / 2;
    y = work.top + ((work.bottom - work.top) - height) / 2;
    window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
                             SPLASH_CLASS_NAME, L"", WS_POPUP | WS_BORDER,
                             x, y, width, height, NULL, NULL, instance, NULL);
    if (window == NULL) {
        GdipDisposeImage(g_splash.image);
        GdiplusShutdown(token);
        return;
    }
    ShowWindow(window, SW_SHOWNOACTIVATE);
    UpdateWindow(window);

    start = GetTickCount();
    while (!g_splash.dismissed) {
        DWORD elapsed = GetTickCount() - start;
        DWORD wait;

        if (elapsed >= duration_ms) {
            break;
        }
        wait = duration_ms - elapsed;
        if (wait > SPLASH_IDLE_MS) {
            wait = SPLASH_IDLE_MS;
        }
        if (MsgWaitForMultipleObjects(0, NULL, FALSE, wait, QS_ALLINPUT) ==
            WAIT_OBJECT_0) {
            while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
                if (message.message == WM_QUIT) {
                    g_splash.dismissed = TRUE;
                    break;
                }
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
    }
    if (IsWindow(window)) {
        DestroyWindow(window);
    }
    if (g_splash.image != NULL) {
        GdipDisposeImage(g_splash.image);
        g_splash.image = NULL;
    }
    GdiplusShutdown(token);
}
