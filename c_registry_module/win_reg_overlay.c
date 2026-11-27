/*
 * win_reg_overlay.c - the frozen patch format (PROJECT_CONTEXT.md 4.4).
 *
 *     [PE image of regapply.exe]
 *     [.reg data as-is (bytes)]
 *     [length of .reg: 8 bytes, little-endian]
 *     [mode: 1 byte]
 *     [marker b"PYREGEND": 8 bytes]
 *
 * The same tail is used as a standalone .regpatch file, which is how a loader
 * hands the payload to its elevated child.  Writing is atomic: a temporary
 * file in the target directory is flushed and then moved into place.
 */

#include "win_reg_core.h"
#include "win_reg_parse.h"

#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strsafe.h>

#define WRC_MARKER "PYREGEND"
#define WRC_MARKER_LEN 8
#define WRC_SIZE_LEN 8
#define WRC_MODE_LEN 1
#define WRC_TAIL_LEN (WRC_SIZE_LEN + WRC_MODE_LEN + WRC_MARKER_LEN) /* 17 */

static RegStatus wrc_overlay_fail(RegResult *result, RegStatus status,
                                  DWORD error, const wchar_t *format, ...)
{
    wchar_t message[512];
    va_list arguments;

    if (format != NULL) {
        va_start(arguments, format);
        (void)StringCchVPrintfW(message, ARRAYSIZE(message), format,
                                arguments);
        va_end(arguments);
    } else {
        message[0] = L'\0';
    }
    if (result != NULL) {
        result->status = status;
        result->line_number = 0;
        result->win32_error = error;
        wrc_copy_message(result->message, ARRAYSIZE(result->message), message);
    }
    return status;
}

/* Reads exactly `length` bytes at `offset`; on failure *error is set. */
static BOOL wrc_read_at(HANDLE file, unsigned long long offset, void *buffer,
                        DWORD length, DWORD *error)
{
    LARGE_INTEGER position;
    DWORD read = 0;

    position.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(file, position, NULL, FILE_BEGIN)) {
        *error = GetLastError();
        return FALSE;
    }
    if (!ReadFile(file, buffer, length, &read, NULL)) {
        *error = GetLastError();
        return FALSE;
    }
    if (read != length) {
        *error = ERROR_HANDLE_EOF;
        return FALSE;
    }
    return TRUE;
}

void reg_overlay_free(unsigned char *buffer)
{
    free(buffer);
}

