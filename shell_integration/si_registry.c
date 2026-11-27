/*
 * si_registry.c - the installer's own registry footprint.
 *
 * Two related jobs live here because both are plain advapi32 work:
 *
 *   1. the "Programs and Features" entry of the application
 *      (HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\<AppName>);
 *   2. applying/undoing the .reg payload of the packages through the C11
 *      registry engine in c_registry_module/.
 *
 * The .reg handling has a two-pass shape, exactly like the Python core: the
 * unelevated process applies everything it may write (HKCU/HKCR) and, when the
 * file also touches HKLM/HKU/HKCC, setup.exe restarts itself elevated with
 * "--apply-reg <file> --apply-base <folder>" to finish the job.  Because the
 * packages are unpacked before any .reg file runs, %CD% and the %VAR%
 * references of the file resolve against the machine the user is installing on.
 *
 * win_reg_parse.h is included on purpose: shell_integration links the registry
 * engine statically (build.bat compiles the .c files of c_registry_module/ into
 * setup.exe), and undoing a .reg file needs the operation list of the parsed
 * plan.  The structures are used read-only; nothing here mutates a plan.
 */

#include "si_internal.h"

#include <winreg.h>

#include "win_reg_core.h"
#include "win_reg_parse.h"

#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

/* Reads a whole file into a malloc'ed buffer; NULL on failure. */
static unsigned char *si_read_whole_file(const wchar_t *path, size_t *size)
{
    HANDLE handle;
    LARGE_INTEGER length;
    unsigned char *buffer;
    DWORD read = 0;
    size_t total = 0;

    *size = 0;
    handle = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (handle == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    if (!GetFileSizeEx(handle, &length) || length.QuadPart < 0 ||
        length.QuadPart > (LONGLONG)(64u * 1024u * 1024u)) {
        CloseHandle(handle);
        return NULL;
    }
    buffer = (unsigned char *)malloc((size_t)length.QuadPart + 1);
    if (buffer == NULL) {
        CloseHandle(handle);
        return NULL;
    }
    while (total < (size_t)length.QuadPart) {
        DWORD chunk = (DWORD)((size_t)length.QuadPart - total);

        if (!ReadFile(handle, buffer + total, chunk, &read, NULL)) {
            free(buffer);
            CloseHandle(handle);
            return NULL;
        }
        if (read == 0) {
            break;
        }
        total += read;
    }
    CloseHandle(handle);
    buffer[total] = 0;
    *size = total;
    return buffer;
}

/* Key name of the Add/Remove entry: the sanitized application name. */
static void si_uninstall_key_name(const wchar_t *app_name, wchar_t *dest,
                                  size_t cap)
{
    si_sanitize_name(app_name, dest, cap);
    if (dest[0] == L'\0') {
        (void)lstrcpynW(dest, L"InstallerProject Application", cap);
    }
}

static BOOL si_reg_set_string(HKEY key, const wchar_t *name,
                              const wchar_t *value)
{
    DWORD bytes = (DWORD)((wcslen(value) + 1) * sizeof(wchar_t));

    return RegSetValueExW(key, name, 0, REG_SZ, (const BYTE *)value,
                          bytes) == ERROR_SUCCESS;
}

static BOOL si_reg_set_dword(HKEY key, const wchar_t *name, DWORD value)
{
    return RegSetValueExW(key, name, 0, REG_DWORD, (const BYTE *)&value,
                          sizeof value) == ERROR_SUCCESS;
}

BOOL si_uninstall_entry_write(const SiUninstallEntry *entry, wchar_t *error,
                              size_t error_cap)
{
    wchar_t key_name[CFG_NAME_CAP];
    wchar_t path[CFG_PATH_CAP];
    wchar_t command[CFG_PATH_CAP + 64];
    HKEY key = NULL;
    LSTATUS code;
    BOOL ok = TRUE;

    if (entry == NULL || entry->app_name == NULL ||
        entry->app_name[0] == L'\0' || entry->uninstaller == NULL ||
        entry->uninstaller[0] == L'\0') {
        si_error(error, error_cap,
                 L"Запись в \"Установка и удаление программ\": неверные данные.");
        return FALSE;
    }
    si_uninstall_key_name(entry->app_name, key_name, CFG_NAME_CAP);
    if (swprintf(path, CFG_PATH_CAP, L"%ls%ls", SI_UNINSTALL_KEY,
                 key_name) < 0) {
        si_error(error, error_cap, L"Слишком длинное имя приложения: %ls",
                 entry->app_name);
        return FALSE;
    }
    code = RegCreateKeyExW(HKEY_CURRENT_USER, path, 0, NULL, 0,
                           KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, &key, NULL);
    if (code != ERROR_SUCCESS) {
        si_error(error, error_cap, L"Не удалось открыть %ls (код %ld).", path,
                 (long)code);
        return FALSE;
    }

    ok = si_reg_set_string(key, L"DisplayName", entry->app_name);
    if (entry->app_version != NULL && entry->app_version[0] != L'\0') {
        ok = si_reg_set_string(key, L"DisplayVersion", entry->app_version) && ok;
    }
    if (entry->publisher != NULL && entry->publisher[0] != L'\0') {
        ok = si_reg_set_string(key, L"Publisher", entry->publisher) && ok;
    }
    if (entry->install_dir != NULL && entry->install_dir[0] != L'\0') {
        ok = si_reg_set_string(key, L"InstallLocation", entry->install_dir) &&
             ok;
    }
    if (swprintf(command, sizeof command / sizeof command[0],
                 L"\"%ls\" --uninstall", entry->uninstaller) > 0) {
        ok = si_reg_set_string(key, L"UninstallString", command) && ok;
        if (swprintf(command, sizeof command / sizeof command[0],
                     L"\"%ls\" --uninstall --quiet", entry->uninstaller) > 0) {
            ok = si_reg_set_string(key, L"QuietUninstallString", command) && ok;
        }
    }
    ok = si_reg_set_string(key, L"DisplayIcon",
                           (entry->display_icon != NULL &&
                            entry->display_icon[0] != L'\0')
                               ? entry->display_icon
                               : entry->uninstaller) && ok;
    if (entry->estimated_bytes > 0) {
        unsigned long long kilobytes = (entry->estimated_bytes + 1023) / 1024;

        if (kilobytes > 0xFFFFFFFFull) {
            kilobytes = 0xFFFFFFFFull;
        }
        ok = si_reg_set_dword(key, L"EstimatedSize", (DWORD)kilobytes) && ok;
    }
    /* The entry offers uninstall only: no Modify/Repair buttons. */
    ok = si_reg_set_dword(key, L"NoModify", 1) && ok;
    ok = si_reg_set_dword(key, L"NoRepair", 1) && ok;
    if (entry->needs_admin) {
        ok = si_reg_set_dword(key, L"RequiresElevation", 1) && ok;
    }
    RegCloseKey(key);
    if (!ok) {
        si_error(error, error_cap, L"Не удалось записать параметры %ls%ls.",
                 SI_UNINSTALL_KEY, key_name);
        return FALSE;
    }
    return TRUE;
}

BOOL si_uninstall_entry_remove(const wchar_t *app_name, wchar_t *error,
                               size_t error_cap)
{
    wchar_t key_name[CFG_NAME_CAP];
    wchar_t path[CFG_PATH_CAP];
    HKEY key = NULL;
    LSTATUS code;

    if (app_name == NULL || app_name[0] == L'\0') {
        return TRUE;
    }
    si_uninstall_key_name(app_name, key_name, CFG_NAME_CAP);
    if (swprintf(path, CFG_PATH_CAP, L"%ls%ls", SI_UNINSTALL_KEY,
                 key_name) < 0) {
        return TRUE;
    }
    /* Explicit deletion of the values makes the key vanish even on systems
     * where RegDeleteKeyW refuses a key that still has values (WOW64). */
    code = RegOpenKeyExW(HKEY_CURRENT_USER, path, 0,
                         KEY_QUERY_VALUE | KEY_SET_VALUE, &key);
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
        return TRUE;                 /* already gone */
    }
    if (code != ERROR_SUCCESS) {
        si_error(error, error_cap, L"Не удалось открыть %ls (код %ld).", path,
                 (long)code);
        return FALSE;
    }
    (void)RegDeleteValueW(key, L"DisplayName");
    (void)RegDeleteValueW(key, L"DisplayVersion");
    (void)RegDeleteValueW(key, L"Publisher");
    (void)RegDeleteValueW(key, L"InstallLocation");
    (void)RegDeleteValueW(key, L"UninstallString");
    (void)RegDeleteValueW(key, L"QuietUninstallString");
    (void)RegDeleteValueW(key, L"DisplayIcon");
    (void)RegDeleteValueW(key, L"EstimatedSize");
    (void)RegDeleteValueW(key, L"NoModify");
    (void)RegDeleteValueW(key, L"NoRepair");
    (void)RegDeleteValueW(key, L"RequiresElevation");
    RegCloseKey(key);
    code = RegDeleteKeyW(HKEY_CURRENT_USER, path);
    if (code != ERROR_SUCCESS && code != ERROR_FILE_NOT_FOUND &&
        code != ERROR_PATH_NOT_FOUND) {
        si_error(error, error_cap, L"Не удалось удалить %ls (код %ld).", path,
                 (long)code);
        return FALSE;
    }
    return TRUE;
}

