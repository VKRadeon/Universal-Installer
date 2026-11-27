/*
 * si_shortcut.c - .lnk creation/deletion and program launching.
 *
 * A shortcut is written through IShellLinkW + IPersistFile, which is the only
 * supported way to produce a shell link: Explorer reads the resulting file
 * exactly like one it created itself (overlay icon, "Run as administrator"
 * flag, target resolution).  COM is initialised per call with the
 * apartment-threaded model and released again, so the module can be used from
 * the wizard's worker thread and from the uninstaller without extra setup.
 *
 * Shortcut locations:
 *   desktop     <user desktop>\<Name>.lnk
 *   start menu  <user Start Menu>\Programs\<AppName>\<Name>.lnk
 *
 * The Start Menu folder is created on demand and its path is stored in
 * uninstall.dat (StartMenuDir=) so the uninstaller can remove the folder once
 * it is empty again.
 */

#include "si_internal.h"

#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <stdio.h>
#include <wchar.h>

BOOL si_shortcut_create(const SiShortcutSpec *spec, wchar_t *error,
                        size_t error_cap)
{
    IShellLinkW *link = NULL;
    IPersistFile *file = NULL;
    HRESULT hr;
    BOOL com_initialized = FALSE;
    BOOL ok = FALSE;
    wchar_t folder[CFG_PATH_CAP];
    wchar_t *cut;

    if (spec == NULL || spec->link_path == NULL || spec->target == NULL ||
        spec->link_path[0] == L'\0' || spec->target[0] == L'\0') {
        si_error(error, error_cap, L"Ярлык: не задан путь или цель.");
        return FALSE;
    }
    /* The folder may be missing (a fresh profile has no Start Menu folder). */
    (void)lstrcpynW(folder, spec->link_path, CFG_PATH_CAP);
    cut = wcsrchr(folder, L'\\');
    if (cut != NULL && cut != folder) {
        *cut = L'\0';
        (void)si_ensure_directory(folder);
    }

    hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (SUCCEEDED(hr)) {
        com_initialized = TRUE;
    } else if (hr != RPC_E_CHANGED_MODE) {
        si_error(error, error_cap, L"Ярлык %ls: COM не доступен (0x%08lX).",
                 spec->link_path, (unsigned long)hr);
        return FALSE;
    }

    hr = CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER,
                          &IID_IShellLinkW, (void **)&link);
    if (FAILED(hr) || link == NULL) {
        si_error(error, error_cap,
                 L"Ярлык %ls: IShellLink недоступен (0x%08lX).",
                 spec->link_path, (unsigned long)hr);
        goto done;
    }
    (void)link->lpVtbl->SetPath(link, spec->target);
    (void)link->lpVtbl->SetArguments(
        link, (spec->arguments != NULL) ? spec->arguments : L"");
    if (spec->work_dir != NULL && spec->work_dir[0] != L'\0') {
        (void)link->lpVtbl->SetWorkingDirectory(link, spec->work_dir);
    }
    if (spec->description != NULL && spec->description[0] != L'\0') {
        (void)link->lpVtbl->SetDescription(link, spec->description);
    }
    (void)link->lpVtbl->SetIconLocation(
        link, (spec->icon != NULL && spec->icon[0] != L'\0') ? spec->icon
                                                             : spec->target,
        0);

    hr = link->lpVtbl->QueryInterface(link, &IID_IPersistFile, (void **)&file);
    if (FAILED(hr) || file == NULL) {
        si_error(error, error_cap,
                 L"Ярлык %ls: IPersistFile недоступен (0x%08lX).",
                 spec->link_path, (unsigned long)hr);
        goto done;
    }
    hr = file->lpVtbl->Save(file, spec->link_path, TRUE);
    if (FAILED(hr)) {
        si_error(error, error_cap,
                 L"Не удалось сохранить ярлык %ls (0x%08lX).",
                 spec->link_path, (unsigned long)hr);
        goto done;
    }
    ok = TRUE;

done:
    if (file != NULL) {
        file->lpVtbl->Release(file);
    }
    if (link != NULL) {
        link->lpVtbl->Release(link);
    }
    if (com_initialized) {
        CoUninitialize();
    }
    return ok;
}

BOOL si_shortcut_delete(const wchar_t *path)
{
    return si_remove_file(path);
}

