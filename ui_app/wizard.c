/*
 * wizard.c - InstallShield-style Windows installer wizard.
 *
 * Layout (all metrics scale with the monitor DPI):
 *
 *   +--------------------------------------------------+
 *   | header band: application name + version           |  64 px
 *   +---------+----------------------------------------+
 *   | left    | page title                             |
 *   | panel   | page body (static / edit / list view)  |
 *   |         |                                        |
 *   +---------+----------------------------------------+
 *   | separator                  [ Назад ] [ Далее ] [Отмена]
 *   +--------------------------------------------------+
 *
 * Pages are described by `WizardPage` and enabled through [Wizard].  The
 * installation itself runs on a worker thread: every selected package is
 * unpacked by archive_engine/ into <installation folder>\<SubDir>, which reports
 * exact byte progress, the current file and every created item back to the UI
 * thread ("WizardProgressInfo" + WM_WIZARD_PROGRESS).  Cancelling sets
 * `cancel_requested`; the engine then stops, deletes the files of the package it
 * was working on and the wizard deletes the items of the packages before it, so
 * an aborted installation leaves nothing behind.  All UI state lives in
 * WizardState, so switching pages (and WM_DPICHANGED) never loses data.
 *
 * Multi-volume archives: when one volume of a .partN.rar/.rNN set is not in
 * the folder of the first volume, the engine asks the wizard for it
 * (archive_volume_fn).  On the UI thread the dialog runs inline; from the worker
 * thread the request is published in WizardState and the UI is woken with
 * WM_WIZARD_VOLUME, so the "insert the next disk" dialog always lives on the
 * thread that owns the windows.
 */

#include "wizard.h"

#include <windows.h>
#include <commctrl.h>
#include <shobjidl.h>
#include <objbase.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "archive_engine.h"
#include "config.h"
#include "i18n.h"
#include "manifest.h"
#include "resource.h"
#include "shell_integration.h"
#include "text_encoding.h"

#define WIZARD_CLASS_NAME L"InstallerWizardWindow"

/* Control identifiers. */
#define IDC_BACK      1001
#define IDC_NEXT      1002
#define IDC_CANCEL    1003
#define IDC_BROWSE    1010
#define IDC_DIR_EDIT  1011
#define IDC_PACKAGES  1012
#define IDC_PROGRESS  1013
#define IDC_PERCENT   1014
#define IDC_STATUS    1015
#define IDC_README    1016
#define IDC_RUN_APP   1017
#define IDC_CURRENT   1018

/* Messages posted by the worker thread. */
#define WM_WIZARD_PROGRESS (WM_APP + 14)   /* wparam/lparam unused        */
#define WM_WIZARD_DONE     (WM_APP + 15)   /* wparam = WizardOutcome      */
#define WM_WIZARD_VOLUME   (WM_APP + 16)   /* wparam/lparam unused        */

/*
 * Buttons of the "insert the next disk" task dialog (not control ids).  The
 * first one is labelled "OK" (i18n I18N_VOLUME_RETRY) because it only confirms
 * that the requested disk is in the drive now.
 */
#define WIZARD_VOLUME_RETRY  1201
#define WIZARD_VOLUME_BROWSE 1202

/* Result of the worker thread, passed to WM_WIZARD_DONE. */
#define WIZARD_OUTCOME_OK        0
#define WIZARD_OUTCOME_CANCELLED 1
#define WIZARD_OUTCOME_FAILED    2

/* Buffer size for the short strings drawn in the header / left panel. */
#define WIZARD_TITLE_LEN  256

/* Length of the "current file" string published by the worker thread. */
#define WIZARD_REL_LEN    260

/* Page identifiers; also the values stored in WizardState.pages[]. */
typedef enum WizardPage {
    WP_WELCOME = 0,
    WP_README,
    WP_DESTINATION,
    WP_COMPONENTS,
    WP_INSTALLING,
    WP_FINISH,
    WP_COUNT
} WizardPage;

/* Layout metrics in 96 dpi units; wizard_scale() converts them. */
#define LAYOUT_CLIENT_W 640
#define LAYOUT_CLIENT_H 420
#define LAYOUT_HEADER_H 64
#define LAYOUT_LEFT_W   168
#define LAYOUT_FOOTER_H 56
#define LAYOUT_MARGIN   16
#define LAYOUT_BUTTON_W 92
#define LAYOUT_BUTTON_H 26

/*
 * The wizard window has a fixed size: no WS_THICKFRAME / WS_MAXIMIZEBOX, so it
 * cannot be resized by dragging its edges or maximized to the whole screen.
 */
#define WIZARD_WINDOW_STYLE \
    (WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN)

/*
 * Progress snapshot published by the worker thread and read by the UI thread
 * (WizardState.state_lock).  A snapshot keeps the message payload free of
 * pointers, so a WM_WIZARD_PROGRESS that arrives after the window is gone can
 * never leak or dangle.
 */
typedef struct WizardProgressInfo {
    int percent;                /* 0..100 over all selected packages      */
    size_t package;             /* index into manifest->packages          */
    wchar_t current[WIZARD_REL_LEN];   /* file being unpacked, "" = none   */
} WizardProgressInfo;

/*
 * One "insert the next disk" request.  The worker thread fills `path` and
 * `capacity`, posts WM_WIZARD_VOLUME and waits for `volume_answer`; the UI
 * thread runs the dialog, writes the resolved path back and signals the event.
 * Everything is guarded by WizardState.state_lock.
 */
typedef struct WizardVolumeRequest {
    wchar_t path[CFG_PATH_CAP];  /* in: volume expected, out: resolved path */
    size_t capacity;             /* characters the engine buffer has        */
    BOOL answered;               /* the UI thread finished the dialog       */
    BOOL accepted;               /* ... and the volume is readable          */
} WizardVolumeRequest;

typedef struct WizardState {
    HINSTANCE instance;
    HWND window;
    const CfgManifest *manifest;

    UINT dpi;
    HFONT font_body;
    HFONT font_bold;
    HFONT font_title;
    HFONT font_small;

    WizardPage pages[WP_COUNT];
    int page_count;
    int page_index;

    wchar_t install_dir[CFG_PATH_CAP];
    /*
     * Folder of the medium that is being read right now.  Every package is
     * looked for here first; the folder is updated whenever an archive is found
     * (drive search, the manifest folder or the "next disk" dialog), so one
     * disk change is enough for all archives stored on that disk.
     */
    wchar_t active_media_dir[CFG_PATH_CAP];
    /*
     * Private copy of setup.exe in %TEMP%, created by the worker before the
     * first archive is located.  A multi-disc installation is usually started
     * from disc 1, which has been swapped out by the time unins000.exe and the
     * elevated --apply-reg pass need the executable, so GetModuleFileNameW()
     * alone is not a usable source.  Empty when caching failed: the final
     * steps then fall back to the running image.
     */
    wchar_t staged_exe[CFG_PATH_CAP];
    BOOL *selected;             /* CFG_MAX_PACKAGES flags, UI state      */
    size_t selected_count;

    HWND back;
    HWND next;
    HWND cancel;
    HWND heading;
    HWND body_text;
    HWND current;
    HWND dir_edit;
    HWND browse;
    HWND space;
    HWND readme;
    HWND packages;
    HWND progress;
    HWND percent;
    HWND status;
    HWND run_app;

    volatile LONG cancel_requested;
    HANDLE worker;
    int current_package;
    BOOL syncing_checks;
    BOOL finished_ok;
    int exit_code;
    /*
     * Set while wizard_advance_once() runs.  The volume prompt and the message
     * boxes run their own message loops, so a posted WM_COMMAND / IDC_NEXT can
     * arrive while the wizard is still inside wizard_advance(); such a command
     * is ignored instead of advancing a second time (that jumped from the
     * components page straight to the finish page and skipped the finalisation).
     */
    BOOL advancing;

    /* Required sizes (SizeMB or physical archive size), filled lazily by
     * wizard_package_size(). */
    uint64_t package_bytes[CFG_MAX_PACKAGES];
    BOOL package_bytes_known[CFG_MAX_PACKAGES];
    uint64_t required_bytes;    /* sum over the selected packages        */
    uint64_t total_bytes;       /* SizeMB total for the progress (0 = per package) */

    /* What the installation folder looked like before the first write, so a
     * rollback never deletes a folder the user already had. */
    BOOL install_dir_existed;
    BOOL dest_existed[CFG_MAX_PACKAGES];

    /* Worker -> UI channel. */
    CRITICAL_SECTION state_lock;
    BOOL lock_ready;
    WizardProgressInfo progress_info;
    wchar_t error_text[CFG_TEXT_CAP];
    int error_package;

    /* Worker -> UI "insert the next disk" handshake (see WizardVolumeRequest). */
    DWORD ui_thread;            /* thread that owns the windows           */
    HANDLE volume_answer;       /* auto-reset, signalled by the UI thread  */
    WizardVolumeRequest volume_request;
    BOOL volume_pending;        /* a request is waiting for its answer    */

    /* Absolute paths created by the worker, newest last; used to undo an
     * interrupted installation. */
    wchar_t **created_files;
    size_t created_file_count;
    size_t created_file_capacity;
    wchar_t **created_dirs;
    size_t created_dir_count;
    size_t created_dir_capacity;

    HICON icon_big;
    HICON icon_small;
    BOOL icons_owned;           /* FALSE for the shared IDI_APPLICATION */
} WizardState;

static LRESULT CALLBACK wizard_window_proc(HWND window, UINT message,
                                           WPARAM wparam, LPARAM lparam);

/* Defined with the post-installation steps, used by wizard_advance(). */
static void wizard_launch_finish_app(WizardState *state);
/* ------------------------------------------------------------------ */
/*  Small helpers                                                      */
/* ------------------------------------------------------------------ */

static int wizard_scale(const WizardState *state, int value)
{
    return MulDiv(value, (int)state->dpi, 96);
}

static WizardState *wizard_state_of(HWND window)
{
    return (WizardState *)GetWindowLongPtrW(window, GWLP_USERDATA);
}

static HFONT wizard_create_font(UINT dpi, int points, BOOL bold)
{
    LOGFONTW lf;

    ZeroMemory(&lf, sizeof lf);
    lf.lfHeight = -MulDiv(points, (int)dpi, 72);
    lf.lfWeight = bold ? FW_BOLD : FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lf.lfPitchAndFamily = DEFAULT_PITCH | FF_SWISS;
    lstrcpynW(lf.lfFaceName, L"Segoe UI", LF_FACESIZE);
    return CreateFontIndirectW(&lf);
}

static void wizard_release_fonts(WizardState *state)
{
    if (state->font_body != NULL) {
        DeleteObject(state->font_body);
        state->font_body = NULL;
    }
    if (state->font_bold != NULL) {
        DeleteObject(state->font_bold);
        state->font_bold = NULL;
    }
    if (state->font_title != NULL) {
        DeleteObject(state->font_title);
        state->font_title = NULL;
    }
    if (state->font_small != NULL) {
        DeleteObject(state->font_small);
        state->font_small = NULL;
    }
}

static void wizard_send_font(HWND control, HFONT font)
{
    if (control != NULL && font != NULL) {
        SendMessageW(control, WM_SETFONT, (WPARAM)font, (LPARAM)TRUE);
    }
}

static void wizard_apply_fonts(WizardState *state)
{
    wizard_send_font(state->heading, state->font_title);
    wizard_send_font(state->body_text, state->font_body);
    wizard_send_font(state->current, state->font_small);
    wizard_send_font(state->dir_edit, state->font_body);
    wizard_send_font(state->browse, state->font_body);
    wizard_send_font(state->space, state->font_small);
    wizard_send_font(state->readme, state->font_body);
    wizard_send_font(state->packages, state->font_body);
    wizard_send_font(state->percent, state->font_bold);
    wizard_send_font(state->status, state->font_small);
    wizard_send_font(state->run_app, state->font_body);
    wizard_send_font(state->back, state->font_body);
    wizard_send_font(state->next, state->font_body);
    wizard_send_font(state->cancel, state->font_body);
}

static void wizard_create_fonts(WizardState *state)
{
    wizard_release_fonts(state);
    state->font_body = wizard_create_font(state->dpi, 9, FALSE);
    state->font_bold = wizard_create_font(state->dpi, 9, TRUE);
    state->font_title = wizard_create_font(state->dpi, 15, TRUE);
    state->font_small = wizard_create_font(state->dpi, 8, FALSE);
    wizard_apply_fonts(state);
}

static void wizard_show(HWND control, BOOL visible)
{
    if (control != NULL) {
        ShowWindow(control, visible ? SW_SHOW : SW_HIDE);
    }
}