/* Human readable diagnostic of a failed engine call. */
static void si_reg_message(const RegResult *result, const wchar_t *path,
                           wchar_t *error, size_t cap)
{
    if (result->message[0] != L'\0') {
        if (result->line_number > 0) {
            si_error(error, cap, L"%ls (строка %u): %ls", path,
                     result->line_number, result->message);
        } else {
            si_error(error, cap, L"%ls: %ls", path, result->message);
        }
        return;
    }
    si_error(error, cap, L"%ls: %ls", path, reg_status_name(result->status));
}

SiRegOutcome si_registry_apply_file(const wchar_t *path,
                                    const wchar_t *base_dir, BOOL admin_only,
                                    wchar_t *error, size_t error_cap)
{
    unsigned char *data;
    size_t size = 0;
    RegOptions options;
    RegResult result;
    RegPlan *plan = NULL;
    RegStatus status;
    RegPart part;
    SiRegOutcome outcome = SI_REG_FAILED;

    if (error != NULL && error_cap > 0) {
        error[0] = L'\0';
    }
    if (path == NULL || path[0] == L'\0') {
        si_error(error, error_cap, L"Реестр: не задан .reg файл.");
        return SI_REG_FAILED;
    }
    data = si_read_whole_file(path, &size);
    if (data == NULL || size == 0) {
        free(data);
        si_error(error, error_cap, L"Не удалось прочитать %ls.", path);
        return SI_REG_FAILED;
    }
    reg_options_init(&options);
    options.base_dir = (base_dir != NULL && base_dir[0] != L'\0') ? base_dir
                                                                  : NULL;
    options.expand_env = TRUE;
    options.lenient = TRUE;
    reg_result_init(&result);
    status = reg_plan_parse(data, size, &options, &plan, &result);
    if (status != REG_OK || plan == NULL) {
        si_reg_message(&result, path, error, error_cap);
        reg_plan_free(plan);
        free(data);
        return SI_REG_FAILED;
    }

    /*
     * A file that mixes HKCU and HKLM is applied in the two passes of the
     * Python core: the user part here and the machine part in an elevated
     * copy (the caller decides what to do with SI_REG_NEEDS_ADMIN).  An
     * already elevated process writes everything in one go.
     */
    if (admin_only) {
        part = REG_PART_ADMIN;
    } else if (reg_plan_needs_admin(plan) && !reg_is_admin()) {
        part = REG_PART_USER;
    } else {
        part = REG_PART_ALL;
    }
    reg_result_init(&result);
    status = reg_plan_apply_part(plan, part, &options, &result);
    if (status == REG_OK) {
        outcome = (part == REG_PART_USER) ? SI_REG_NEEDS_ADMIN
                                          : SI_REG_APPLIED;
    } else {
        si_reg_message(&result, path, error, error_cap);
        outcome = SI_REG_FAILED;
    }
    reg_plan_free(plan);
    free(data);
    return outcome;
}