RegStatus reg_overlay_read(const wchar_t *exe_path,
                           unsigned char **reg_data, size_t *reg_size,
                           unsigned char *mode, RegResult *result)
{
    HANDLE file;
    LARGE_INTEGER file_size;
    unsigned char tail[WRC_TAIL_LEN];
    unsigned long long declared;
    unsigned long long available;
    unsigned long long start;
    unsigned char *payload = NULL;
    DWORD error = ERROR_SUCCESS;
    DWORD index;

    if (exe_path == NULL || reg_data == NULL || reg_size == NULL ||
        mode == NULL) {
        return wrc_overlay_fail(result, REG_ERR_ARGUMENT, ERROR_SUCCESS,
                                L"reg_overlay_read: invalid argument");
    }
    *reg_data = NULL;
    *reg_size = 0;
    *mode = 0;

    file = CreateFileW(exe_path, GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        return wrc_overlay_fail(result,
                                error == ERROR_ACCESS_DENIED ? REG_ERR_ACCESS
                                                             : REG_ERR_IO,
                                error, L"cannot open '%s' (Windows error %lu)",
                                exe_path, (unsigned long)error);
    }
    if (!GetFileSizeEx(file, &file_size)) {
        error = GetLastError();
        CloseHandle(file);
        return wrc_overlay_fail(result, REG_ERR_IO, error,
                                L"cannot determine the size of '%s' "
                                L"(Windows error %lu)",
                                exe_path, (unsigned long)error);
    }
    if (file_size.QuadPart < (LONGLONG)WRC_TAIL_LEN) {
        CloseHandle(file);
        return wrc_overlay_fail(result, REG_ERR_OVERLAY, ERROR_SUCCESS,
                                L"'%s' is too small to carry a PYREGEND "
                                L"overlay",
                                exe_path);
    }
    if (!wrc_read_at(file,
                     (unsigned long long)file_size.QuadPart - WRC_TAIL_LEN,
                     tail, WRC_TAIL_LEN, &error)) {
        CloseHandle(file);
        return wrc_overlay_fail(result, REG_ERR_IO, error,
                                L"cannot read the tail of '%s' (Windows error "
                                L"%lu)",
                                exe_path, (unsigned long)error);
    }
    if (memcmp(tail + WRC_SIZE_LEN + WRC_MODE_LEN, WRC_MARKER,
               WRC_MARKER_LEN) != 0) {
        CloseHandle(file);
        return wrc_overlay_fail(result, REG_ERR_OVERLAY, ERROR_SUCCESS,
                                L"'%s' carries no PYREGEND overlay", exe_path);
    }
    if (tail[WRC_SIZE_LEN] != 0x01 && tail[WRC_SIZE_LEN] != 0x02 &&
        tail[WRC_SIZE_LEN] != 0x03) {
        unsigned int bad_mode = tail[WRC_SIZE_LEN];
        CloseHandle(file);
        return wrc_overlay_fail(result, REG_ERR_OVERLAY, ERROR_SUCCESS,
                                L"unsupported overlay mode 0x%02x (expected "
                                L"0x01, 0x02 or 0x03)",
                                bad_mode);
    }
    *mode = tail[WRC_SIZE_LEN];

    declared = 0;
    for (index = 0; index < WRC_SIZE_LEN; ++index) {
        declared |= (unsigned long long)tail[index] << (8 * index);
    }
    available = (unsigned long long)file_size.QuadPart - WRC_TAIL_LEN;
    if (declared == 0) {
        CloseHandle(file);
        return wrc_overlay_fail(result, REG_ERR_OVERLAY, ERROR_SUCCESS,
                                L"overlay declares an empty payload");
    }
    if (declared > available) {
        CloseHandle(file);
        return wrc_overlay_fail(
            result, REG_ERR_OVERLAY, ERROR_SUCCESS,
            L"overlay declares %llu bytes of data but only %llu are present "
            L"(truncated patch)",
            declared, available);
    }
    payload = (unsigned char *)malloc((size_t)declared);
    if (payload == NULL) {
        CloseHandle(file);
        return wrc_overlay_fail(result, REG_ERR_MEMORY, ERROR_SUCCESS,
                                L"out of memory while reading the overlay");
    }
    start = available - declared;
    if (!wrc_read_at(file, start, payload, (DWORD)declared, &error)) {
        free(payload);
        CloseHandle(file);
        return wrc_overlay_fail(result, REG_ERR_IO, error,
                                L"cannot read the overlay data of '%s' "
                                L"(Windows error %lu)",
                                exe_path, (unsigned long)error);
    }
    CloseHandle(file);
    *reg_data = payload;
    *reg_size = (size_t)declared;
    if (result != NULL) {
        result->status = REG_OK;
        result->line_number = 0;
        result->win32_error = ERROR_SUCCESS;
        result->message[0] = L'\0';
    }
    return REG_OK;
}

