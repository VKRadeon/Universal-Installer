/*
 * si_util.c - paths, files and small string helpers of shell_integration/.
 *
 * Everything here is plain Win32 (no COM, no registry), which keeps the
 * shortcut code and the uninstaller free of duplicated path juggling.
 */

#include "si_internal.h"

#include <shlobj.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

void si_error(wchar_t *error, size_t cap, const wchar_t *format, ...)
{
    va_list args;

    if (error == NULL || cap == 0) {
        return;
    }
    va_start(args, format);
    if (vswprintf(error, cap, format, args) < 0) {
        error[cap - 1] = L'\0';
    }
    va_end(args);
    error[cap - 1] = L'\0';
}

BOOL si_path_is_absolute(const wchar_t *path)
{
    if (path == NULL || path[0] == L'\0') {
        return FALSE;
    }
    if (path[0] == L'\\') {
        return TRUE;                 /* \\server\share or \folder          */
    }
    if (((path[0] >= L'A' && path[0] <= L'Z') ||
         (path[0] >= L'a' && path[0] <= L'z')) && path[1] == L':') {
        return TRUE;
    }
    return FALSE;
}

BOOL si_path_join(wchar_t *dest, size_t cap, const wchar_t *dir,
                  const wchar_t *leaf)
{
    size_t used;
    BOOL separator;
    int written;

    if (dest == NULL || cap == 0) {
        return FALSE;
    }
    dest[0] = L'\0';
    if (leaf == NULL || leaf[0] == L'\0') {
        if (dir == NULL || dir[0] == L'\0') {
            return FALSE;
        }
        written = swprintf(dest, cap, L"%ls", dir);
        return written > 0;
    }
    if (dir == NULL || dir[0] == L'\0' || si_path_is_absolute(leaf)) {
        written = swprintf(dest, cap, L"%ls", leaf);
        return written > 0;
    }
    used = wcslen(dir);
    separator = (dir[used - 1] != L'\\' && dir[used - 1] != L'/');
    written = swprintf(dest, cap, L"%ls%ls%ls", dir,
                       separator ? L"\\" : L"", leaf);
    return written > 0;
}

BOOL si_path_from_install_dir(wchar_t *dest, size_t cap,
                              const wchar_t *install_dir,
                              const wchar_t *relative)
{
    return si_path_join(dest, cap, install_dir, relative);
}

void si_path_work_dir(wchar_t *dest, size_t cap, const wchar_t *install_dir,
                      const wchar_t *relative_exe, const wchar_t *relative_dir)
{
    wchar_t joined[CFG_PATH_CAP];
    wchar_t *cut;

    if (dest == NULL || cap == 0) {
        return;
    }
    dest[0] = L'\0';
    if (relative_dir != NULL && relative_dir[0] != L'\0') {
        (void)si_path_join(dest, cap, install_dir, relative_dir);
        return;
    }
    if (relative_exe == NULL || relative_exe[0] == L'\0' ||
        !si_path_join(joined, CFG_PATH_CAP, install_dir, relative_exe)) {
        if (install_dir != NULL) {
            (void)lstrcpynW(dest, install_dir, (int)cap);
        }
        return;
    }
    /* Drop the file name: everything after the last separator. */
    cut = wcsrchr(joined, L'\\');
    if (cut != NULL && cut != joined) {
        *cut = L'\0';
    } else if (install_dir != NULL && install_dir[0] != L'\0') {
        (void)lstrcpynW(joined, install_dir, CFG_PATH_CAP);
    }
    (void)lstrcpynW(dest, joined, (int)cap);
}

void si_path_file_name(const wchar_t *path, wchar_t *dest, size_t cap)
{
    const wchar_t *name;
    const wchar_t *cursor;

    if (dest == NULL || cap == 0) {
        return;
    }
    dest[0] = L'\0';
    if (path == NULL) {
        return;
    }
    name = path;
    for (cursor = path; *cursor != L'\0'; ++cursor) {
        if (*cursor == L'\\' || *cursor == L'/') {
            name = cursor + 1;
        }
    }
    (void)lstrcpynW(dest, name, (int)cap);
}

