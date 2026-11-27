/*
 * win_reg_elevate.c - privilege helpers (PROJECT_CONTEXT.md 6.7, 9.3).
 *
 * The elevated child is started through ShellExecuteExW with the verb
 * "runas" and the parent waits for it, so that:
 *
 *   - the exit code of the child can be relayed to the caller;
 *   - a onefile bootstrap of the parent does not tear down the temporary
 *     extraction directory before the child has finished.
 *
 * Nothing here writes to a console.
 */

/* IsUserAnAdmin() is only declared for _WIN32_IE >= 0x0500. */
#ifndef _WIN32_IE
#define _WIN32_IE 0x0601
#endif

#include "win_reg_core.h"
#include "win_reg_parse.h"

#include <shellapi.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <strsafe.h>

BOOL reg_is_admin(void)
{
    HANDLE token = NULL;
    TOKEN_ELEVATION elevation;
    DWORD returned = 0;
    BOOL elevated = FALSE;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return FALSE;
    }
    if (GetTokenInformation(token, TokenElevation, &elevation,
                           sizeof(elevation), &returned)) {
        elevated = elevation.TokenIsElevated != 0;
    }
    CloseHandle(token);
    return elevated;
}

static RegStatus wrc_elevate_fail(RegResult *result, DWORD error,
                                  const wchar_t *message)
{
    if (result != NULL) {
        result->status = REG_ERR_ELEVATION;
        result->line_number = 0;
        result->win32_error = error;
        wrc_copy_message(result->message, ARRAYSIZE(result->message), message);
    }
    return REG_ERR_ELEVATION;
}

RegStatus reg_run_elevated_and_wait(const wchar_t *exe_path,
                                    const wchar_t *params,
                                    DWORD *child_exit_code,
                                    RegResult *result)
{
    SHELLEXECUTEINFOW info;
    wchar_t directory[1024];
    wchar_t message[512];
    wchar_t *slash;
    DWORD error;
    DWORD waited;
    DWORD code = 0;

    if (child_exit_code != NULL) {
        *child_exit_code = 0;
    }
    if (exe_path == NULL || exe_path[0] == L'\0') {
        if (result != NULL) {
            result->status = REG_ERR_ARGUMENT;
            result->line_number = 0;
            result->win32_error = ERROR_SUCCESS;
            wrc_copy_message(result->message, ARRAYSIZE(result->message),
                             L"reg_run_elevated_and_wait: exe_path must not "
                             L"be empty");
        }
        return REG_ERR_ARGUMENT;
    }

    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.lpVerb = L"runas";
    info.lpFile = exe_path;
    info.lpParameters = params;
    info.nShow = SW_HIDE;
    if (wcslen(exe_path) < ARRAYSIZE(directory)) {
        (void)StringCchCopyW(directory, ARRAYSIZE(directory), exe_path);
        slash = wcsrchr(directory, L'\\');
        if (slash != NULL) {
            *slash = L'\0';
            info.lpDirectory = directory;
        }
    }

    if (!ShellExecuteExW(&info)) {
        error = GetLastError();
        if (error == ERROR_CANCELLED) {
            return wrc_elevate_fail(
                result, error,
                L"the elevation prompt was cancelled; nothing was applied to "
                L"the machine-wide keys");
        }
        (void)StringCchPrintfW(message, ARRAYSIZE(message),
                               L"cannot start the elevated copy (Windows error "
                               L"%lu)",
                               (unsigned long)error);
        return wrc_elevate_fail(result, error, message);
    }
    if (info.hProcess == NULL) {
        return wrc_elevate_fail(result, ERROR_INVALID_HANDLE,
                                L"ShellExecuteExW returned no process handle");
    }

    waited = WaitForSingleObject(info.hProcess, INFINITE);
    if (waited != WAIT_OBJECT_0) {
        error = GetLastError();
        CloseHandle(info.hProcess);
        (void)StringCchPrintfW(message, ARRAYSIZE(message),
                               L"waiting for the elevated copy failed (Windows "
                               L"error %lu)",
                               (unsigned long)error);
        return wrc_elevate_fail(result, error, message);
    }
    if (!GetExitCodeProcess(info.hProcess, &code)) {
        error = GetLastError();
        CloseHandle(info.hProcess);
        (void)StringCchPrintfW(message, ARRAYSIZE(message),
                               L"cannot read the exit code of the elevated copy "
                               L"(Windows error %lu)",
                               (unsigned long)error);
        return wrc_elevate_fail(result, error, message);
    }
    CloseHandle(info.hProcess);

    if (child_exit_code != NULL) {
        *child_exit_code = code;
    }
    if (result != NULL) {
        result->status = REG_OK;
        result->line_number = 0;
        result->win32_error = ERROR_SUCCESS;
        result->message[0] = L'\0';
    }
    return REG_OK;
}