BOOL reg_overlay_has(const wchar_t *exe_path)
{
    HANDLE file;
    LARGE_INTEGER file_size;
    unsigned char marker[WRC_MARKER_LEN];
    DWORD error = ERROR_SUCCESS;
    BOOL present = FALSE;

    if (exe_path == NULL) {
        return FALSE;
    }
    file = CreateFileW(exe_path, GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    if (GetFileSizeEx(file, &file_size) &&
        file_size.QuadPart >= (LONGLONG)WRC_TAIL_LEN &&
        wrc_read_at(file,
                    (unsigned long long)file_size.QuadPart - WRC_MARKER_LEN,
                    marker, WRC_MARKER_LEN, &error)) {
        present = memcmp(marker, WRC_MARKER, WRC_MARKER_LEN) == 0;
    }
    CloseHandle(file);
    return present;
}

/* Writes the whole buffer, retrying short writes. */
static BOOL wrc_write_all(HANDLE file, const void *buffer, size_t length,
                          DWORD *error)
{
    const unsigned char *bytes = (const unsigned char *)buffer;
    size_t filled = 0;

    while (filled < length) {
        DWORD chunk = 0;
        DWORD want = (DWORD)(length - filled);

        if (!WriteFile(file, bytes + filled, want, &chunk, NULL)) {
            *error = GetLastError();
            return FALSE;
        }
        if (chunk == 0) {
            *error = ERROR_WRITE_FAULT;
            return FALSE;
        }
        filled += chunk;
    }
    return TRUE;
}

/* Minimal PE check: MZ header, e_lfanew inside the file, PE signature. */
static BOOL wrc_is_pe_image(const unsigned char *data, size_t size)
{
    unsigned long pe_offset;

    if (data == NULL || size < 0x40) {
        return FALSE;
    }
    if (data[0] != 'M' || data[1] != 'Z') {
        return FALSE;
    }
    pe_offset = (unsigned long)data[0x3C] | ((unsigned long)data[0x3D] << 8) |
                ((unsigned long)data[0x3E] << 16) |
                ((unsigned long)data[0x3F] << 24);
    if ((size_t)pe_offset + 4 > size) {
        return FALSE;
    }
    return memcmp(data + pe_offset, "PE\0\0", 4) == 0;
}

/* Re-reads the written file and checks marker, mode, payload and size. */
static RegStatus wrc_verify_overlay(const wchar_t *path, size_t template_size,
                                    const void *reg_data, size_t reg_size,
                                    unsigned char mode, RegResult *result)
{
    unsigned char *read_data = NULL;
    size_t read_size = 0;
    unsigned char read_mode = 0;
    RegStatus status;
    WIN32_FILE_ATTRIBUTE_DATA info;
    unsigned long long actual_size;

    status = reg_overlay_read(path, &read_data, &read_size, &read_mode, result);
    if (status != REG_OK) {
        return status;
    }
    if (read_size != reg_size || read_mode != mode ||
        memcmp(read_data, reg_data, reg_size) != 0) {
        reg_overlay_free(read_data);
        return wrc_overlay_fail(
            result, REG_ERR_OVERLAY, ERROR_SUCCESS,
            L"verification failed: the overlay read back from '%s' does not "
            L"match the input",
            path);
    }
    reg_overlay_free(read_data);
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &info)) {
        DWORD error = GetLastError();
        return wrc_overlay_fail(result, REG_ERR_IO, error,
                                L"cannot stat '%s' after writing (Windows "
                                L"error %lu)",
                                path, (unsigned long)error);
    }
    actual_size = ((unsigned long long)info.nFileSizeHigh << 32) |
                  (unsigned long long)info.nFileSizeLow;
    if (actual_size != (unsigned long long)template_size + reg_size +
                            WRC_TAIL_LEN) {
        return wrc_overlay_fail(result, REG_ERR_OVERLAY, ERROR_SUCCESS,
                                L"verification failed: '%s' has an unexpected "
                                L"size (%llu bytes)",
                                path, actual_size);
    }
    if (result != NULL) {
        result->status = REG_OK;
        result->line_number = 0;
        result->win32_error = ERROR_SUCCESS;
        result->message[0] = L'\0';
    }
    return REG_OK;
}