SiRegOutcome si_registry_apply_file_elevated(const wchar_t *setup_exe,
                                             const wchar_t *path,
                                             const wchar_t *base_dir,
                                             wchar_t *error,
                                             size_t error_cap)
{
    wchar_t parameters[CFG_PATH_CAP * 2 + 64];
    RegResult result;
    RegStatus status;
    DWORD exit_code = 0;

    if (error != NULL && error_cap > 0) {
        error[0] = L'\0';
    }
    if (setup_exe == NULL || setup_exe[0] == L'\0' || path == NULL ||
        path[0] == L'\0') {
        si_error(error, error_cap, L"Реестр: не задан setup.exe или .reg файл.");
        return SI_REG_FAILED;
    }
    if (swprintf(parameters, sizeof parameters / sizeof parameters[0],
                 L"--apply-reg \"%ls\" --apply-base \"%ls\"", path,
                 (base_dir != NULL) ? base_dir : L"") < 0) {
        si_error(error, error_cap, L"Реестр: слишком длинная команда для %ls.",
                 path);
        return SI_REG_FAILED;
    }
    reg_result_init(&result);
    status = reg_run_elevated_and_wait(setup_exe, parameters, &exit_code,
                                       &result);
    if (status != REG_OK) {
        if (result.message[0] != L'\0') {
            si_error(error, error_cap, L"%ls: %ls", path, result.message);
        } else {
            si_error(error, error_cap, L"%ls: %ls", path,
                     reg_status_name(status));
        }
        return SI_REG_FAILED;
    }
    if (exit_code != 0) {
        si_error(error, error_cap,
                 L"Администратор не смог применить %ls (код %lu).", path,
                 (unsigned long)exit_code);
        return SI_REG_FAILED;
    }
    return SI_REG_APPLIED;
}