static void wizard_move(HWND control, int x, int y, int width, int height)
{
    if (control != NULL) {
        SetWindowPos(control, NULL, x, y, width, height,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

/* ------------------------------------------------------------------ */
/*  Window icons                                                       */
/* ------------------------------------------------------------------ */

/* IDI_APP_ICON from app.rc, rendered at the system metric size. */
static HICON wizard_load_icon(HINSTANCE instance, int metric)
{
    int size = GetSystemMetrics(metric);

    if (size <= 0) {
        size = 32;
    }
    return (HICON)LoadImageW(instance, MAKEINTRESOURCEW(IDI_APP_ICON),
                             IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
}

/*
 * Icons for the title bar, Alt+Tab and Explorer.  When the resource is
 * missing both slots fall back to the shared system icon, which must not be
 * passed to DestroyIcon() - hence the icons_owned flag.
 */
static void wizard_load_icons(WizardState *state)
{
    state->icon_big = wizard_load_icon(state->instance, SM_CXICON);
    state->icon_small = wizard_load_icon(state->instance, SM_CXSMICON);
    if (state->icon_big == NULL || state->icon_small == NULL) {
        if (state->icon_big != NULL) {
            DestroyIcon(state->icon_big);
        }
        if (state->icon_small != NULL) {
            DestroyIcon(state->icon_small);
        }
        state->icon_big = LoadIconW(NULL, IDI_APPLICATION);
        state->icon_small = LoadIconW(NULL, IDI_APPLICATION);
        state->icons_owned = FALSE;
        return;
    }
    state->icons_owned = TRUE;
}

static void wizard_destroy_icons(WizardState *state)
{
    if (state->icons_owned) {
        if (state->icon_big != NULL) {
            DestroyIcon(state->icon_big);
        }
        if (state->icon_small != NULL) {
            DestroyIcon(state->icon_small);
        }
    }
    state->icon_big = NULL;
    state->icon_small = NULL;
    state->icons_owned = FALSE;
}

/* Vertical gradient built from solid strips (keeps msimg32 out of the build). */
static void wizard_fill_gradient(HDC dc, const RECT *area, COLORREF from,
                                 COLORREF to)
{
    int height = area->bottom - area->top;
    int strips;
    int i;

    if (height <= 0 || area->right <= area->left) {
        return;
    }
    strips = (height < 48) ? height : 48;
    for (i = 0; i < strips; ++i) {
        RECT strip;
        HBRUSH brush;
        int red = GetRValue(from) + (GetRValue(to) - GetRValue(from)) * i /
                                   strips;
        int green = GetGValue(from) + (GetGValue(to) - GetGValue(from)) * i /
                                     strips;
        int blue = GetBValue(from) + (GetBValue(to) - GetBValue(from)) * i /
                                    strips;

        strip.left = area->left;
        strip.right = area->right;
        strip.top = area->top + height * i / strips;
        strip.bottom = area->top + height * (i + 1) / strips;
        brush = CreateSolidBrush(RGB(red, green, blue));
        if (brush != NULL) {
            FillRect(dc, &strip, brush);
            DeleteObject(brush);
        }
    }
}

static void wizard_fill_rect(HDC dc, int left, int top, int right, int bottom,
                             COLORREF color)
{
    RECT area;
    HBRUSH brush = CreateSolidBrush(color);

    if (brush == NULL) {
        return;
    }
    SetRect(&area, left, top, right, bottom);
    FillRect(dc, &area, brush);
    DeleteObject(brush);
}

static void wizard_draw_text(HDC dc, HFONT font, COLORREF color,
                             const wchar_t *text, const RECT *area, UINT flags)
{
    RECT target = *area;
    HGDIOBJ previous;
    COLORREF previous_color;
    int previous_mode;

    if (text == NULL || text[0] == L'\0') {
        return;
    }
    previous = SelectObject(dc, font);
    previous_color = SetTextColor(dc, color);
    previous_mode = SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, text, -1, &target, flags);
    SetBkMode(dc, previous_mode);
    SetTextColor(dc, previous_color);
    SelectObject(dc, previous);
}
/* ------------------------------------------------------------------ */
/*  Layout                                                             */
/* ------------------------------------------------------------------ */

static void wizard_body_rect(const WizardState *state, RECT *area)
{
    RECT client;

    GetClientRect(state->window, &client);
    area->left = wizard_scale(state, LAYOUT_LEFT_W) + wizard_scale(state, 24);
    area->top = wizard_scale(state, LAYOUT_HEADER_H) + wizard_scale(state, 20);
    area->right = client.right - wizard_scale(state, LAYOUT_MARGIN);
    area->bottom = client.bottom - wizard_scale(state, LAYOUT_FOOTER_H) -
                   wizard_scale(state, 10);
}

static void wizard_layout(WizardState *state)
{
    RECT client;
    RECT body;
    int margin;
    int gap;
    int button_w;
    int button_h;
    int button_x;
    int button_y;
    int width;
    int top;

    if (state->window == NULL || state->page_count == 0) {
        return;
    }
    margin = wizard_scale(state, LAYOUT_MARGIN);
    gap = wizard_scale(state, 8);
    button_w = wizard_scale(state, LAYOUT_BUTTON_W);
    button_h = wizard_scale(state, LAYOUT_BUTTON_H);

    GetClientRect(state->window, &client);
    button_y = client.bottom - margin - button_h;
    button_x = client.right - margin - button_w;
    wizard_move(state->cancel, button_x, button_y, button_w, button_h);
    button_x -= button_w + gap;
    wizard_move(state->next, button_x, button_y, button_w, button_h);
    button_x -= button_w + gap;
    wizard_move(state->back, button_x, button_y, button_w, button_h);

    wizard_body_rect(state, &body);
    width = body.right - body.left;
    /*
     * The page title uses the 15 pt bold font, so a 24 px box clipped the
     * descenders of the Cyrillic letters: 32 px and the body starts 44 px below
     * the top of the body area.
     */
    wizard_move(state->heading, body.left, body.top, width,
                wizard_scale(state, 32));
    top = body.top + wizard_scale(state, 44);
    wizard_move(state->body_text, body.left, top, width, body.bottom - top);

    switch (state->pages[state->page_index]) {
    case WP_README:
        wizard_move(state->readme, body.left, top, width,
                    client.bottom - margin - wizard_scale(state, LAYOUT_FOOTER_H) -
                        top);
        break;

    case WP_DESTINATION: {
        int edit_h = wizard_scale(state, 24);
        int browse_w = wizard_scale(state, 84);
        /* The description wraps to three lines in RU and EN, so reserve the
         * room for it instead of leaving the folder row on top of it. */
        int text_h = wizard_scale(state, 52);
        int row = body.top + wizard_scale(state, 108);

        wizard_move(state->body_text, body.left, top, width, text_h);
        wizard_move(state->dir_edit, body.left, row, width - browse_w - gap,
                    edit_h);
        wizard_move(state->browse, body.right - browse_w,
                    row - wizard_scale(state, 2), browse_w,
                    wizard_scale(state, 28));
        wizard_move(state->space, body.left, row + edit_h + wizard_scale(state, 12),
                    width, wizard_scale(state, 44));
        break;
    }

    case WP_COMPONENTS: {
        int list_top = body.top + wizard_scale(state, 88);
        int space_h = wizard_scale(state, 24);

        wizard_move(state->body_text, body.left, top, width,
                    wizard_scale(state, 32));
        wizard_move(state->packages, body.left, list_top, width,
                    body.bottom - list_top - space_h - wizard_scale(state, 6));
        wizard_move(state->space, body.left, body.bottom - space_h, width,
                    space_h);
        break;
    }

    case WP_INSTALLING: {
        /* Paragraph, then the file in flight on its own line (it is ellipsized
         * instead of wrapping), then a visibly separated progress bar.  Both
         * long-path lines keep exactly the width of the bar so a deep path can
         * never paint past the right edge of the window. */
        int current_top = top + wizard_scale(state, 48);
        int bar_top = top + wizard_scale(state, 88);
        int percent_w = wizard_scale(state, 60);
        int bar_w = width - percent_w - gap;

        wizard_move(state->body_text, body.left, top, width,
                    wizard_scale(state, 44));
        wizard_move(state->current, body.left, current_top, bar_w,
                    wizard_scale(state, 20));
        wizard_move(state->progress, body.left, bar_top, bar_w,
                    wizard_scale(state, 18));
        wizard_move(state->percent, body.right - percent_w,
                    bar_top - wizard_scale(state, 3), percent_w,
                    wizard_scale(state, 22));
        wizard_move(state->status, body.left, bar_top + wizard_scale(state, 28),
                    bar_w, wizard_scale(state, 22));
        break;
    }

    case WP_FINISH:
        wizard_move(state->run_app, body.left, body.top + wizard_scale(state, 120),
                    width, wizard_scale(state, 24));
        break;

    case WP_WELCOME:
    case WP_COUNT:
    default:
        break;
    }
    InvalidateRect(state->window, NULL, TRUE);
}
/* ------------------------------------------------------------------ */
/*  Painting                                                           */
/* ------------------------------------------------------------------ */

static void wizard_paint(WizardState *state, HDC dc)
{
    const CfgGeneral *general = &state->manifest->general;
    RECT client;
    RECT area;
    wchar_t text[WIZARD_TITLE_LEN];
    int header_h = wizard_scale(state, LAYOUT_HEADER_H);
    int left_w = wizard_scale(state, LAYOUT_LEFT_W);
    int footer_h = wizard_scale(state, LAYOUT_FOOTER_H);
    int margin = wizard_scale(state, LAYOUT_MARGIN);

    GetClientRect(state->window, &client);
    wizard_fill_rect(dc, 0, 0, client.right, client.bottom, RGB(255, 255, 255));

    /* Header band with the product name. */
    SetRect(&area, 0, 0, client.right, header_h);
    wizard_fill_gradient(dc, &area, RGB(0x1D, 0x4E, 0x89), RGB(0x2E, 0x75, 0xB6));
    wizard_fill_rect(dc, 0, header_h - wizard_scale(state, 2), client.right,
                     header_h, RGB(0x17, 0x3F, 0x6E));

    SetRect(&area, margin, wizard_scale(state, 4), client.right - margin,
            wizard_scale(state, 40));
    wizard_draw_text(dc, state->font_title, RGB(255, 255, 255),
                     general->app_name, &area,
                     DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS |
                         DT_NOPREFIX);

    (void)swprintf(text, WIZARD_TITLE_LEN, i18n_text(I18N_HEADER_SUBTITLE),
                   general->app_version);
    SetRect(&area, margin, wizard_scale(state, 36), client.right - margin,
            header_h - wizard_scale(state, 2));
    wizard_draw_text(dc, state->font_small, RGB(0xD6, 0xE4, 0xF5), text, &area,
                     DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS |
                         DT_NOPREFIX);

    /* Left panel: light gradient plus publisher/version footer. */
    SetRect(&area, 0, header_h, left_w, client.bottom - footer_h);
    wizard_fill_gradient(dc, &area, RGB(0xF7, 0xFA, 0xFD),
                         RGB(0xDD, 0xE7, 0xF3));
    wizard_fill_rect(dc, left_w - 1, header_h, left_w,
                     client.bottom - footer_h, RGB(0xC3, 0xCE, 0xDD));

    if (general->publisher[0] != L'\0') {
        SetRect(&area, wizard_scale(state, 12),
                client.bottom - footer_h - wizard_scale(state, 92),
                left_w - wizard_scale(state, 12),
                client.bottom - footer_h - wizard_scale(state, 40));
        wizard_draw_text(dc, state->font_small, RGB(0x3A, 0x45, 0x55),
                         general->publisher, &area,
                         DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
    }
    (void)swprintf(text, WIZARD_TITLE_LEN, i18n_text(I18N_LEFT_VERSION),
                   general->app_version);
    SetRect(&area, wizard_scale(state, 12),
            client.bottom - footer_h - wizard_scale(state, 38),
            left_w - wizard_scale(state, 12),
            client.bottom - footer_h - wizard_scale(state, 18));
    wizard_draw_text(dc, state->font_small, RGB(0x6A, 0x74, 0x84), text, &area,
                     DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

    /* Separator above the navigation buttons. */
    wizard_fill_rect(dc, 0, client.bottom - footer_h, client.right,
                     client.bottom - footer_h + 1, RGB(0xC3, 0xCE, 0xDD));
}
/* ------------------------------------------------------------------ */
/*  Page content helpers                                               */
/* ------------------------------------------------------------------ */

static void wizard_readme_path(const WizardState *state, wchar_t *path,
                               size_t capacity)
{
    const wchar_t *file = state->manifest->wizard.readme_file;
    const wchar_t *source = state->manifest->source_path;
    size_t cut = 0;
    size_t i;

    if (file[0] == L'\0') {
        file = L"readme.txt";
    }
    if (file[0] == L'\\' || (file[0] != L'\0' && file[1] == L':')) {
        (void)swprintf(path, capacity, L"%ls", file);
        return;
    }
    for (i = 0; source[i] != L'\0'; ++i) {
        if (source[i] == L'\\' || source[i] == L'/') {
            cut = i + 1;
        }
    }
    (void)swprintf(path, capacity, L"%.*ls%ls", (int)cut, source, file);
}

static void wizard_load_readme(WizardState *state)
{
    wchar_t path[CFG_PATH_CAP];
    wchar_t *text = NULL;

    if (GetWindowTextLengthW(state->readme) > 0) {
        return;   /* already loaded; keep the user's scroll position */
    }
    wizard_readme_path(state, path, CFG_PATH_CAP);
    if (!text_load_file(path, &text, NULL)) {
        text = NULL;
    }
    SendMessageW(state->readme, WM_SETTEXT, 0,
                 (LPARAM)(text != NULL ? text
                                       : i18n_text(I18N_README_FALLBACK)));
    text_free(text);
}

static void wizard_sync_selection(WizardState *state)
{
    size_t i;
    size_t count = 0;

    state->syncing_checks = TRUE;
    for (i = 0; i < state->manifest->package_count; ++i) {
        BOOL checked = ListView_GetCheckState(state->packages, (int)i) != 0;

        if (state->manifest->packages[i].required) {
            checked = TRUE;
        }
        state->selected[i] = checked;
        if (checked) {
            ++count;
        }
    }
    state->selected_count = count;
    state->syncing_checks = FALSE;
}

static void wizard_fill_packages(WizardState *state)
{
    HWND header = (HWND)SendMessageW(state->packages, LVM_GETHEADER, 0, 0);
    size_t i;

    SendMessageW(state->packages, LVM_DELETEALLITEMS, 0, 0);
    if (header == NULL || Header_GetItemCount(header) == 0) {
        LVCOLUMNW column;

        ZeroMemory(&column, sizeof column);
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        column.pszText = (wchar_t *)i18n_text(I18N_COMPONENTS_COLUMN_NAME);
        column.cx = wizard_scale(state, 250);
        column.iSubItem = 0;
        SendMessageW(state->packages, LVM_INSERTCOLUMNW, 0, (LPARAM)&column);
        column.pszText = (wchar_t *)i18n_text(I18N_COMPONENTS_COLUMN_ARCHIVE);
        column.cx = wizard_scale(state, 190);
        column.iSubItem = 1;
        SendMessageW(state->packages, LVM_INSERTCOLUMNW, 1, (LPARAM)&column);
    }

    state->syncing_checks = TRUE;
    for (i = 0; i < state->manifest->package_count; ++i) {
        const CfgPackage *package = &state->manifest->packages[i];
        wchar_t label[CFG_NAME_CAP + 32];
        LVITEMW item;

        if (package->required) {
            (void)swprintf(label, sizeof label / sizeof label[0],
                           i18n_text(I18N_COMPONENTS_REQUIRED), package->name);
        } else {
            (void)lstrcpynW(label, package->name,
                            (int)(sizeof label / sizeof label[0]));
        }
        ZeroMemory(&item, sizeof item);
        item.mask = LVIF_TEXT;
        item.iItem = (int)i;
        item.pszText = label;
        SendMessageW(state->packages, LVM_INSERTITEMW, 0, (LPARAM)&item);
        item.iSubItem = 1;
        item.pszText = (wchar_t *)package->archive;
        SendMessageW(state->packages, LVM_SETITEMW, 0, (LPARAM)&item);
        ListView_SetCheckState(state->packages, (int)i,
                               state->selected[i] ? TRUE : FALSE);
    }
    state->syncing_checks = FALSE;
}
static const wchar_t *wizard_next_label(const WizardState *state)
{
    if (state->page_index + 1 < state->page_count &&
        state->pages[state->page_index + 1] == WP_INSTALLING) {
        return i18n_text(I18N_BUTTON_INSTALL);
    }
    return i18n_text(I18N_BUTTON_NEXT);
}

/* ------------------------------------------------------------------ */
/*  Source paths and unpacked sizes                                    */
/* ------------------------------------------------------------------ */

/* Folder of installer.ini with a trailing backslash; falls back to the folder
 * of the executable when the manifest was not loaded from a file. */
static void wizard_source_dir(const WizardState *state, wchar_t *dir,
                              size_t capacity)
{
    const wchar_t *source = state->manifest->source_path;
    size_t cut = 0;
    size_t i;

    for (i = 0; source[i] != L'\0'; ++i) {
        if (source[i] == L'\\' || source[i] == L'/') {
            cut = i + 1;
        }
    }
    if (cut > 0) {
        (void)swprintf(dir, capacity, L"%.*ls", (int)cut, source);
        return;
    }
    dir[0] = L'\0';
    if (capacity < 2) {
        return;
    }
    i = (size_t)GetModuleFileNameW(NULL, dir, (DWORD)capacity);
    if (i == 0 || i >= capacity) {
        dir[0] = L'\0';
        return;
    }
    while (i > 0) {
        --i;
        if (dir[i] == L'\\' || dir[i] == L'/') {
            dir[i + 1] = L'\0';
            return;
        }
    }
    dir[0] = L'\0';
}

/* ------------------------------------------------------------------ */
/*  Multi-volume archives: "insert the next disk"                      */
/* ------------------------------------------------------------------ */

/* TRUE when `path` names an existing file (a folder does not count). */
static BOOL wizard_is_file(const wchar_t *path)
{
    DWORD attributes = GetFileAttributesW(path);

    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

/* Folder picker.  S_OK = `out` holds the selection, S_FALSE = the user cancelled,
 * a failure code = the dialog could not be shown. */
static HRESULT wizard_pick_folder(WizardState *state, const wchar_t *title,
                                  wchar_t *out, size_t capacity)
{
    IFileOpenDialog *dialog = NULL;
    IShellItem *item = NULL;
    DWORD options = 0;
    HRESULT hr;
    HRESULT result = S_FALSE;

    if (out == NULL || capacity == 0) {
        return E_INVALIDARG;
    }
    out[0] = L'\0';
    hr = CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER,
                          &IID_IFileOpenDialog, (void **)&dialog);
    if (FAILED(hr) || dialog == NULL) {
        return FAILED(hr) ? hr : E_FAIL;
    }
    if (SUCCEEDED(dialog->lpVtbl->GetOptions(dialog, &options))) {
        (void)dialog->lpVtbl->SetOptions(dialog, options | FOS_PICKFOLDERS |
                                                     FOS_FORCEFILESYSTEM |
                                                     FOS_PATHMUSTEXIST);
    }
    (void)dialog->lpVtbl->SetTitle(dialog, title);
    hr = dialog->lpVtbl->Show(dialog, state->window);
    if (SUCCEEDED(hr)) {
        if (SUCCEEDED(dialog->lpVtbl->GetResult(dialog, &item)) && item != NULL) {
            LPWSTR path = NULL;

            if (SUCCEEDED(item->lpVtbl->GetDisplayName(item, SIGDN_FILESYSPATH,
                                                       &path)) &&
                path != NULL) {
                (void)lstrcpynW(out, path, (int)capacity);
                result = S_OK;
                CoTaskMemFree(path);
            }
            item->lpVtbl->Release(item);
        }
    } else if (hr != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        result = hr;
    }
    dialog->lpVtbl->Release(dialog);
    return result;
}

/* <folder>\<file> (a trailing separator of `folder` is ignored); FALSE when the
 * result would not fit into `capacity`. */
static BOOL wizard_join_path(wchar_t *out, size_t capacity,
                             const wchar_t *folder, const wchar_t *file)
{
    size_t used = wcslen(folder);

    while (used > 0 && (folder[used - 1] == L'\\' || folder[used - 1] == L'/')) {
        --used;
    }
    if (used == 0 || used + 1 + wcslen(file) + 1 > capacity) {
        return FALSE;
    }
    return swprintf(out, capacity, L"%.*ls\\%ls", (int)used, folder, file) > 0;
}

/* Folder part of `path` with a trailing backslash; "" for a bare file name. */
static void wizard_dir_of(const wchar_t *path, wchar_t *dir, size_t capacity)
{
    size_t cut = 0;
    size_t i;

    if (dir == NULL || capacity == 0) {
        return;
    }
    dir[0] = L'\0';
    if (path == NULL) {
        return;
    }
    for (i = 0; path[i] != L'\0'; ++i) {
        if (path[i] == L'\\' || path[i] == L'/') {
            cut = i + 1;
        }
    }
    if (cut > 0) {
        (void)swprintf(dir, capacity, L"%.*ls", (int)cut, path);
    }
}

/*
 * Remembers the folder of `file_path` as the active media folder.  The next
 * package is looked for there first, so a set of archives stored on one disk
 * only needs a single disk change.
 */
static void wizard_set_active_media_dir(WizardState *state,
                                        const wchar_t *file_path)
{
    if (state == NULL || file_path == NULL || file_path[0] == L'\0') {
        return;
    }
    wizard_dir_of(file_path, state->active_media_dir, CFG_PATH_CAP);
}

/* TRUE when `folder` names an existing directory (an empty name does not). */
static BOOL wizard_is_folder(const wchar_t *folder)
{
    DWORD attributes;

    if (folder == NULL || folder[0] == L'\0') {
        return FALSE;
    }
    attributes = GetFileAttributesW(folder);
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

/* <folder>\<file> when the file is there; FALSE otherwise. */
static BOOL wizard_find_in_folder(const wchar_t *folder,
                                  const wchar_t *file_name, wchar_t *found,
                                  size_t capacity)
{
    wchar_t path[CFG_PATH_CAP];

    if (!wizard_is_folder(folder) ||
        !wizard_join_path(path, CFG_PATH_CAP, folder, file_name) ||
        !wizard_is_file(path)) {
        return FALSE;
    }
    (void)lstrcpynW(found, path, (int)capacity);
    return TRUE;
}

/* Folder of setup.exe with a trailing backslash. */
static void wizard_exe_dir(wchar_t *dir, size_t capacity)
{
    wchar_t path[CFG_PATH_CAP];

    path[0] = L'\0';
    (void)GetModuleFileNameW(NULL, path, CFG_PATH_CAP);
    path[CFG_PATH_CAP - 1] = L'\0';
    wizard_dir_of(path, dir, capacity);
}

/*
 * Looks for one file the way a multi-disk set is assembled by hand: the folder
 * that is being read right now (the active media folder), the folder of
 * setup.exe, then the root of every logical drive and its first-level folders.
 * Returns TRUE with the full path in `found` when the file is there, so the
 * volume dialog is only shown for a disk that really is not inserted.
 */
static BOOL wizard_find_on_drives(const wchar_t *active_media_dir,
                                  const wchar_t *file_name, wchar_t *found,
                                  size_t capacity)
{
    wchar_t exe_dir[CFG_PATH_CAP];
    DWORD drives;
    unsigned letter;

    if (file_name == NULL || file_name[0] == L'\0') {
        return FALSE;
    }
    if (wizard_find_in_folder(active_media_dir, file_name, found, capacity)) {
        return TRUE;
    }
    wizard_exe_dir(exe_dir, CFG_PATH_CAP);
    if (wizard_find_in_folder(exe_dir, file_name, found, capacity)) {
        return TRUE;
    }
    drives = GetLogicalDrives();
    for (letter = 0; letter < 26; ++letter) {
        wchar_t root[4];
        wchar_t pattern[CFG_PATH_CAP];
        WIN32_FIND_DATAW data;
        HANDLE search;

        if ((drives & (1UL << letter)) == 0) {
            continue;
        }
        root[0] = (wchar_t)(L'A' + (wchar_t)letter);
        root[1] = L':';
        root[2] = L'\\';
        root[3] = L'\0';
        if (GetDriveTypeW(root) == DRIVE_NO_ROOT_DIR ||
            GetDriveTypeW(root) == DRIVE_UNKNOWN) {
            continue;
        }
        if (wizard_find_in_folder(root, file_name, found, capacity)) {
            return TRUE;
        }
        if (!wizard_join_path(pattern, CFG_PATH_CAP, root, L"*")) {
            continue;
        }
        search = FindFirstFileW(pattern, &data);
        if (search == INVALID_HANDLE_VALUE) {
            continue;
        }
        do {
            wchar_t folder[CFG_PATH_CAP];

            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
                (data.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) != 0 ||
                wcscmp(data.cFileName, L".") == 0 ||
                wcscmp(data.cFileName, L"..") == 0) {
                continue;
            }
            if (!wizard_join_path(folder, CFG_PATH_CAP, root, data.cFileName)) {
                continue;
            }
            if (wizard_find_in_folder(folder, file_name, found, capacity)) {
                (void)FindClose(search);
                return TRUE;
            }
        } while (FindNextFileW(search, &data));
        (void)FindClose(search);
    }
    return FALSE;
}

/*
 * Makes a found file usable for the engine: the path is used directly when the
 * engine buffer is large enough, otherwise the file is copied next to the
 * volume that is already there (UnRAR only accepts a replacement of the length
 * it asked for).
 */
static BOOL wizard_accept_volume(WizardState *state, wchar_t *path,
                                 size_t capacity, const wchar_t *found,
                                 const wchar_t *expected,
                                 const wchar_t *expected_dir)
{
    if (wcslen(found) + 1 <= capacity) {
        (void)lstrcpynW(path, found, (int)capacity);
        return TRUE;
    }
    if (!CopyFileW(found, expected, TRUE)) {
        wchar_t text[CFG_TEXT_CAP + CFG_PATH_CAP];

        (void)swprintf(text, sizeof text / sizeof text[0],
                       i18n_text(I18N_VOLUME_COPY_FAILED), expected_dir);
        MessageBoxW(state->window, text, i18n_text(I18N_VOLUME_HEADING),
                    MB_ICONERROR | MB_OK);
        return FALSE;
    }
    (void)lstrcpynW(path, expected, (int)capacity);
    return TRUE;
}

/*
 * Informational "insert the next disk" dialog: OK (the disk is in the drive
 * now), Browse (the volume sits in another folder) and Cancel.  A task dialog
 * is used when comctl32 6 is active - app.manifest asks for it - and a plain
 * OK/Cancel message box otherwise.  Cancel returns FALSE so the caller aborts
 * the installation and rolls back the files that were already unpacked.
 */
static int wizard_volume_dialog(WizardState *state, const wchar_t *volume_name)
{
    TASKDIALOG_BUTTON buttons[3];
    TASKDIALOGCONFIG config;
    wchar_t text[CFG_TEXT_CAP + CFG_PATH_CAP];
    int pressed = IDCANCEL;
    HRESULT hr;

    if (swprintf(text, sizeof text / sizeof text[0],
                 i18n_text(I18N_VOLUME_PROMPT), volume_name) < 0) {
        (void)lstrcpynW(text, volume_name,
                        (int)(sizeof text / sizeof text[0]));
    }
    buttons[0].nButtonID = WIZARD_VOLUME_RETRY;
    buttons[0].pszButtonText = i18n_text(I18N_VOLUME_RETRY);
    buttons[1].nButtonID = WIZARD_VOLUME_BROWSE;
    buttons[1].pszButtonText = i18n_text(I18N_BUTTON_BROWSE);
    buttons[2].nButtonID = IDCANCEL;
    buttons[2].pszButtonText = i18n_text(I18N_BUTTON_CANCEL);

    ZeroMemory(&config, sizeof config);
    config.cbSize = sizeof config;
    config.hwndParent = state->window;
    config.hInstance = state->instance;
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION |
                     TDF_POSITION_RELATIVE_TO_WINDOW;
    config.pszWindowTitle = i18n_text(I18N_CAPTION);
    config.pszMainIcon = TD_INFORMATION_ICON;
    config.pszMainInstruction = i18n_text(I18N_VOLUME_HEADING);
    config.pszContent = text;
    config.cButtons = 3;
    config.pButtons = buttons;
    config.nDefaultButton = WIZARD_VOLUME_RETRY;
    hr = TaskDialogIndirect(&config, &pressed, NULL, NULL);
    if (SUCCEEDED(hr)) {
        return pressed;
    }
    if (MessageBoxW(state->window, text, i18n_text(I18N_VOLUME_HEADING),
                    MB_ICONINFORMATION | MB_OKCANCEL | MB_DEFBUTTON1) ==
        IDOK) {
        return WIZARD_VOLUME_RETRY;
    }
    return IDCANCEL;
}

/*
 * Asks until the volume named by `path` is available or the user cancels.
 * `capacity` is the room the engine offers in `path`: when the user finds the
 * volume somewhere else and the full path does not fit, it is copied next to the
 * archive instead (UnRAR only accepts a replacement of the length it asked for).
 * Returns TRUE when `path` names a readable file afterwards.
 */
static BOOL wizard_volume_prompt(WizardState *state, wchar_t *path,
                                 size_t capacity)
{
    wchar_t expected[CFG_PATH_CAP];
    wchar_t expected_dir[CFG_PATH_CAP];
    wchar_t file[CFG_PATH_CAP];
    wchar_t folder[CFG_PATH_CAP];
    wchar_t found[CFG_PATH_CAP];
    const wchar_t *slash;

    (void)lstrcpynW(expected, path, CFG_PATH_CAP);
    slash = wcsrchr(expected, L'\\');
    (void)lstrcpynW(file, (slash != NULL) ? slash + 1 : expected, CFG_PATH_CAP);
    (void)lstrcpynW(expected_dir, expected, CFG_PATH_CAP);
    if (slash != NULL) {
        expected_dir[(size_t)(slash - expected)] = L'\0';
    } else {
        expected_dir[0] = L'\0';
    }

    for (;;) {
        int answer;

        if (wizard_is_file(expected)) {
            (void)lstrcpynW(path, expected, (int)capacity);
            return TRUE;
        }
        /*
         * Before the dialog: the volume may already be on another disk (the
         * active media folder, the setup.exe folder, a drive root or one of its
         * first-level folders).  Retry repeats the search, so a disk that was
         * just inserted is picked up without a dialog as well.
         */
        if (wizard_find_on_drives(expected_dir, file, found, CFG_PATH_CAP) &&
            wizard_accept_volume(state, path, capacity, found, expected,
                                 expected_dir)) {
            return TRUE;
        }
        answer = wizard_volume_dialog(state, file);
        if (answer == IDCANCEL) {
            return FALSE;
        }
        if (answer != WIZARD_VOLUME_BROWSE) {
            continue;   /* OK: look again where the engine expects it */
        }
        if (wizard_pick_folder(state, i18n_text(I18N_VOLUME_DIALOG_TITLE),
                                folder, CFG_PATH_CAP) != S_OK) {
            continue;
        }
        if (!wizard_join_path(found, CFG_PATH_CAP, folder, file) ||
            !wizard_is_file(found)) {
            MessageBoxW(state->window, i18n_text(I18N_VOLUME_NOT_FOUND),
                        i18n_text(I18N_VOLUME_HEADING),
                        MB_ICONINFORMATION | MB_OK);
            continue;
        }
        if (wizard_accept_volume(state, path, capacity, found, expected,
                                 expected_dir)) {
            return TRUE;
        }
        /* The copy failed and was reported; the next round verifies it. */
    }
}

/*
 * Worker thread side: publish the request, wake the UI thread and wait for its
 * answer.  Polling lets the wizard shut down even while a request is pending
 * (the user closing the window sets cancel_requested in wizard_run()).
 */
static bool wizard_volume_remote(WizardState *state, wchar_t *path,
                                 size_t path_len)
{
    BOOL accepted;

    if (state->volume_answer == NULL || !state->lock_ready) {
        return false;
    }
    EnterCriticalSection(&state->state_lock);
    ZeroMemory(&state->volume_request, sizeof state->volume_request);
    (void)lstrcpynW(state->volume_request.path, path,
                    (int)(sizeof state->volume_request.path /
                          sizeof state->volume_request.path[0]));
    state->volume_request.capacity = path_len;
    state->volume_pending = TRUE;
    LeaveCriticalSection(&state->state_lock);

    if (PostMessageW(state->window, WM_WIZARD_VOLUME, 0, 0)) {
        for (;;) {
            if (WaitForSingleObject(state->volume_answer, 100) == WAIT_OBJECT_0) {
                break;
            }
            if (InterlockedCompareExchange(&state->cancel_requested, 1, 1) == 1 ||
                !IsWindow(state->window)) {
                break;   /* the wizard is closing: treat the volume as lost */
            }
        }
    }

    EnterCriticalSection(&state->state_lock);
    accepted = state->volume_request.answered && state->volume_request.accepted;
    if (accepted) {
        (void)lstrcpynW(path, state->volume_request.path, (int)path_len);
    }
    state->volume_request.answered = FALSE;
    state->volume_request.accepted = FALSE;
    state->volume_pending = FALSE;
    LeaveCriticalSection(&state->state_lock);
    return accepted != FALSE;
}

/*
 * archive_volume_fn of both engine entry points: called when a volume of a
 * multi-volume archive is not in the folder of the first one.  The worker
 * thread marshals the dialog through WM_WIZARD_VOLUME; the inline branch keeps
 * the callback safe if it is ever called on the thread that owns the windows.
 */
static bool wizard_volume_required(wchar_t *path, size_t path_len,
                                   void *user_data)
{
    WizardState *state = (WizardState *)user_data;
    bool accepted;

    if (state == NULL || path == NULL || path_len == 0) {
        return false;
    }
    if (GetCurrentThreadId() == state->ui_thread) {
        accepted = wizard_volume_prompt(state, path, path_len) != FALSE;
    } else {
        accepted = wizard_volume_remote(state, path, path_len);
    }
    /*
     * The disk the volume was found on becomes the active media folder: the
     * next package is looked for there before any other drive is scanned.
     */
    if (accepted) {
        wizard_set_active_media_dir(state, path);
    }
    return accepted;
}

/* Full path of packages[index].archive; a relative name is resolved against the
 * folder of installer.ini, exactly like ReadmeFile. */
static void wizard_archive_path(const WizardState *state, size_t index,
                                wchar_t *path, size_t capacity)
{
    const wchar_t *archive = state->manifest->packages[index].archive;
    wchar_t dir[CFG_PATH_CAP];

    if (archive[0] == L'\\' || (archive[0] != L'\0' && archive[1] == L':')) {
        (void)swprintf(path, capacity, L"%ls", archive);
        return;
    }
    wizard_source_dir(state, dir, CFG_PATH_CAP);
    (void)swprintf(path, capacity, L"%ls%ls", dir, archive);
}

/*
 * Full path of the archive of one package, located exactly like a volume: the
 * active media folder (the disk that is being read right now), the folder of
 * setup.exe, every drive and - when `prompt` is set - the OK/Browse/Cancel
 * "next disk" dialog.  A found archive makes its folder the active media
 * folder, so the next package on the same disk is found without a dialog.
 * FALSE means the first volume of the package is not available at all.
 */
static BOOL wizard_locate_archive(WizardState *state, size_t index,
                                  wchar_t *path, size_t capacity, BOOL prompt)
{
    wchar_t dir[CFG_PATH_CAP];
    wchar_t found[CFG_PATH_CAP];
    const wchar_t *media_dir;
    const wchar_t *leaf;

    wizard_archive_path(state, index, path, capacity);
    if (wizard_is_file(path)) {
        wizard_set_active_media_dir(state, path);
        return TRUE;
    }
    wizard_dir_of(path, dir, CFG_PATH_CAP);
    leaf = wcsrchr(path, L'\\');
    leaf = (leaf != NULL) ? leaf + 1 : path;
    /*
     * The active media folder (the disk inserted for the previous package)
     * comes first, then the folder of setup.exe, then every drive.  The folder
     * from the manifest is the fallback when no disk has been used yet.
     */
    media_dir = (state->active_media_dir[0] != L'\0')
                    ? state->active_media_dir
                    : dir;
    if (leaf[0] != L'\0' &&
        wizard_find_on_drives(media_dir, leaf, found, CFG_PATH_CAP)) {
        (void)lstrcpynW(path, found, (int)capacity);
        wizard_set_active_media_dir(state, found);
        return TRUE;
    }
    if (!prompt) {
        return FALSE;
    }
    /* The dialog is marshalled to the UI thread when this runs on the worker. */
    if (!wizard_volume_required(path, capacity, state)) {
        return FALSE;
    }
    wizard_set_active_media_dir(state, path);
    return TRUE;
}

/* Destination of one package: <installation folder>\<SubDir>. */
static void wizard_dest_dir(const WizardState *state, size_t index,
                            wchar_t *path, size_t capacity)
{
    const wchar_t *subdir = state->manifest->packages[index].subdir;

    if (subdir[0] == L'\0') {
        (void)swprintf(path, capacity, L"%ls", state->install_dir);
    } else {
        (void)swprintf(path, capacity, L"%ls\\%ls", state->install_dir, subdir);
    }
}

/*
 * Physical size of a file on disk, 0 when it cannot be read.  This is the only
 * filesystem call used for a package without [Package.N] SizeMB: the archive is
 * never opened here, so neither UnRAR64.dll nor a missing multi-volume part can
 * block the Welcome / Destination / Components / Finish pages.
 */
static uint64_t wizard_file_size(const wchar_t *path)
{
    WIN32_FILE_ATTRIBUTE_DATA info;

    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info)) {
        return 0;
    }
    return ((uint64_t)info.nFileSizeHigh << 32) | (uint64_t)info.nFileSizeLow;
}

/*
 * Required disk space of one package, cached in the state.  [Package.N] SizeMB
 * wins; without it only the physical size of the archive file is used
 * (wizard_file_size()), never an unpacked size read from the archive.  That is
 * what makes the space labels instant even when SizeMB is absent.
 *
 * `archive_path` is the already located archive (wizard_locate_archive()); NULL
 * means "use the path from the manifest" - the cheap variant for the space
 * labels, which must not scan every drive on each keystroke.
 *
 * A size of 0 means "unknown" (the first volume was not available when the page
 * was drawn); nothing is cached then, so a located archive is measured later.
 */
static uint64_t wizard_package_size(WizardState *state, size_t index,
                                    const wchar_t *archive_path)
{
    const CfgPackage *package = &state->manifest->packages[index];
    wchar_t path[CFG_PATH_CAP];
    uint64_t size;

    if (state->package_bytes_known[index]) {
        return state->package_bytes[index];
    }
    if (package->size_mb > 0) {
        size = package->size_mb * 1024ull * 1024ull;
    } else {
        if (archive_path != NULL && archive_path[0] != L'\0') {
            (void)lstrcpynW(path, archive_path, CFG_PATH_CAP);
        } else {
            wizard_archive_path(state, index, path, CFG_PATH_CAP);
        }
        size = wizard_file_size(path);
        if (size == 0) {
            return 0;
        }
    }
    state->package_bytes[index] = size;
    state->package_bytes_known[index] = TRUE;
    return size;
}

/*
 * Sum of the required sizes of the selected packages.  Every term is instant:
 * SizeMB when it is set, otherwise the physical archive size (wizard_file_size).
 * The archives are not opened, so the labels never touch UnRAR64.dll.
 */
static uint64_t wizard_required_bytes(WizardState *state)
{
    uint64_t total = 0;
    size_t index;

    for (index = 0; index < state->manifest->package_count; ++index) {
        if (state->selected[index]) {
            total += wizard_package_size(state, index, NULL);
        }
    }
    state->required_bytes = total;
    return total;
}

/*
 * Total for the progress bar and the ARP EstimatedSize: the sum of
 * [Package.N] SizeMB of the selected packages.  A physical archive size is not
 * an unpacked size, so a package without SizeMB makes the whole total unknown
 * (0).  wizard_extract_progress() then uses the bytes_total the engine reports
 * for the package in flight.
 */
static uint64_t wizard_progress_total(const WizardState *state)
{
    uint64_t total = 0;
    size_t index;

    for (index = 0; index < state->manifest->package_count; ++index) {
        const CfgPackage *package = &state->manifest->packages[index];

        if (!state->selected[index]) {
            continue;
        }
        if (package->size_mb == 0) {
            return 0;
        }
        total += package->size_mb * 1024ull * 1024ull;
    }
    return total;
}

/* Free space of the drive that holds `path`. */
static uint64_t wizard_free_bytes(const wchar_t *path)
{
    wchar_t root[4] = L"C:\\";
    ULARGE_INTEGER free_bytes;
    ULARGE_INTEGER total_bytes;
    ULARGE_INTEGER total_free;

    if (path[0] != L'\0' && path[1] == L':') {
        root[0] = path[0];
    }
    free_bytes.QuadPart = 0;
    if (!GetDiskFreeSpaceExW(root, &free_bytes, &total_bytes, &total_free)) {
        free_bytes.QuadPart = 0;
    }
    return (uint64_t)free_bytes.QuadPart;
}

/* Bytes -> megabytes, rounded up (0xFFFFFFFF when they do not fit). */
static unsigned long wizard_megabytes(uint64_t bytes)
{
    uint64_t megabytes = (bytes + 1048575ull) / 1048576ull;

    if (megabytes > 0xFFFFFFFFull) {
        return 0xFFFFFFFFul;
    }
    return (unsigned long)megabytes;
}

static void wizard_update_space(WizardState *state)
{
    wchar_t text[320];
    wchar_t drive;
    uint64_t free_bytes;
    uint64_t required;
    double gigabytes;

    GetWindowTextW(state->dir_edit, state->install_dir, CFG_PATH_CAP);
    /* Only the letter: the format string already contains the colon. */
    drive = (state->install_dir[0] != L'\0') ? state->install_dir[0] : L'C';

    free_bytes = wizard_free_bytes(state->install_dir);
    required = wizard_required_bytes(state);
    gigabytes = (double)free_bytes / (1024.0 * 1024.0 * 1024.0);
    (void)swprintf(text, sizeof text / sizeof text[0],
                   i18n_text(I18N_DEST_SPACE), drive, gigabytes,
                   wizard_megabytes(required));
    SetWindowTextW(state->space, text);
}

/*
 * Space line under the component list: the sum of the checked packages, i.e.
 * what the current selection is going to write.  Called whenever a check box
 * changes and when the page is opened.
 */
static void wizard_update_components_space(WizardState *state)
{
    wchar_t text[320];
    uint64_t required;

    if (state->pages[state->page_index] != WP_COMPONENTS) {
        return;
    }
    required = wizard_required_bytes(state);
    (void)swprintf(text, sizeof text / sizeof text[0],
                   i18n_text(I18N_COMPONENTS_SPACE),
                   wizard_megabytes(required));
    SetWindowTextW(state->space, text);
}

/* ------------------------------------------------------------------ */
/*  Installation (archive_engine on a worker thread)                   */
/* ------------------------------------------------------------------ */

/* Everything one archive_extract_all() call needs to talk to the wizard. */
typedef struct WizardExtract {
    WizardState *state;
    size_t package;
    uint64_t base_bytes;        /* bytes of the packages before this one */
    wchar_t dest[CFG_PATH_CAP];
} WizardExtract;

/*
 * Publishes a progress snapshot and wakes the UI thread.  Only a changed
 * percent, a changed package or a changed file posts a message, so unpacking a
 * big archive does not flood the message queue.
 */
static void wizard_publish_progress(WizardExtract *extract, int percent,
                                    const wchar_t *rel)
{
    WizardState *state = extract->state;
    BOOL changed = FALSE;

    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }
    if (!state->lock_ready) {
        return;
    }
    EnterCriticalSection(&state->state_lock);
    if (percent != state->progress_info.percent ||
        extract->package != state->progress_info.package ||
        (rel != NULL && wcscmp(rel, state->progress_info.current) != 0)) {
        state->progress_info.percent = percent;
        state->progress_info.package = extract->package;
        state->progress_info.current[0] = L'\0';
        if (rel != NULL) {
            (void)lstrcpynW(state->progress_info.current, rel,
                            (int)(sizeof state->progress_info.current /
                                  sizeof state->progress_info.current[0]));
        }
        changed = TRUE;
    }
    LeaveCriticalSection(&state->state_lock);
    if (changed) {
        PostMessageW(state->window, WM_WIZARD_PROGRESS, 0, 0);
    }
}

/* Percent of the whole installation for `done` unpacked bytes. */
static int wizard_percent(const WizardState *state, uint64_t done)
{
    uint64_t total = state->total_bytes;

    if (total == 0 || done >= total) {
        return 100;
    }
    return (int)((done * 100ull) / total);
}

static bool wizard_extract_progress(uint64_t bytes_done, uint64_t bytes_total,
                                    const wchar_t *current_rel_path,
                                    void *user_data)
{
    WizardExtract *extract = (WizardExtract *)user_data;
    WizardState *state = extract->state;
    int percent;

    if (state->total_bytes == 0 && bytes_total > 0) {
        /*
         * The size of the whole installation is unknown ([Package.N] SizeMB is
         * absent and a volume was still missing while the pages were measured),
         * so the size the engine reports for the package in flight is used.
         */
        percent = (bytes_done >= bytes_total)
                      ? 100
                      : (int)((bytes_done * 100ull) / bytes_total);
    } else {
        percent = wizard_percent(state, extract->base_bytes + bytes_done);
    }
    wizard_publish_progress(extract, percent, current_rel_path);
    return InterlockedCompareExchange(&state->cancel_requested, 1, 1) != 1;
}

/* Remembers one absolute path so wizard_rollback() can delete it later. */
static BOOL wizard_remember(wchar_t ***list, size_t *count, size_t *capacity,
                            const wchar_t *path)
{
    wchar_t **grown;
    wchar_t *copy;
    size_t length;

    if (*count == *capacity) {
        size_t next = (*capacity == 0) ? 64 : *capacity * 2;

        grown = (wchar_t **)realloc(*list, next * sizeof *grown);
        if (grown == NULL) {
            return FALSE;
        }
        *list = grown;
        *capacity = next;
    }
    length = wcslen(path);
    copy = (wchar_t *)malloc((length + 1) * sizeof *copy);
    if (copy == NULL) {
        return FALSE;
    }
    (void)memcpy(copy, path, (length + 1) * sizeof *copy);
    (*list)[(*count)++] = copy;
    return TRUE;
}

/* Engine item callback: records every file and folder it creates. */
static void wizard_extract_item(const wchar_t *rel_path, bool is_dir,
                                void *user_data)
{
    WizardExtract *extract = (WizardExtract *)user_data;
    WizardState *state = extract->state;
    wchar_t full[CFG_PATH_CAP];

    if (rel_path == NULL || rel_path[0] == L'\0') {
        return;
    }
    if (swprintf(full, CFG_PATH_CAP, L"%ls\\%ls", extract->dest, rel_path) < 0) {
        return;
    }
    if (is_dir) {
        (void)wizard_remember(&state->created_dirs, &state->created_dir_count,
                              &state->created_dir_capacity, full);
    } else {
        (void)wizard_remember(&state->created_files,
                              &state->created_file_count,
                              &state->created_file_capacity, full);
    }
}

/*
 * Releases the recorded items and, when requested, deletes them: files first and
 * directories afterwards (newest first) so the deletion order is safe.
 */
static void wizard_forget_items(WizardState *state, BOOL delete_files,
                                BOOL delete_dirs)
{
    size_t i;

    for (i = state->created_file_count; i > 0; --i) {
        if (delete_files) {
            (void)DeleteFileW(state->created_files[i - 1]);
        }
        free(state->created_files[i - 1]);
    }
    state->created_file_count = 0;
    for (i = state->created_dir_count; i > 0; --i) {
        if (delete_dirs) {
            (void)RemoveDirectoryW(state->created_dirs[i - 1]);
        }
        free(state->created_dirs[i - 1]);
    }
    state->created_dir_count = 0;
}

/* Deletes `path` while it is empty and then its empty parents, never touching
 * `root` itself.  Both arguments are absolute paths. */
static void wizard_prune_dirs(const wchar_t *root, const wchar_t *path)
{
    wchar_t buffer[CFG_PATH_CAP];
    size_t root_length = wcslen(root);

    if (wcslen(path) >= CFG_PATH_CAP) {
        return;
    }
    (void)wcscpy(buffer, path);
    for (;;) {
        wchar_t *cut;

        if (wcslen(buffer) <= root_length + 1) {
            return;
        }
        if (!RemoveDirectoryW(buffer)) {
            return;
        }
        cut = wcsrchr(buffer, L'\\');
        if (cut == NULL) {
            return;
        }
        *cut = L'\0';
    }
}

/*
 * Undoes an interrupted installation: the files and directories this wizard
 * created plus the (still empty) folders the engine created for the packages.
 * Folders that already existed before the installation are never removed.
 */
static void wizard_rollback(WizardState *state)
{
    size_t index;

    wizard_forget_items(state, TRUE, TRUE);
    for (index = 0; index < state->manifest->package_count; ++index) {
        wchar_t dest[CFG_PATH_CAP];

        if (!state->selected[index] || state->dest_existed[index]) {
            continue;
        }
        wizard_dest_dir(state, index, dest, CFG_PATH_CAP);
        wizard_prune_dirs(state->install_dir, dest);
    }
    if (!state->install_dir_existed) {
        (void)RemoveDirectoryW(state->install_dir);
    }
}

/*
 * Worker thread: unpacks every selected package into <install dir>\<SubDir>.
 * The engine reports bytes, the current file and every created item, so the UI
 * can draw exact progress and undo everything when the user cancels.
 */
static DWORD WINAPI wizard_install_thread(LPVOID parameter)
{
    WizardState *state = (WizardState *)parameter;
    const CfgManifest *manifest = state->manifest;
    WizardExtract extract;
    uint64_t completed_bytes = 0;
    size_t index;

    ZeroMemory(&extract, sizeof extract);
    extract.state = state;

    /*
     * Cache the running setup.exe in %TEMP% before anything else happens.  The
     * worker is about to request the archives, and with a multi-disc set the
     * medium this process was started from is swapped out long before the last
     * package is unpacked.  A self copy taken now stays readable and is used by
     * wizard_finalize_install() for unins000.exe and for the elevated
     * --apply-reg pass, where GetModuleFileNameW() would name a removed disc.
     * Failure is not fatal: the final steps fall back to the running image.
     */
    if (!si_stage_self_exe(state->staged_exe, CFG_PATH_CAP, NULL, 0)) {
        state->staged_exe[0] = L'\0';
    }

    for (index = 0; index < manifest->package_count; ++index) {
        const CfgPackage *package = &manifest->packages[index];
        wchar_t archive[CFG_PATH_CAP];
        wchar_t error[CFG_TEXT_CAP];
        ArchiveResult result;
        uint64_t hint;

        if (!state->selected[index]) {
            continue;
        }
        extract.package = index;
        extract.base_bytes = completed_bytes;
        /*
         * Announce the package before its disk is requested: while the "next
         * disk" dialog is up, the status line already names the component that
         * needs the medium.
         */
        wizard_publish_progress(&extract,
                                (state->total_bytes == 0)
                                    ? 0
                                    : wizard_percent(state, completed_bytes),
                                NULL);
        wizard_archive_path(state, index, archive, CFG_PATH_CAP);
        /*
         * Packages are located and unpacked strictly in index order: the disk
         * with the archive of this package is requested only when its turn has
         * come, so [Package.1] is never demanded while [Package.0] is still
         * being unpacked.  The active media folder, the setup.exe folder and
         * every drive are tried first; only then the OK/Browse/Cancel dialog.
         */
        if (!wizard_locate_archive(state, index, archive, CFG_PATH_CAP, TRUE)) {
            wchar_t missing[CFG_TEXT_CAP + CFG_PATH_CAP];

            (void)swprintf(missing, sizeof missing / sizeof missing[0],
                           i18n_text(I18N_ARCHIVE_NOT_FOUND), archive);
            EnterCriticalSection(&state->state_lock);
            (void)lstrcpynW(state->error_text, missing, CFG_TEXT_CAP);
            state->error_package = (int)index;
            LeaveCriticalSection(&state->state_lock);
            PostMessageW(state->window, WM_WIZARD_DONE,
                         WIZARD_OUTCOME_FAILED, 0);
            return 0;
        }
        wizard_dest_dir(state, index, extract.dest, CFG_PATH_CAP);
        error[0] = L'\0';
        /*
         * The engine creates <installation folder>\<SubDir> itself and only
         * reports the items inside the archive, so the folder is added to the
         * list here: the uninstaller has to remove it as well.  A folder that
         * existed before the installation is kept, and the installation folder
         * itself is handled by the uninstaller separately.
         */
        if (!state->dest_existed[index] &&
            lstrcmpiW(extract.dest, state->install_dir) != 0) {
            (void)wizard_remember(&state->created_dirs,
                                  &state->created_dir_count,
                                  &state->created_dir_capacity, extract.dest);
        }

        wizard_publish_progress(&extract,
                                (state->total_bytes == 0)
                                    ? 0
                                    : wizard_percent(state, completed_bytes),
                                NULL);
        if (InterlockedCompareExchange(&state->cancel_requested, 1, 1) == 1) {
            PostMessageW(state->window, WM_WIZARD_DONE,
                         WIZARD_OUTCOME_CANCELLED, 0);
            return 0;
        }
        /*
         * Only [Package.N] SizeMB describes unpacked bytes; the physical archive
         * size shown on the pages must never be used as a progress total.  A hint
         * of 0 lets the engine report bytes_total for this package itself.
         */
        hint = package->size_mb * 1024ull * 1024ull;
        result = archive_extract_all(archive, NULL, extract.dest,
                                     hint,
                                     wizard_extract_progress,
                                     wizard_extract_item, &extract,
                                     wizard_volume_required, state, error,
                                     CFG_TEXT_CAP);
        if (result == ARCHIVE_ERR_CANCELLED ||
            InterlockedCompareExchange(&state->cancel_requested, 1, 1) == 1) {
            PostMessageW(state->window, WM_WIZARD_DONE,
                         WIZARD_OUTCOME_CANCELLED, 0);
            return 0;
        }
        if (result != ARCHIVE_OK) {
            EnterCriticalSection(&state->state_lock);
            (void)lstrcpynW(state->error_text, error, CFG_TEXT_CAP);
            state->error_package = (int)index;
            LeaveCriticalSection(&state->state_lock);
            PostMessageW(state->window, WM_WIZARD_DONE,
                         WIZARD_OUTCOME_FAILED, 0);
            return 0;
        }
        completed_bytes += hint;
        wizard_publish_progress(&extract,
                                wizard_percent(state, completed_bytes), NULL);
    }
    wizard_publish_progress(&extract, 100, NULL);
    PostMessageW(state->window, WM_WIZARD_DONE, WIZARD_OUTCOME_OK, 0);
    return 0;
}

static void wizard_start_install(WizardState *state)
{
    size_t index;

    (void)InterlockedExchange(&state->cancel_requested, 0);
    state->finished_ok = FALSE;
    state->current_package = -1;
    state->error_package = -1;
    /*
     * Progress/EstimatedSize total: only [Package.N] SizeMB describes unpacked
     * bytes, so a physical archive size is never used here (0 = per package).
     */
    state->total_bytes = wizard_progress_total(state);
    state->install_dir_existed =
        (GetFileAttributesW(state->install_dir) != INVALID_FILE_ATTRIBUTES);
    wizard_forget_items(state, FALSE, FALSE);
    if (state->lock_ready) {
        EnterCriticalSection(&state->state_lock);
        state->progress_info.percent = 0;
        /* Invalid index: the first real publish (package 0) updates the status. */
        state->progress_info.package = ~(size_t)0;
        state->progress_info.current[0] = L'\0';
        state->error_text[0] = L'\0';
        LeaveCriticalSection(&state->state_lock);
    }
    for (index = 0; index < state->manifest->package_count; ++index) {
        wchar_t dest[CFG_PATH_CAP];

        state->dest_existed[index] = FALSE;
        if (!state->selected[index]) {
            continue;
        }
        wizard_dest_dir(state, index, dest, CFG_PATH_CAP);
        state->dest_existed[index] =
            (GetFileAttributesW(dest) != INVALID_FILE_ATTRIBUTES);
    }
    SendMessageW(state->progress, PBM_SETPOS, 0, 0);
    SetWindowTextW(state->percent, L"0 %");
    SetWindowTextW(state->status, i18n_text(I18N_INSTALL_PREPARING));
    SetWindowTextW(state->current, L"");
    if (state->worker != NULL) {
        CloseHandle(state->worker);
        state->worker = NULL;
    }
    state->worker = CreateThread(NULL, 0, wizard_install_thread, state, 0,
                                 NULL);
    if (state->worker == NULL) {
        PostMessageW(state->window, WM_WIZARD_DONE, WIZARD_OUTCOME_FAILED, 0);
    }
}
/* ------------------------------------------------------------------ */
/*  Page switching                                                     */
/* ------------------------------------------------------------------ */

/*
 * Navigation buttons live in the footer, right to left:
 *
 *     [ < Назад ]  [ Далее > ]  [ Отмена ]
 *
 * All three are created with WS_VISIBLE (see wizard_create_controls()); this
 * helper only decides what they say and whether they can be used.  Next is
 * shown unconditionally: it used to be created without WS_VISIBLE and was
 * never passed to ShowWindow(), so the footer ended up with "Отмена" alone.
 */
static void wizard_set_buttons(WizardState *state, const wchar_t *next_label,
                               BOOL next_enabled, BOOL back_visible,
                               BOOL back_enabled, BOOL cancel_visible)
{
    wizard_show(state->next, TRUE);
    SetWindowTextW(state->next, next_label);
    EnableWindow(state->next, next_enabled);
    wizard_show(state->back, back_visible);
    EnableWindow(state->back, back_enabled);
    wizard_show(state->cancel, cancel_visible);
    EnableWindow(state->cancel, cancel_visible);
}

static void wizard_apply_page(WizardState *state)
{
    WizardPage page = state->pages[state->page_index];
    const CfgGeneral *general = &state->manifest->general;
    wchar_t text[1024];

    wizard_show(state->heading, TRUE);
    wizard_show(state->body_text, TRUE);
    wizard_show(state->readme, FALSE);
    wizard_show(state->dir_edit, FALSE);
    wizard_show(state->browse, FALSE);
    wizard_show(state->space, FALSE);
    wizard_show(state->packages, FALSE);
    wizard_show(state->progress, FALSE);
    wizard_show(state->percent, FALSE);
    wizard_show(state->status, FALSE);
    wizard_show(state->current, FALSE);
    wizard_show(state->run_app, FALSE);

    switch (page) {
    case WP_WELCOME:
        SetWindowTextW(state->heading, i18n_text(I18N_WELCOME_HEADING));
        (void)swprintf(text, sizeof text / sizeof text[0],
                       i18n_text(I18N_WELCOME_BODY), general->app_name,
                       general->app_version);
        SetWindowTextW(state->body_text, text);
        /* First page: Back is visible but cannot go anywhere. */
        wizard_set_buttons(state, i18n_text(I18N_BUTTON_NEXT), TRUE, TRUE,
                           FALSE, TRUE);
        break;

    case WP_README:
        SetWindowTextW(state->heading, i18n_text(I18N_README_HEADING));
        wizard_show(state->body_text, FALSE);
        wizard_show(state->readme, TRUE);
        wizard_load_readme(state);
        wizard_set_buttons(state, wizard_next_label(state), TRUE, TRUE, TRUE,
                           TRUE);
        break;

    case WP_DESTINATION:
        SetWindowTextW(state->heading, i18n_text(I18N_DEST_HEADING));
        SetWindowTextW(state->body_text, i18n_text(I18N_DEST_BODY));
        wizard_show(state->dir_edit, TRUE);
        wizard_show(state->browse, TRUE);
        wizard_show(state->space, TRUE);
        SetWindowTextW(state->dir_edit, state->install_dir);
        wizard_update_space(state);
        wizard_set_buttons(state, wizard_next_label(state), TRUE, TRUE, TRUE,
                           TRUE);
        break;

    case WP_COMPONENTS:
        SetWindowTextW(state->heading, i18n_text(I18N_COMPONENTS_HEADING));
        SetWindowTextW(state->body_text, i18n_text(I18N_COMPONENTS_BODY));
        wizard_show(state->packages, TRUE);
        wizard_show(state->space, TRUE);
        wizard_fill_packages(state);
        wizard_sync_selection(state);
        wizard_update_components_space(state);
        wizard_set_buttons(state, wizard_next_label(state), TRUE, TRUE, TRUE,
                           TRUE);
        break;

    case WP_INSTALLING:
        SetWindowTextW(state->heading, i18n_text(I18N_INSTALL_HEADING));
        (void)swprintf(text, sizeof text / sizeof text[0],
                       i18n_text(I18N_INSTALL_BODY), general->app_name);
        SetWindowTextW(state->body_text, text);
        wizard_show(state->progress, TRUE);
        wizard_show(state->percent, TRUE);
        wizard_show(state->status, TRUE);
        wizard_show(state->current, TRUE);
        /* Nothing to advance to while the worker runs, but Cancel stays. */
        wizard_set_buttons(state, i18n_text(I18N_BUTTON_NEXT), FALSE, FALSE,
                           FALSE, TRUE);
        wizard_start_install(state);
        break;

    case WP_FINISH: {
        const wchar_t *finish_exe = (general->finish_launch_exe[0] != L'\0')
                                        ? general->finish_launch_exe
                                        : general->main_executable;

        SetWindowTextW(state->heading, i18n_text(I18N_FINISH_HEADING));
        (void)swprintf(text, sizeof text / sizeof text[0],
                       i18n_text(I18N_FINISH_BODY), general->app_name);
        SetWindowTextW(state->body_text, text);
        /* Optional launch: FinishLaunchName, else "Launch <AppName>". */
        if (general->finish_launch_name[0] != L'\0') {
            SetWindowTextW(state->run_app, general->finish_launch_name);
        }
        SendMessageW(state->run_app, BM_SETCHECK,
                     general->finish_launch_checked ? BST_CHECKED
                                                   : BST_UNCHECKED,
                     0);
        wizard_show(state->run_app,
                    state->finished_ok && finish_exe[0] != L'\0');
        /* Finish is the only action left: no Back, no Cancel. */
        wizard_set_buttons(state, i18n_text(I18N_BUTTON_FINISH), TRUE, FALSE,
                           FALSE, FALSE);
        break;
    }

    case WP_COUNT:
    default:
        break;
    }
    wizard_layout(state);
}
static void wizard_goto_page(WizardState *state, int index)
{
    if (index < 0 || index >= state->page_count) {
        return;
    }
    state->page_index = index;
    wizard_apply_page(state);
    if (state->next != NULL && IsWindowVisible(state->next) &&
        IsWindowEnabled(state->next)) {
        SetFocus(state->next);
    }
}

static void wizard_browse(WizardState *state)
{
    wchar_t folder[CFG_PATH_CAP];
    HRESULT hr;

    hr = wizard_pick_folder(state, i18n_text(I18N_DEST_DIALOG_TITLE), folder,
                            CFG_PATH_CAP);
    if (FAILED(hr)) {
        MessageBoxW(state->window, i18n_text(I18N_DEST_DIALOG_ERROR),
                    i18n_text(I18N_CAPTION), MB_ICONERROR | MB_OK);
        return;
    }
    if (hr != S_OK) {
        return;   /* cancelled */
    }
    (void)lstrcpynW(state->install_dir, folder, CFG_PATH_CAP);
    SetWindowTextW(state->dir_edit, state->install_dir);
    wizard_update_space(state);
}

/*
 * One step forward: validates the current page and opens the next one.  The
 * installing page starts the worker thread itself, so pressing "Install" never
 * waits for the archives of the whole selection.  wizard_advance() below wraps
 * this function with the re-entrancy guard.
 */
static void wizard_advance_once(WizardState *state)
{
    WizardPage page = state->pages[state->page_index];

    /*
     * The installing page is driven by the worker thread: only WM_WIZARD_DONE
     * moves on.  A stray WM_COMMAND / IDC_NEXT while the archives are being
     * unpacked must not jump to the finish page - that would skip
     * wizard_finalize_install() (unins000.exe, uninstall.dat and the
     * "Programs and Features" entry) and still report a successful install.
     */
    if (page == WP_INSTALLING) {
        return;
    }

    switch (page) {
    case WP_DESTINATION: {
        wchar_t dir[CFG_PATH_CAP];

        GetWindowTextW(state->dir_edit, dir, CFG_PATH_CAP);
        if (dir[0] == L'\0') {
            MessageBoxW(state->window, i18n_text(I18N_DEST_EMPTY_WARNING),
                        i18n_text(I18N_CAPTION), MB_ICONWARNING | MB_OK);
            SetFocus(state->dir_edit);
            return;
        }
        lstrcpynW(state->install_dir, dir, CFG_PATH_CAP);
        break;
    }

    case WP_COMPONENTS:
        wizard_sync_selection(state);
        if (state->selected_count == 0) {
            MessageBoxW(state->window,
                        i18n_text(I18N_COMPONENTS_EMPTY_WARNING),
                        i18n_text(I18N_CAPTION), MB_ICONWARNING | MB_OK);
            return;
        }
        break;

    case WP_FINISH:
        wizard_launch_finish_app(state);
        state->exit_code = 0;
        DestroyWindow(state->window);
        return;

    default:
        break;
    }

    /*
     * Nothing is checked here: the installing page immediately starts the
     * worker thread, which locates and unpacks every selected package in index
     * order.  A later package is therefore never requested before the earlier
     * ones are unpacked - each disk is asked for exactly when its package is
     * due.
     */
    wizard_goto_page(state, state->page_index + 1);
}

/*
 * "Next"/"Install" and the Enter key end up here.  The warning boxes open modal
 * windows with their own message loops, so a posted WM_COMMAND (automation, a
 * keyboard repeat) can arrive while this call is still on the stack; without the
 * flag the inner call advances the page and the outer one advances again - from
 * the installing page straight to the finish page, skipping
 * wizard_finalize_install().
 *
 * The state object outlives the window (it is freed after the message loop), so
 * clearing the flag is safe even when the Finish page just destroyed the window.
 */
static void wizard_advance(WizardState *state)
{
    if (state->advancing) {
        return;
    }
    state->advancing = TRUE;
    wizard_advance_once(state);
    state->advancing = FALSE;
}

static void wizard_back(WizardState *state)
{
    if (state->page_index > 0) {
        wizard_goto_page(state, state->page_index - 1);
    }
}

static void wizard_request_cancel(WizardState *state)
{
    if (state->pages[state->page_index] == WP_INSTALLING) {
        if (MessageBoxW(state->window, i18n_text(I18N_CONFIRM_ABORT_INSTALL),
                        i18n_text(I18N_CAPTION),
                        MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
            return;
        }
        (void)InterlockedExchange(&state->cancel_requested, 1);
        if (!IsWindow(state->window)) {
            return;
        }
        EnableWindow(state->cancel, FALSE);
        SetWindowTextW(state->status, i18n_text(I18N_INSTALL_CANCELLING));
        return;
    }
    if (MessageBoxW(state->window, i18n_text(I18N_CONFIRM_EXIT),
                    i18n_text(I18N_CAPTION),
                    MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
        return;
    }
    state->exit_code = 1;
    DestroyWindow(state->window);
}
/* ------------------------------------------------------------------ */
/*  Control creation                                                   */
/* ------------------------------------------------------------------ */

static HWND wizard_create_control(WizardState *state, const wchar_t *klass,
                                  const wchar_t *text, DWORD style,
                                  DWORD ex_style, int id)
{
    return CreateWindowExW(ex_style, klass, text, WS_CHILD | style, 0, 0, 0, 0,
                           state->window, (HMENU)(INT_PTR)id, state->instance,
                           NULL);
}

static void wizard_create_controls(WizardState *state)
{
    const CfgGeneral *general = &state->manifest->general;
    wchar_t label[CFG_NAME_CAP + 64];

    state->heading = wizard_create_control(state, L"STATIC", L"",
                                           SS_LEFT | SS_NOPREFIX, 0, 0);
    state->body_text = wizard_create_control(state, L"STATIC", L"",
                                             SS_LEFT | SS_NOPREFIX, 0, 0);
    state->readme = wizard_create_control(
        state, L"EDIT", L"",
        WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_TABSTOP,
        0, IDC_README);
    state->dir_edit = wizard_create_control(
        state, L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP,
        WS_EX_CLIENTEDGE, IDC_DIR_EDIT);
    state->browse = wizard_create_control(
        state, L"BUTTON", i18n_text(I18N_BUTTON_BROWSE),
        WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_BROWSE);
    state->space = wizard_create_control(state, L"STATIC", L"",
                                         SS_LEFT | SS_NOPREFIX, 0, 0);
    state->packages = wizard_create_control(
        state, WC_LISTVIEWW, L"",
        WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS | LVS_SINGLESEL,
        WS_EX_CLIENTEDGE, IDC_PACKAGES);
    state->progress = wizard_create_control(state, PROGRESS_CLASSW, L"",
                                            PBS_SMOOTH, 0, IDC_PROGRESS);
    state->percent = wizard_create_control(state, L"STATIC", L"0 %",
                                           SS_RIGHT | SS_NOPREFIX, 0,
                                           IDC_PERCENT);
    /* Package/archive line and file in flight: one line each, cut in the middle
     * of a long path instead of wrapping (both use the progress bar width). */
    state->status = wizard_create_control(
        state, L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_PATHELLIPSIS, 0,
        IDC_STATUS);
    state->current = wizard_create_control(
        state, L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_PATHELLIPSIS, 0,
        IDC_CURRENT);
    (void)swprintf(label, sizeof label / sizeof label[0],
                   i18n_text(I18N_RUN_APP), general->app_name);
    state->run_app = wizard_create_control(state, L"BUTTON", label,
                                           WS_TABSTOP | BS_AUTOCHECKBOX, 0,
                                           IDC_RUN_APP);
    /*
     * Footer buttons, laid out right to left by wizard_layout():
     *     [ < Назад ]  [ Далее > ]  [ Отмена ]
     * WS_VISIBLE is essential here: a child created without it stays hidden
     * until ShowWindow() is called, which is exactly why "Далее" and
     * "< Назад" were missing on the first run.  Next carries
     * BS_DEFPUSHBUTTON so that Enter activates it.
     */
    state->back = wizard_create_control(
        state, L"BUTTON", i18n_text(I18N_BUTTON_BACK),
        WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_BACK);
    state->next = wizard_create_control(
        state, L"BUTTON", i18n_text(I18N_BUTTON_NEXT),
        WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, IDC_NEXT);
    state->cancel = wizard_create_control(
        state, L"BUTTON", i18n_text(I18N_BUTTON_CANCEL),
        WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, IDC_CANCEL);

    ListView_SetExtendedListViewStyle(state->packages,
                                      LVS_EX_FULLROWSELECT | LVS_EX_CHECKBOXES |
                                          LVS_EX_DOUBLEBUFFER);
    SendMessageW(state->progress, PBM_SETRANGE32, 0, 100);

    wizard_create_fonts(state);
}

static void wizard_build_pages(WizardState *state)
{
    const CfgWizard *wizard = &state->manifest->wizard;

    state->page_count = 0;
    if (wizard->show_welcome) {
        state->pages[state->page_count++] = WP_WELCOME;
    }
    if (wizard->show_readme) {
        state->pages[state->page_count++] = WP_README;
    }
    state->pages[state->page_count++] = WP_DESTINATION;
    if (wizard->show_components && state->manifest->package_count > 0) {
        state->pages[state->page_count++] = WP_COMPONENTS;
    }
    state->pages[state->page_count++] = WP_INSTALLING;
    if (wizard->show_finish) {
        state->pages[state->page_count++] = WP_FINISH;
    }
}
/* ------------------------------------------------------------------ */
/*  Worker notifications                                               */
/* ------------------------------------------------------------------ */

/*
 * wparam/lparam carry nothing: the worker publishes a snapshot under
 * state_lock, so this handler always sees a consistent set of values.
 */
static void wizard_on_progress(WizardState *state)
{
    WizardProgressInfo info;
    wchar_t text[CFG_NAME_CAP + CFG_PATH_CAP + 64];
    wchar_t line[WIZARD_REL_LEN + 64];

    if (state->pages[state->page_index] != WP_INSTALLING ||
        !state->lock_ready) {
        return;
    }
    EnterCriticalSection(&state->state_lock);
    info = state->progress_info;
    LeaveCriticalSection(&state->state_lock);

    SendMessageW(state->progress, PBM_SETPOS, (WPARAM)info.percent, 0);
    (void)swprintf(text, sizeof text / sizeof text[0], L"%d %%", info.percent);
    SetWindowTextW(state->percent, text);

    if (info.package < state->manifest->package_count &&
        (int)info.package != state->current_package) {
        const CfgPackage *package = &state->manifest->packages[info.package];

        state->current_package = (int)info.package;
        (void)swprintf(text, sizeof text / sizeof text[0],
                       i18n_text(I18N_INSTALL_PACKAGE), package->name);
        SetWindowTextW(state->status, text);
    }

    /*
     * The file in flight has its own static control, so a long path is cut with
     * SS_PATHELLIPSIS instead of re-wrapping the paragraph above it.
     */
    if (info.current[0] != L'\0') {
        (void)swprintf(line, sizeof line / sizeof line[0],
                       i18n_text(I18N_INSTALL_CURRENT_FILE), info.current);
        SetWindowTextW(state->current, line);
    } else {
        SetWindowTextW(state->current, L"");
    }
}

/*
 * WM_WIZARD_VOLUME: the worker thread is blocked in wizard_volume_remote() until
 * this returns, so the dialog always runs on the thread that owns the windows.
 */
static void wizard_on_volume(WizardState *state)
{
    wchar_t path[CFG_PATH_CAP];
    size_t capacity = 0;
    BOOL accepted = FALSE;

    if (!state->lock_ready) {
        return;
    }
    EnterCriticalSection(&state->state_lock);
    if (!state->volume_pending) {
        LeaveCriticalSection(&state->state_lock);
        return;   /* the worker gave up while the message was queued */
    }
    (void)lstrcpynW(path, state->volume_request.path, CFG_PATH_CAP);
    capacity = state->volume_request.capacity;
    LeaveCriticalSection(&state->state_lock);

    accepted = wizard_volume_prompt(state, path, capacity);

    EnterCriticalSection(&state->state_lock);
    if (state->volume_pending) {
        (void)lstrcpynW(state->volume_request.path, path, CFG_PATH_CAP);
        state->volume_request.accepted = accepted;
        state->volume_request.answered = TRUE;
    }
    LeaveCriticalSection(&state->state_lock);
    if (state->volume_answer != NULL) {
        SetEvent(state->volume_answer);
    }
}

/* ------------------------------------------------------------------ */
/*  Post-installation steps (shell_integration/)                       */
/* ------------------------------------------------------------------ */

/* Keeps the first diagnostic: a later step must not hide the real cause. */
static void wizard_note(wchar_t *first, size_t capacity, const wchar_t *message)
{
    if (first == NULL || capacity == 0 || message == NULL ||
        message[0] == L'\0' || first[0] != L'\0') {
        return;
    }
    (void)lstrcpynW(first, message, (int)capacity);
}

/*
 * Path of a payload file named in installer.ini (ReadmeFile, RegFile, ...):
 * a relative name is resolved against the folder of installer.ini, exactly
 * like wizard_archive_path() resolves the archives.
 */
static void wizard_source_file(const WizardState *state, const wchar_t *relative,
                               wchar_t *path, size_t capacity)
{
    wchar_t dir[CFG_PATH_CAP];

    if (relative[0] == L'\\' ||
        (relative[0] != L'\0' && relative[1] == L':')) {
        (void)swprintf(path, capacity, L"%ls", relative);
        return;
    }
    wizard_source_dir(state, dir, CFG_PATH_CAP);
    (void)swprintf(path, capacity, L"%ls%ls", dir, relative);
}

/* Whole file into a fresh buffer; NULL when it cannot be read. */
static unsigned char *wizard_read_bytes(const wchar_t *path, size_t *size)
{
    HANDLE file;
    LARGE_INTEGER length;
    unsigned char *data;
    DWORD done = 0;

    *size = 0;
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    if (!GetFileSizeEx(file, &length) || length.QuadPart <= 0 ||
        length.QuadPart > 16 * 1024 * 1024) {
        CloseHandle(file);
        return NULL;
    }
    data = (unsigned char *)malloc((size_t)length.QuadPart);
    if (data == NULL ||
        !ReadFile(file, data, (DWORD)length.QuadPart, &done, NULL) ||
        done != (DWORD)length.QuadPart) {
        free(data);
        CloseHandle(file);
        return NULL;
    }
    CloseHandle(file);
    *size = (size_t)done;
    return data;
}

/*
 * Applies one .reg payload: [Package.N] RegFile or the shared [General] RegFile.
 * A file that also writes HKLM/HKU/HKCC is repeated elevated; a copy of the raw
 * bytes goes into uninstall.dat so si_registry_cleanup() can undo it.  `first`
 * keeps the first diagnostic - a later payload must not hide the real cause.
 */
static void wizard_apply_reg_file(WizardState *state, InstallManifest *record,
                                  const wchar_t *exe, const wchar_t *relative,
                                  wchar_t *first)
{
    wchar_t path[CFG_PATH_CAP];
    wchar_t message[CFG_TEXT_CAP];
    SiRegOutcome outcome;
    unsigned char *data;
    size_t size = 0;

    if (relative == NULL || relative[0] == L'\0') {
        return;
    }
    wizard_source_file(state, relative, path, CFG_PATH_CAP);
    message[0] = L'\0';
    outcome = si_registry_apply_file(path, state->install_dir, FALSE, message,
                                     CFG_TEXT_CAP);
    if (outcome == SI_REG_FAILED) {
        wizard_note(first, CFG_TEXT_CAP, message);
        return;
    }
    if (outcome == SI_REG_NEEDS_ADMIN) {
        /* The file also writes HKLM/HKU/HKCC: repeat it elevated. */
        SiRegOutcome elevated;

        record->needs_admin = TRUE;
        message[0] = L'\0';
        elevated = si_registry_apply_file_elevated(exe, path,
                                                   state->install_dir, message,
                                                   CFG_TEXT_CAP);
        if (elevated == SI_REG_FAILED) {
            wizard_note(first, CFG_TEXT_CAP, message);
        }
    }
    /* uninstall.dat keeps a copy so si_registry_cleanup() can undo it. */
    data = wizard_read_bytes(path, &size);
    if (data != NULL) {
        wchar_t name[CFG_NAME_CAP];

        si_path_file_name(relative, name, CFG_NAME_CAP);
        (void)manifest_add_reg_file(record, name, data, size);
        free(data);
    }
}

/*
 * Program image used by the final steps: the cached copy when the worker
 * managed to create one, otherwise the running executable.  Keeping the
 * decision in one place also documents why the cached copy exists (see the
 * comment at the start of wizard_install_thread()).
 */
static const wchar_t *wizard_source_exe(const WizardState *state,
                                        wchar_t *fallback)
{
    if (state->staged_exe[0] != L'\0') {
        return state->staged_exe;
    }
    (void)GetModuleFileNameW(NULL, fallback, CFG_PATH_CAP);
    return fallback;
}

/*
 * Everything the installation still has to do once the last archive has been
 * unpacked: unins000.exe, the .reg payloads ([Package.N] RegFile for every
 * selected package plus the shared [General] RegFile, with an elevated second
 * pass for HKLM/HKU/HKCC), the shortcuts, uninstall.dat, the "Programs and
 * Features" entry and the unconditional RunAfter launch.
 *
 * The application files are already on the disk, so a failure here does not
 * roll the installation back: the first problem is collected and reported once
 * while the Finish page still opens.
 */
static void wizard_finalize_install(WizardState *state)
{
    const CfgManifest *config = state->manifest;
    const CfgGeneral *general = &config->general;
    InstallManifest record;
    SiUninstallEntry entry;
    wchar_t exe_fallback[CFG_PATH_CAP];
    const wchar_t *exe;
    wchar_t uninstaller[CFG_PATH_CAP];
    wchar_t manifest_path[CFG_PATH_CAP];
    wchar_t message[CFG_TEXT_CAP];
    wchar_t first[CFG_TEXT_CAP];
    size_t index;

    first[0] = L'\0';
    manifest_init(&record);
    lstrcpynW(record.app_name, general->app_name, CFG_NAME_CAP);
    lstrcpynW(record.app_version, general->app_version, CFG_NAME_CAP);
    lstrcpynW(record.publisher, general->publisher, CFG_TEXT_CAP);
    lstrcpynW(record.install_dir, state->install_dir, CFG_PATH_CAP);
    record.language = (CfgLanguage)i18n_current();

    /* The uninstaller works from these lists, so they are filled first. */
    for (index = 0; index < state->created_dir_count; ++index) {
        (void)manifest_add_dir(&record, state->created_dirs[index]);
    }
    for (index = 0; index < state->created_file_count; ++index) {
        (void)manifest_add_file(&record, state->created_files[index]);
    }

    exe = wizard_source_exe(state, exe_fallback);
    uninstaller[0] = L'\0';
    message[0] = L'\0';
    if (!si_install_uninstaller(exe, state->install_dir, uninstaller,
                                CFG_PATH_CAP, message, CFG_TEXT_CAP)) {
        wizard_note(first, CFG_TEXT_CAP, message);
    }

    for (index = 0; index < config->package_count; ++index) {
        const CfgPackage *package = &config->packages[index];

        if (!state->selected[index]) {
            continue;
        }
        wizard_apply_reg_file(state, &record, exe, package->reg_file, first);
    }

    /*
     * [General] RegFile is shared by all packages: applied once, regardless of
     * what the user selected, and stored in uninstall.dat like the rest.
     */
    wizard_apply_reg_file(state, &record, exe, general->reg_file, first);

    message[0] = L'\0';
    if (!si_create_shortcuts(config, state->install_dir, &record, message,
                             CFG_TEXT_CAP)) {
        wizard_note(first, CFG_TEXT_CAP, message);
    }

    message[0] = L'\0';
    if (!si_path_join(manifest_path, CFG_PATH_CAP, state->install_dir,
                      MANIFEST_FILE_NAME)) {
        wizard_note(first, CFG_TEXT_CAP,
                    L"Слишком длинный путь к uninstall.dat.");
        manifest_path[0] = L'\0';
    } else if (!manifest_write(&record, manifest_path, message, CFG_TEXT_CAP)) {
        wizard_note(first, CFG_TEXT_CAP, message);
        manifest_path[0] = L'\0';
    }

    if (uninstaller[0] != L'\0' && manifest_path[0] != L'\0') {
        ZeroMemory(&entry, sizeof entry);
        entry.app_name = record.app_name;
        entry.app_version = record.app_version;
        entry.publisher = record.publisher;
        entry.install_dir = record.install_dir;
        entry.uninstaller = uninstaller;
        entry.manifest_path = manifest_path;
        entry.estimated_bytes = state->total_bytes;
        entry.needs_admin = record.needs_admin;
        message[0] = L'\0';
        if (!si_uninstall_entry_write(&entry, message, CFG_TEXT_CAP)) {
            wizard_note(first, CFG_TEXT_CAP, message);
        }
    }

    /*
     * unins000.exe has been copied and the elevated .reg pass is over, so the
     * cached setup.exe is not needed any more.  Removing it here keeps %TEMP%
     * clean even when RunAfter waits for a long installer; wizard_on_done()
     * and wizard_run() call si_stage_discard() on the other paths, which is a
     * no-op once the path is empty.
     */
    si_stage_discard(state->staged_exe);
    state->staged_exe[0] = L'\0';

    /* Variant A: an unconditional launch once the files are in place. */
    if (general->run_after[0] != L'\0') {
        wchar_t target[CFG_PATH_CAP];
        wchar_t work_dir[CFG_PATH_CAP];

        (void)si_path_from_install_dir(target, CFG_PATH_CAP, state->install_dir,
                                       general->run_after);
        si_path_work_dir(work_dir, CFG_PATH_CAP, state->install_dir,
                         general->run_after, general->run_after_dir);
        message[0] = L'\0';
        if (!si_launch(target, general->run_after_args, work_dir,
                       general->run_after_wait, NULL, message, CFG_TEXT_CAP)) {
            wizard_note(first, CFG_TEXT_CAP, message);
        }
    }

    if (first[0] != L'\0') {
        wchar_t text[CFG_TEXT_CAP + 128];

        (void)swprintf(text, sizeof text / sizeof text[0],
                       i18n_text(I18N_INSTALL_WARNINGS), first);
        MessageBoxW(state->window, text, i18n_text(I18N_CAPTION),
                    MB_ICONWARNING | MB_OK);
    }
    manifest_free(&record);
}

/*
 * Variant B: the checkbox on the Finish page.  FinishLaunchExe wins over
 * MainExecutable, FinishLaunchChecked is the initial state.
 */
static void wizard_launch_finish_app(WizardState *state)
{
    const CfgGeneral *general = &state->manifest->general;
    const wchar_t *exe = (general->finish_launch_exe[0] != L'\0')
                             ? general->finish_launch_exe
                             : general->main_executable;
    wchar_t target[CFG_PATH_CAP];
    wchar_t work_dir[CFG_PATH_CAP];
    wchar_t message[CFG_TEXT_CAP];

    if (exe[0] == L'\0' || !IsWindowVisible(state->run_app) ||
        SendMessageW(state->run_app, BM_GETCHECK, 0, 0) != BST_CHECKED) {
        return;
    }
    (void)si_path_from_install_dir(target, CFG_PATH_CAP, state->install_dir,
                                   exe);
    si_path_work_dir(work_dir, CFG_PATH_CAP, state->install_dir, exe,
                     general->finish_launch_dir);
    message[0] = L'\0';
    if (!si_launch(target, general->finish_launch_args, work_dir, FALSE, NULL,
                   message, CFG_TEXT_CAP)) {
        MessageBoxW(state->window, message, i18n_text(I18N_CAPTION),
                    MB_ICONWARNING | MB_OK);
    }
}

/*
 * Final notification of the worker thread.  wparam is one of the
 * WIZARD_OUTCOME_* values; on failure the package and diagnostic were stored in
 * the state by the worker.  Everything the installation created is removed
 * again before the wizard closes.
 */
static void wizard_on_done(WizardState *state, int outcome)
{
    if (state->pages[state->page_index] != WP_INSTALLING) {
        return;
    }
    if (state->worker != NULL) {
        (void)WaitForSingleObject(state->worker, 60000);
        CloseHandle(state->worker);
        state->worker = NULL;
    }
    /*
     * The worker cached setup.exe in %TEMP% before unpacking (multi-disc
     * support).  The successful path still needs it in
     * wizard_finalize_install(), which deletes it once unins000.exe and the
     * elevated .reg pass are done; a cancelled or failed installation would
     * otherwise leave that copy behind.
     */
    if (outcome != WIZARD_OUTCOME_OK) {
        si_stage_discard(state->staged_exe);
        state->staged_exe[0] = L'\0';
    }
    if (outcome == WIZARD_OUTCOME_CANCELLED) {
        state->finished_ok = FALSE;
        wizard_rollback(state);
        MessageBoxW(state->window, i18n_text(I18N_INSTALL_ABORTED),
                    i18n_text(I18N_CAPTION), MB_ICONINFORMATION | MB_OK);
        state->exit_code = 1;
        DestroyWindow(state->window);
        return;
    }
    if (outcome == WIZARD_OUTCOME_FAILED) {
        wchar_t text[CFG_TEXT_CAP + CFG_NAME_CAP];
        wchar_t detail[CFG_TEXT_CAP];
        const wchar_t *name = L"";
        int index;

        EnterCriticalSection(&state->state_lock);
        index = state->error_package;
        (void)lstrcpynW(detail, state->error_text, CFG_TEXT_CAP);
        LeaveCriticalSection(&state->state_lock);
        if (index >= 0 && (size_t)index < state->manifest->package_count) {
            name = state->manifest->packages[index].name;
        }
        if (detail[0] == L'\0') {
            (void)lstrcpynW(detail, i18n_text(I18N_INSTALL_ABORTED),
                            CFG_TEXT_CAP);
        }
        (void)swprintf(text, sizeof text / sizeof text[0],
                       i18n_text(I18N_INSTALL_FAILED), name, detail);
        wizard_rollback(state);
        MessageBoxW(state->window, text, i18n_text(I18N_CAPTION),
                    MB_ICONERROR | MB_OK);
        state->exit_code = 2;
        DestroyWindow(state->window);
        return;
    }
    state->finished_ok = TRUE;
    /*
     * Unpacking is over: create the shortcuts, apply the .reg payloads, copy
     * unins000.exe, write uninstall.dat and the "Programs and Features" entry.
     * The recorded items are only released afterwards because the uninstaller
     * record is built from them.
     */
    wizard_finalize_install(state);
    wizard_forget_items(state, FALSE, FALSE);
    SendMessageW(state->progress, PBM_SETPOS, 100, 0);
    SetWindowTextW(state->percent, L"100 %");
    SetWindowTextW(state->status, i18n_text(I18N_INSTALL_DONE));
    if (state->page_index + 1 < state->page_count) {
        wizard_goto_page(state, state->page_index + 1);
    } else {
        state->exit_code = 0;
        DestroyWindow(state->window);
    }
}
/* ------------------------------------------------------------------ */
/*  Window procedure                                                   */
/* ------------------------------------------------------------------ */

static LRESULT CALLBACK wizard_window_proc(HWND window, UINT message,
                                           WPARAM wparam, LPARAM lparam)
{
    WizardState *state = wizard_state_of(window);

    switch (message) {
    case WM_CREATE: {
        CREATESTRUCTW *create = (CREATESTRUCTW *)lparam;

        state = (WizardState *)create->lpCreateParams;
        state->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, (LONG_PTR)state);
        /* Title bar and Alt+Tab: the same IDI_APP_ICON used by Explorer. */
        if (state->icon_big != NULL) {
            SendMessageW(window, WM_SETICON, ICON_BIG,
                         (LPARAM)state->icon_big);
        }
        if (state->icon_small != NULL) {
            SendMessageW(window, WM_SETICON, ICON_SMALL,
                         (LPARAM)state->icon_small);
        }
        return 0;
    }

    case WM_COMMAND: {
        int id = LOWORD(wparam);
        int code = HIWORD(wparam);

        if (state == NULL) {
            break;
        }
        /*
         * Enter arrives as an IDOK command from IsDialogMessageW, which presses
         * the default push button (Next, created with BS_DEFPUSHBUTTON).
         * Route it to the same action, but only while the primary button is
         * enabled so Enter cannot skip the running installation.
         */
        if (id == IDOK) {
            if (code == BN_CLICKED && IsWindowEnabled(state->next)) {
                wizard_advance(state);
            }
            return 0;
        }
        if (id == IDC_NEXT && code == BN_CLICKED) {
            wizard_advance(state);
        } else if (id == IDC_BACK && code == BN_CLICKED) {
            wizard_back(state);
        } else if ((id == IDC_CANCEL || id == IDCANCEL) && code == BN_CLICKED) {
            wizard_request_cancel(state);
        } else if (id == IDC_BROWSE && code == BN_CLICKED) {
            wizard_browse(state);
        } else if (id == IDC_DIR_EDIT && code == EN_CHANGE) {
            wizard_update_space(state);
        }
        return 0;
    }

    case WM_NOTIFY: {
        NMHDR *notification = (NMHDR *)lparam;

        if (state == NULL || notification == NULL) {
            break;
        }
        if (notification->idFrom == IDC_PACKAGES &&
            notification->code == LVN_ITEMCHANGED && !state->syncing_checks) {
            NMLISTVIEW *change = (NMLISTVIEW *)lparam;
            int item = change->iItem;

            if (item >= 0 && (size_t)item < state->manifest->package_count &&
                state->manifest->packages[item].required &&
                !ListView_GetCheckState(state->packages, item)) {
                ListView_SetCheckState(state->packages, item, TRUE);
            }
            wizard_sync_selection(state);
            wizard_update_components_space(state);
        }
        return 0;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC dc = (HDC)wparam;

        SetBkMode(dc, TRANSPARENT);
        SetBkColor(dc, RGB(255, 255, 255));
        if (state != NULL && (HWND)lparam == state->heading) {
            SetTextColor(dc, RGB(0x1D, 0x4E, 0x89));
        } else {
            SetTextColor(dc, RGB(0x23, 0x2B, 0x36));
        }
        return (LRESULT)GetStockObject(WHITE_BRUSH);
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT paint;

        BeginPaint(window, &paint);
        if (state != NULL) {
            wizard_paint(state, paint.hdc);
        }
        EndPaint(window, &paint);
        return 0;
    }

    case WM_GETMINMAXINFO: {
        MINMAXINFO *info = (MINMAXINFO *)lparam;

        if (state != NULL) {
            info->ptMinTrackSize.x = wizard_scale(state, 560);
            info->ptMinTrackSize.y = wizard_scale(state, 360);
        }
        return 0;
    }

    case WM_DPICHANGED: {
        RECT *suggested = (RECT *)lparam;
        UINT dpi = HIWORD(wparam);

        if (state == NULL || suggested == NULL) {
            break;
        }
        if (dpi != 0) {
            state->dpi = dpi;
        }
        SetWindowPos(window, NULL, suggested->left, suggested->top,
                     suggested->right - suggested->left,
                     suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        wizard_create_fonts(state);
        wizard_layout(state);
        InvalidateRect(window, NULL, TRUE);
        return 0;
    }

    case WM_WIZARD_PROGRESS:
        if (state != NULL) {
            wizard_on_progress(state);
        }
        return 0;

    case WM_WIZARD_DONE:
        if (state != NULL) {
            wizard_on_done(state, (int)wparam);
        }
        return 0;

    case WM_WIZARD_VOLUME:
        if (state != NULL) {
            wizard_on_volume(state);
        }
        return 0;

    case WM_CLOSE:
        if (state != NULL) {
            wizard_request_cancel(state);
            return 0;
        }
        break;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
/* ------------------------------------------------------------------ */
/*  Entry point                                                        */
/* ------------------------------------------------------------------ */

static BOOL wizard_prepare_selection(WizardState *state)
{
    size_t i;

    state->selected = (BOOL *)calloc(CFG_MAX_PACKAGES, sizeof(BOOL));
    if (state->selected == NULL) {
        return FALSE;
    }
    state->selected_count = 0;
    for (i = 0; i < state->manifest->package_count; ++i) {
        BOOL selected = state->manifest->packages[i].required ||
                        state->manifest->packages[i].selected;

        state->selected[i] = selected;
        if (selected) {
            ++state->selected_count;
        }
    }
    return TRUE;
}

int wizard_run(HINSTANCE instance, const CfgManifest *manifest)
{
    WizardState *state;
    WNDCLASSEXW window_class;
    INITCOMMONCONTROLSEX controls;
    MSG message;
    HDC screen;
    RECT rect;
    RECT work;
    wchar_t caption[CFG_NAME_CAP + 32];
    int width;
    int height;
    int x;
    int y;
    int exit_code = 2;
    BOOL com_ready = FALSE;

    if (manifest == NULL) {
        return 2;
    }
    state = (WizardState *)calloc(1, sizeof *state);
    if (state == NULL) {
        return 2;
    }
    state->instance = instance;
    state->manifest = manifest;
    state->dpi = 96;
    state->current_package = -1;
    state->error_package = -1;
    state->exit_code = 2;
    InitializeCriticalSection(&state->state_lock);
    state->lock_ready = TRUE;
    /* Thread that owns the windows: archive_volume_fn asks inline from here and
     * marshals through WM_WIZARD_VOLUME from the worker. */
    state->ui_thread = GetCurrentThreadId();
    state->volume_answer = CreateEventW(NULL, FALSE, FALSE, NULL);
    lstrcpynW(state->install_dir, manifest->general.default_install_dir,
              CFG_PATH_CAP);
    if (!wizard_prepare_selection(state)) {
        CloseHandle(state->volume_answer);
        DeleteCriticalSection(&state->state_lock);
        state->lock_ready = FALSE;
        free(state);
        return 2;
    }
    wizard_load_icons(state);

    controls.dwSize = sizeof controls;
    controls.dwICC = ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES |
                     ICC_PROGRESS_CLASS;
    InitCommonControlsEx(&controls);

    ZeroMemory(&window_class, sizeof window_class);
    window_class.cbSize = sizeof window_class;
    window_class.lpfnWndProc = wizard_window_proc;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursorW(NULL, IDC_ARROW);
    window_class.hIcon = state->icon_big;
    window_class.hIconSm = state->icon_small;
    window_class.lpszClassName = WIZARD_CLASS_NAME;
    if (RegisterClassExW(&window_class) == 0) {
        wizard_destroy_icons(state);
        CloseHandle(state->volume_answer);
        DeleteCriticalSection(&state->state_lock);
        state->lock_ready = FALSE;
        free(state->selected);
        free(state);
        return 2;
    }

    screen = GetDC(NULL);
    if (screen != NULL) {
        state->dpi = (UINT)GetDeviceCaps(screen, LOGPIXELSX);
        ReleaseDC(NULL, screen);
        if (state->dpi == 0) {
            state->dpi = 96;
        }
    }
    SetRect(&rect, 0, 0, MulDiv(LAYOUT_CLIENT_W, (int)state->dpi, 96),
            MulDiv(LAYOUT_CLIENT_H, (int)state->dpi, 96));
    AdjustWindowRectEx(&rect, WIZARD_WINDOW_STYLE, FALSE, 0);
    width = rect.right - rect.left;
    height = rect.bottom - rect.top;

    /* Center the wizard on the work area of the primary monitor (the work
     * area excludes the taskbar).  The window is created at the final
     * position, so it never flashes at CW_USEDEFAULT first; when it is
     * larger than the work area it is pinned to the top left edge. */
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
        SetRect(&work, 0, 0, GetSystemMetrics(SM_CXSCREEN),
                GetSystemMetrics(SM_CYSCREEN));
    }
    x = work.left + ((work.right - work.left) - width) / 2;
    y = work.top + ((work.bottom - work.top) - height) / 2;
    if (x < work.left) {
        x = work.left;
    }
    if (y < work.top) {
        y = work.top;
    }

    (void)swprintf(caption, sizeof caption / sizeof caption[0],
                   i18n_text(I18N_WINDOW_CAPTION),
                   manifest->general.app_name);

    if (SUCCEEDED(CoInitializeEx(NULL,
                                 COINIT_APARTMENTTHREADED |
                                     COINIT_DISABLE_OLE1DDE))) {
        com_ready = TRUE;
    }
    if (CreateWindowExW(WS_EX_CONTROLPARENT, WIZARD_CLASS_NAME, caption,
                        WIZARD_WINDOW_STYLE, x, y,
                        width, height, NULL, NULL, instance, state) == NULL) {
        if (com_ready) {
            CoUninitialize();
        }
        UnregisterClassW(WIZARD_CLASS_NAME, instance);
        wizard_destroy_icons(state);
        CloseHandle(state->volume_answer);
        DeleteCriticalSection(&state->state_lock);
        state->lock_ready = FALSE;
        free(state->selected);
        free(state);
        return 2;
    }
    wizard_create_controls(state);
    wizard_build_pages(state);
    wizard_goto_page(state, 0);
    ShowWindow(state->window, SW_SHOW);
    UpdateWindow(state->window);

    while (GetMessageW(&message, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(state->window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    if (state->worker != NULL) {
        (void)InterlockedExchange(&state->cancel_requested, 1);
        (void)WaitForSingleObject(state->worker, 2000);
        CloseHandle(state->worker);
        state->worker = NULL;
    }
    /*
     * Covers a window closed while the worker was still running: neither
     * wizard_on_done() nor wizard_finalize_install() got the chance to remove
     * the cached setup.exe (empty path = no-op on every other path).
     */
    si_stage_discard(state->staged_exe);
    state->staged_exe[0] = L'\0';
    exit_code = state->exit_code;
    wizard_release_fonts(state);
    wizard_destroy_icons(state);
    /* Releases the rollback bookkeeping (the paths themselves were already
     * removed by wizard_rollback() when the installation did not finish). */
    wizard_forget_items(state, FALSE, FALSE);
    free(state->created_files);
    free(state->created_dirs);
    if (state->volume_answer != NULL) {
        CloseHandle(state->volume_answer);
    }
    DeleteCriticalSection(&state->state_lock);
    state->lock_ready = FALSE;
    free(state->selected);
    free(state);
    UnregisterClassW(WIZARD_CLASS_NAME, instance);
    if (com_ready) {
        CoUninitialize();
    }
    return exit_code;
}