RegStatus reg_overlay_write(const wchar_t *template_path, const void *reg_data,
                            size_t reg_size, unsigned char mode,
                            const wchar_t *out_path, BOOL force,
                            RegResult *result)
{
    unsigned char *template_data = NULL;
    size_t template_size = 0;
    wchar_t *temp_path = NULL;
    size_t temp_len;
    HANDLE file = INVALID_HANDLE_VALUE;
    unsigned char tail[WRC_TAIL_LEN];
    DWORD error = ERROR_SUCCESS;
    RegStatus status;
    DWORD attributes;
    size_t index;
    unsigned long long declared;

    if (template_path == NULL || reg_data == NULL || out_path == NULL) {
        return wrc_overlay_fail(result, REG_ERR_ARGUMENT, ERROR_SUCCESS,
                                L"reg_overlay_write: invalid argument");
    }
    if (reg_size == 0) {
        return wrc_overlay_fail(result, REG_ERR_OVERLAY, ERROR_SUCCESS,
                                L"refusing to embed an empty .reg payload");
    }
    if (mode != 0x01 && mode != 0x02 && mode != 0x03) {
        return wrc_overlay_fail(result, REG_ERR_OVERLAY, ERROR_SUCCESS,
                                L"invalid overlay mode 0x%02x (expected 0x01, "
                                L"0x02 or 0x03)",
                                (unsigned int)mode);
    }
    if (_wcsicmp(template_path, out_path) == 0) {
        return wrc_overlay_fail(result, REG_ERR_ARGUMENT, ERROR_SUCCESS,
                                L"the output path must differ from the "
                                L"template path");
    }
    if (!wrc_read_file(template_path, &template_data, &template_size, result)) {
        return result != NULL ? result->status : REG_ERR_IO;
    }
    if (!wrc_is_pe_image(template_data, template_size)) {
        free(template_data);
        return wrc_overlay_fail(result, REG_ERR_OVERLAY, ERROR_SUCCESS,
                                L"'%s' is not a valid PE image (missing MZ or "
                                L"PE signature)",
                                template_path);
    }
    if (template_size >= (size_t)WRC_MARKER_LEN &&
        memcmp(template_data + template_size - WRC_MARKER_LEN, WRC_MARKER,
               WRC_MARKER_LEN) == 0) {
        free(template_data);
        return wrc_overlay_fail(result, REG_ERR_OVERLAY, ERROR_SUCCESS,
                                L"the template already contains a PYREGEND "
                                L"overlay");
    }
    attributes = GetFileAttributesW(out_path);
    if (attributes != INVALID_FILE_ATTRIBUTES && !force) {
        free(template_data);
        return wrc_overlay_fail(result, REG_ERR_IO, ERROR_SUCCESS,
                                L"output already exists: %s (use force to "
                                L"overwrite)",
                                out_path);
    }

    temp_len = wcslen(out_path) + 32;
    temp_path = (wchar_t *)malloc(temp_len * sizeof(wchar_t));
    if (temp_path == NULL) {
        free(template_data);
        return wrc_overlay_fail(result, REG_ERR_MEMORY, ERROR_SUCCESS,
                                L"out of memory while writing the overlay");
    }
    (void)StringCchPrintfW(temp_path, temp_len, L"%s.tmp-%lu", out_path,
                           (unsigned long)GetCurrentProcessId());
    file = CreateFileW(temp_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        free(temp_path);
        free(template_data);
        return wrc_overlay_fail(result, REG_ERR_IO, error,
                                L"cannot create a temporary file next to '%s' "
                                L"(Windows error %lu)",
                                out_path, (unsigned long)error);
    }

    declared = (unsigned long long)reg_size;
    for (index = 0; index < WRC_SIZE_LEN; ++index) {
        tail[index] = (unsigned char)((declared >> (8 * index)) & 0xFF);
    }
    tail[WRC_SIZE_LEN] = mode;
    memcpy(tail + WRC_SIZE_LEN + WRC_MODE_LEN, WRC_MARKER, WRC_MARKER_LEN);

    status = REG_OK;
    if (!wrc_write_all(file, template_data, template_size, &error) ||
        !wrc_write_all(file, reg_data, reg_size, &error) ||
        !wrc_write_all(file, tail, WRC_TAIL_LEN, &error)) {
        status = wrc_overlay_fail(result, REG_ERR_IO, error,
                                  L"cannot write the overlay (Windows error "
                                  L"%lu)",
                                  (unsigned long)error);
    } else if (!FlushFileBuffers(file)) {
        error = GetLastError();
        status = wrc_overlay_fail(result, REG_ERR_IO, error,
                                  L"cannot flush the overlay (Windows error "
                                  L"%lu)",
                                  (unsigned long)error);
    }
    CloseHandle(file);
    free(template_data);
    if (status != REG_OK) {
        (void)DeleteFileW(temp_path);
        free(temp_path);
        return status;
    }
    if (!MoveFileExW(temp_path, out_path,
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        error = GetLastError();
        (void)DeleteFileW(temp_path);
        free(temp_path);
        return wrc_overlay_fail(result, REG_ERR_IO, error,
                                L"cannot move the temporary file into place "
                                L"(Windows error %lu)",
                                (unsigned long)error);
    }
    free(temp_path);
    return wrc_verify_overlay(out_path, template_size, reg_data, reg_size, mode,
                              result);
}