/* File name for one shortcut: sanitized Name, application name as fallback. */
static void si_shortcut_file_name(const CfgShortcut *shortcut,
                                  const wchar_t *app_name, wchar_t *dest,
                                  size_t cap)
{
    wchar_t raw[CFG_NAME_CAP];

    if (shortcut->name[0] != L'\0') {
        (void)lstrcpynW(raw, shortcut->name, CFG_NAME_CAP);
    } else {
        (void)lstrcpynW(raw, app_name, CFG_NAME_CAP);
    }
    si_sanitize_name(raw, dest, cap);
}

/* One shortcut in one location; records the created .lnk in `record`. */
static BOOL si_shortcut_install(const CfgShortcut *shortcut,
                                const wchar_t *install_dir,
                                const wchar_t *app_name,
                                const wchar_t *folder, BOOL *failed,
                                InstallManifest *record, wchar_t *error,
                                size_t error_cap)
{
    SiShortcutSpec spec;
    wchar_t target[CFG_PATH_CAP];
    wchar_t icon[CFG_PATH_CAP];
    wchar_t work_dir[CFG_PATH_CAP];
    wchar_t link[CFG_PATH_CAP];
    wchar_t name[CFG_NAME_CAP];
    wchar_t message[CFG_TEXT_CAP];
    size_t used;

    if (shortcut->target[0] == L'\0') {
        return FALSE;                /* nothing to point at */
    }
    if (!si_path_from_install_dir(target, CFG_PATH_CAP, install_dir,
                                  shortcut->target)) {
        si_error(error, error_cap, L"Ярлык: слишком длинный путь к %ls.",
                 shortcut->target);
        *failed = TRUE;
        return FALSE;
    }
    icon[0] = L'\0';
    if (shortcut->icon[0] != L'\0') {
        (void)si_path_from_install_dir(icon, CFG_PATH_CAP, install_dir,
                                       shortcut->icon);
    }
    si_path_work_dir(work_dir, CFG_PATH_CAP, install_dir, shortcut->target,
                     shortcut->work_dir);
    si_shortcut_file_name(shortcut, app_name, name, CFG_NAME_CAP);
    if (!si_path_join(link, CFG_PATH_CAP, folder, name)) {
        si_error(error, error_cap, L"Ярлык %ls: слишком длинный путь.", name);
        *failed = TRUE;
        return FALSE;
    }
    used = wcslen(link);
    if (used + 4 >= CFG_PATH_CAP ||
        swprintf(link + used, CFG_PATH_CAP - used, L".lnk") < 0) {
        si_error(error, error_cap, L"Ярлык %ls: слишком длинный путь.", name);
        *failed = TRUE;
        return FALSE;
    }

    ZeroMemory(&spec, sizeof spec);
    spec.link_path = link;
    spec.target = target;
    spec.arguments = shortcut->args;
    spec.icon = icon;
    spec.work_dir = work_dir;
    spec.description = shortcut->description;
    message[0] = L'\0';
    if (!si_shortcut_create(&spec, message, CFG_TEXT_CAP)) {
        if (!*failed) {
            si_error(error, error_cap, L"%ls", message);
        }
        *failed = TRUE;
        return FALSE;
    }
    if (record != NULL) {
        (void)manifest_add_shortcut(record, link);
    }
    return TRUE;
}
BOOL si_create_shortcuts(const CfgManifest *config, const wchar_t *install_dir,
                         InstallManifest *record, wchar_t *error,
                         size_t error_cap)
{
    wchar_t desktop[CFG_PATH_CAP];
    wchar_t start[CFG_PATH_CAP];
    wchar_t folder[CFG_PATH_CAP];
    wchar_t folder_name[CFG_NAME_CAP];
    const wchar_t *app_name;
    BOOL have_desktop;
    BOOL have_start = FALSE;
    BOOL failed = FALSE;
    size_t i;

    if (error != NULL && error_cap > 0) {
        error[0] = L'\0';
    }
    if (config == NULL || install_dir == NULL || install_dir[0] == L'\0' ||
        config->shortcut_count == 0) {
        return TRUE;                 /* nothing to do */
    }
    app_name = config->general.app_name;
    if (record != NULL && record->app_name[0] != L'\0') {
        app_name = record->app_name;
    }
    desktop[0] = L'\0';
    start[0] = L'\0';
    have_desktop = si_desktop_dir(desktop, CFG_PATH_CAP);
    if (si_start_menu_programs_dir(start, CFG_PATH_CAP)) {
        /* All shortcuts of the application live in one Start Menu folder. */
        si_sanitize_name(app_name, folder_name, CFG_NAME_CAP);
        if (folder_name[0] == L'\0') {
            (void)lstrcpynW(folder_name, L"Application", CFG_NAME_CAP);
        }
        if (si_path_join(folder, CFG_PATH_CAP, start, folder_name)) {
            have_start = TRUE;
            if (record != NULL && record->start_menu_dir[0] == L'\0') {
                (void)lstrcpynW(record->start_menu_dir, folder, CFG_PATH_CAP);
            }
        }
    }

    for (i = 0; i < config->shortcut_count; ++i) {
        const CfgShortcut *shortcut = &config->shortcuts[i];

        /* desktop/start_menu already combine the [Shortcut.N] keys with the
         * global CreateDesktopShortcut / CreateStartMenuShortcut choice. */
        if (shortcut->desktop) {
            if (!have_desktop) {
                if (!failed) {
                    si_error(error, error_cap,
                             L"Рабочий стол недоступен: ярлык %ls не создан.",
                             shortcut->name);
                }
                failed = TRUE;
            } else {
                (void)si_shortcut_install(shortcut, install_dir, app_name,
                                          desktop, &failed, record, error,
                                          error_cap);
            }
        }
        if (shortcut->start_menu) {
            if (!have_start) {
                if (!failed) {
                    si_error(error, error_cap,
                             L"Главное меню недоступно: ярлык %ls не создан.",
                             shortcut->name);
                }
                failed = TRUE;
            } else {
                (void)si_shortcut_install(shortcut, install_dir, app_name,
                                          folder, &failed, record, error,
                                          error_cap);
            }
        }
    }
    return !failed;
}