/* Deletes the values set by `plan` and then the keys it created. */
static void si_reg_undo_plan(const RegPlan *plan)
{
    size_t i;

    for (i = plan->op_count; i > 0; --i) {
        const RegOperation *op = &plan->ops[i - 1];
        HKEY key = NULL;

        if (op->kind != REG_OP_SET_VALUE) {
            continue;
        }
        if (RegOpenKeyExW(wrc_root_handle(op->root), op->path, 0, KEY_SET_VALUE,
                          &key) != ERROR_SUCCESS) {
            continue;                /* the key is gone; nothing to undo */
        }
        (void)RegDeleteValueW(key, op->name);
        RegCloseKey(key);
    }
    /* Reverse file order puts child keys before their parents in practice;
     * a key that is still in use is simply left behind (best effort). */
    for (i = plan->op_count; i > 0; --i) {
        const RegOperation *op = &plan->ops[i - 1];

        if (op->kind != REG_OP_CREATE_KEY) {
            continue;
        }
        (void)RegDeleteKeyW(wrc_root_handle(op->root), op->path);
    }
}

void si_registry_cleanup(const InstallManifest *record)
{
    size_t i;

    if (record == NULL) {
        return;
    }
    for (i = record->reg_file_count; i > 0; --i) {
        const ManifestRegFile *file = &record->reg_files[i - 1];
        RegOptions options;
        RegResult result;
        RegPlan *plan = NULL;

        if (file->data == NULL || file->size == 0) {
            continue;
        }
        reg_options_init(&options);
        options.base_dir = (record->install_dir[0] != L'\0')
                               ? record->install_dir
                               : NULL;
        options.expand_env = TRUE;
        options.lenient = TRUE;
        reg_result_init(&result);
        if (reg_plan_parse(file->data, file->size, &options, &plan, &result) !=
                REG_OK ||
            plan == NULL) {
            reg_plan_free(plan);
            continue;
        }
        si_reg_undo_plan(plan);
        reg_plan_free(plan);
    }
}