BOOL si_file_exists(const wchar_t *path)
{
    DWORD attributes;

    if (path == NULL || path[0] == L'\0') {
        return FALSE;
    }
    attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        return FALSE;
    }
    return (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

BOOL si_directory_exists(const wchar_t *path)
{
    DWORD attributes;

    if (path == NULL || path[0] == L'\0') {
        return FALSE;
    }
    attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        return FALSE;
    }
    return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

BOOL si_ensure_directory(const wchar_t *path)
{
    wchar_t buffer[CFG_PATH_CAP];
    wchar_t *cursor;
    size_t length;

    if (path == NULL || path[0] == L'\0' || wcslen(path) >= CFG_PATH_CAP) {
        return FALSE;
    }
    if (si_directory_exists(path)) {
        return TRUE;
    }
    (void)lstrcpynW(buffer, path, CFG_PATH_CAP);
    /* Ignore a trailing separator so CreateDirectoryW() sees the folder. */
    length = wcslen(buffer);
    while (length > 3 && (buffer[length - 1] == L'\\' ||
                          buffer[length - 1] == L'/')) {
        buffer[--length] = L'\0';
    }
    /*
     * Create every component in turn.  The loop starts after the colon of a
     * drive letter ("C:" is the current folder of the drive and always
     * exists); for a UNC path the first component is the server name, which
     * cannot be created and is simply skipped when it already answers.
     */
    for (cursor = buffer + 2; *cursor != L'\0'; ++cursor) {
        if (*cursor != L'\\') {
            continue;
        }
        *cursor = L'\0';
        if (!si_directory_exists(buffer)) {
            (void)CreateDirectoryW(buffer, NULL);
        }
        *cursor = L'\\';
    }
    if (!si_directory_exists(buffer)) {
        (void)CreateDirectoryW(buffer, NULL);
    }
    return si_directory_exists(buffer);
}

static BOOL si_shell_folder(int csidl, wchar_t *dest, size_t cap)
{
    wchar_t buffer[MAX_PATH];
    HRESULT hr;

    if (dest == NULL || cap == 0) {
        return FALSE;
    }
    dest[0] = L'\0';
    hr = SHGetFolderPathW(NULL, csidl | CSIDL_FLAG_CREATE, NULL,
                          SHGFP_TYPE_CURRENT, buffer);
    if (FAILED(hr)) {
        return FALSE;
    }
    return swprintf(dest, cap, L"%ls", buffer) > 0;
}

BOOL si_desktop_dir(wchar_t *dest, size_t cap)
{
    return si_shell_folder(CSIDL_DESKTOPDIRECTORY, dest, cap);
}

BOOL si_start_menu_programs_dir(wchar_t *dest, size_t cap)
{
    return si_shell_folder(CSIDL_PROGRAMS, dest, cap);
}

BOOL si_remove_file(const wchar_t *path)
{
    DWORD attributes;
    DWORD last_error;

    if (path == NULL || path[0] == L'\0') {
        return FALSE;
    }
    attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        last_error = GetLastError();
        return last_error == ERROR_FILE_NOT_FOUND ||
               last_error == ERROR_PATH_NOT_FOUND;
    }
    if ((attributes & FILE_ATTRIBUTE_READONLY) != 0) {
        (void)SetFileAttributesW(path,
                                 attributes & ~(DWORD)FILE_ATTRIBUTE_READONLY);
    }
    if (DeleteFileW(path)) {
        return TRUE;
    }
    return GetLastError() == ERROR_FILE_NOT_FOUND;
}

BOOL si_copy_file(const wchar_t *source, const wchar_t *dest, wchar_t *error,
                  size_t cap)
{
    DWORD attributes;

    if (source == NULL || dest == NULL || source[0] == L'\0' ||
        dest[0] == L'\0') {
        si_error(error, cap, L"Копирование: неверный аргумент.");
        return FALSE;
    }
    if (lstrcmpiW(source, dest) == 0) {
        return TRUE;                 /* already a copy of itself */
    }
    if (!si_file_exists(source)) {
        si_error(error, cap, L"Файл не найден: %ls", source);
        return FALSE;
    }
    /* CopyFileW refuses to overwrite a read-only file. */
    attributes = GetFileAttributesW(dest);
    if (attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_READONLY) != 0) {
        (void)SetFileAttributesW(dest,
                                 attributes & ~(DWORD)FILE_ATTRIBUTE_READONLY);
    }
    if (!CopyFileW(source, dest, FALSE)) {
        DWORD last_error = GetLastError();

        si_error(error, cap, L"Не удалось скопировать %ls в %ls (код %lu).",
                 source, dest, (unsigned long)last_error);
        return FALSE;
    }
    (void)SetFileAttributesW(dest, FILE_ATTRIBUTE_NORMAL);
    return TRUE;
}

void si_sanitize_name(const wchar_t *name, wchar_t *dest, size_t cap)
{
    size_t i;

    if (dest == NULL || cap == 0) {
        return;
    }
    dest[0] = L'\0';
    if (name == NULL) {
        return;
    }
    for (i = 0; name[i] != L'\0' && i + 1 < cap; ++i) {
        wchar_t c = name[i];

        if (c == L'\\' || c == L'/' || c == L':' || c == L'*' || c == L'?' ||
            c == L'"' || c == L'<' || c == L'>' || c == L'|') {
            dest[i] = L'_';
        } else if (c < L' ') {
            dest[i] = L'_';
        } else {
            dest[i] = c;
        }
    }
    /* A trailing dot/space cannot be part of a Windows file name. */
    while (i > 0 && (dest[i - 1] == L' ' || dest[i - 1] == L'.')) {
        --i;
    }
    dest[i] = L'\0';
}

CfgLanguage si_resolve_language(CfgLanguage requested)
{
    LANGID id;

    if (requested == CFG_LANG_RU || requested == CFG_LANG_EN) {
        return requested;
    }
    id = GetUserDefaultUILanguage();
    return (PRIMARYLANGID(id) == LANG_RUSSIAN) ? CFG_LANG_RU : CFG_LANG_EN;
}