void si_remove_shortcuts(const InstallManifest *record)
{
    size_t i;

    if (record == NULL) {
        return;
    }
    for (i = record->shortcut_count; i > 0; --i) {
        (void)si_shortcut_delete(record->shortcuts[i - 1]);
    }
    /* The folder is ours alone; a failing (non-empty) removal is harmless. */
    if (record->start_menu_dir[0] != L'\0') {
        (void)RemoveDirectoryW(record->start_menu_dir);
    }
}

BOOL si_launch(const wchar_t *exe, const wchar_t *arguments,
               const wchar_t *work_dir, BOOL wait, DWORD *exit_code,
               wchar_t *error, size_t error_cap)
{
    SHELLEXECUTEINFOW info;
    BOOL ok;

    if (exit_code != NULL) {
        *exit_code = 0;
    }
    if (exe == NULL || exe[0] == L'\0') {
        si_error(error, error_cap, L"Запуск: не задан файл.");
        return FALSE;
    }
    if (!si_file_exists(exe)) {
        si_error(error, error_cap, L"Запуск: файл не найден: %ls", exe);
        return FALSE;
    }
    ZeroMemory(&info, sizeof info);
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    info.lpVerb = L"open";
    info.lpFile = exe;
    info.lpParameters =
        (arguments != NULL && arguments[0] != L'\0') ? arguments : NULL;
    info.lpDirectory = (work_dir != NULL && work_dir[0] != L'\0') ? work_dir
                                                                 : NULL;
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info)) {
        DWORD last_error = GetLastError();

        if (last_error == ERROR_CANCELLED) {
            si_error(error, error_cap, L"Запуск %ls отменён пользователем.",
                     exe);
        } else {
            si_error(error, error_cap, L"Не удалось запустить %ls (код %lu).",
                     exe, (unsigned long)last_error);
        }
        return FALSE;
    }
    if (info.hProcess == NULL) {
        return TRUE;                 /* a DDE/COM handler, nothing to wait */
    }
    ok = TRUE;
    if (wait) {
        if (WaitForSingleObject(info.hProcess, INFINITE) != WAIT_OBJECT_0) {
            si_error(error, error_cap, L"Ожидание %ls прервано.", exe);
            ok = FALSE;
        } else if (exit_code != NULL) {
            DWORD code = 0;

            if (GetExitCodeProcess(info.hProcess, &code)) {
                *exit_code = code;
            }
        }
    }
    CloseHandle(info.hProcess);
    return ok;
}

