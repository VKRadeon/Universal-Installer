/*
 * si_uninstall.c - unins000.exe --uninstall.
 *
 * The wizard copies setup.exe next to the application as unins000.exe and
 * writes uninstall.dat (the InstallManifest) into the same folder.  Running
 * "unins000.exe --uninstall" therefore executes this translation unit against
 * the record of the installation:
 *
 *   confirm -> remove the Add/Remove entry -> undo the .reg files ->
 *   delete shortcuts -> delete files and folders -> delete uninstall.dat ->
 *   hand unins000.exe over to a detached cmd.exe that removes the file, then
 *   prunes the now empty installation folder after this process has exited.
 *
 * A running executable cannot delete its own image, and a process that keeps
 * its current directory inside the installation folder keeps that folder busy
 * as well.  The cleanup helper is therefore started on the last line of
 * wWinMain(), with %TEMP% as its working directory, so the folder is gone by
 * the time the user looks at it and a folder that still holds user files is
 * left alone.
 *
 * When uninstall.dat says NeedsAdmin=1 (a .reg file wrote to HKLM/HKU/HKCC)
 * the process restarts itself elevated with "--uninstall --quiet" and waits
 * for that copy: undoing machine-wide values needs the same rights that wrote
 * them.  The marker "--uninstall-elevated" on the command line stops the
 * elevated copy from trying to elevate a second time.
 *
 * Everything is best effort: a file that cannot be deleted is reported, the
 * remaining items are still removed, and the caller gets SI_UNINSTALL_FAILED
 * with the first problem in `error`.
 */

#include "si_internal.h"

#include <shellapi.h>
#include <shlobj.h>

#include "win_reg_core.h"

#include <stdio.h>
#include <wchar.h>

/* Exit codes of unins000.exe --uninstall, mirrored by ui_app/main.c. */
#define SI_EXIT_COMPLETED 0
#define SI_EXIT_CANCELLED 1
#define SI_EXIT_FAILED 2

typedef struct SiUninstallText {
    const wchar_t *title;
    const wchar_t *confirm;   /* %ls = application, %ls = install folder  */
    const wchar_t *done;      /* %ls = application                       */
    const wchar_t *missing;   /* %ls = manifest path                     */
    const wchar_t *partial;   /* %ls = first error message               */
} SiUninstallText;

static const SiUninstallText SI_TEXT_RU = {
    L"Удаление программы",
    L"Удалить «%ls» и все файлы приложения?\n\nПапка установки: %ls",
    L"«%ls» успешно удалён.",
    L"Не удалось прочитать запись об установке:\n%ls",
    L"Удаление завершено с ошибками:\n%ls"
};

static const SiUninstallText SI_TEXT_EN = {
    L"Uninstall",
    L"Remove \"%ls\" and all of its files?\n\nInstallation folder: %ls",
    L"\"%ls\" was removed successfully.",
    L"Cannot read the installation record:\n%ls",
    L"The uninstall finished with errors:\n%ls"
};

/* Remembers the first problem: later steps must not hide it. */
static void si_note(wchar_t *error, size_t cap, const wchar_t *message)
{
    if (error == NULL || cap == 0 || message == NULL || message[0] == L'\0') {
        return;
    }
    if (error[0] != L'\0') {
        return;
    }
    (void)lstrcpynW(error, message, cap);
}

/* "finished with errors" box; shared by the direct and the elevated flow. */
static void si_show_problem(const SiUninstallText *text, const wchar_t *error)
{
    wchar_t box[CFG_TEXT_CAP * 2];

    (void)swprintf(box, sizeof box / sizeof box[0], text->partial,
                   (error != NULL && error[0] != L'\0') ? error : L"\u2014");
    (void)MessageBoxW(NULL, box, text->title,
                      MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
}

/* TRUE when this process was started by our own elevated restart. */
static BOOL si_is_elevated_child(void)
{
    const wchar_t *command_line = GetCommandLineW();

    return command_line != NULL &&
           wcsstr(command_line, L"--uninstall-elevated") != NULL;
}

/* Full path of the running executable; FALSE (with message) on failure. */
static BOOL si_self_path(wchar_t *dest, size_t cap, wchar_t *error,
                         size_t error_cap)
{
    DWORD length = GetModuleFileNameW(NULL, dest, (DWORD)cap);

    if (length == 0 || length >= (DWORD)cap) {
        si_error(error, error_cap,
                 L"Не удалось определить путь к программе удаления.");
        return FALSE;
    }
    return TRUE;
}

BOOL si_stage_self_exe(wchar_t *dest, size_t cap, wchar_t *error,
                       size_t error_cap)
{
    wchar_t self[CFG_PATH_CAP];
    wchar_t temp_dir[CFG_PATH_CAP];
    wchar_t leaf[64];
    DWORD length;
    DWORD temp_length;
    int written;

    if (error != NULL && error_cap > 0) {
        error[0] = L'\0';
    }
    if (dest == NULL || cap == 0) {
        si_error(error, error_cap, L"Копирование: неверный аргумент.");
        return FALSE;
    }
    dest[0] = L'\0';
    length = GetModuleFileNameW(NULL, self,
                                (DWORD)(sizeof self / sizeof self[0]));
    if (length == 0 || length >= (DWORD)(sizeof self / sizeof self[0])) {
        si_error(error, error_cap,
                 L"Не удалось определить путь к программе установки.");
        return FALSE;
    }
    temp_length = GetTempPathW((DWORD)(sizeof temp_dir / sizeof temp_dir[0]),
                               temp_dir);
    if (temp_length == 0 ||
        temp_length >= (DWORD)(sizeof temp_dir / sizeof temp_dir[0])) {
        si_error(error, error_cap, L"Не удалось определить папку %TEMP%.");
        return FALSE;
    }
    written = swprintf(leaf, sizeof leaf / sizeof leaf[0],
                       L"setup_stage_%lu.exe",
                       (unsigned long)GetCurrentProcessId());
    if (written <= 0) {
        si_error(error, error_cap,
                 L"Слишком длинное имя временной копии установщика.");
        return FALSE;
    }
    if (!si_path_join(dest, cap, temp_dir, leaf)) {
        dest[0] = L'\0';
        si_error(error, error_cap,
                 L"Слишком длинный путь для временной копии установщика.");
        return FALSE;
    }
    if (!si_copy_file(self, dest, error, error_cap)) {
        dest[0] = L'\0';
        return FALSE;
    }
    return TRUE;
}

void si_stage_discard(const wchar_t *path)
{
    if (path == NULL || path[0] == L'\0') {
        return;
    }
    (void)si_remove_file(path);
}


BOOL si_install_uninstaller(const wchar_t *source_exe,
                            const wchar_t *install_dir, wchar_t *out_path,
                            size_t out_cap, wchar_t *error, size_t error_cap)
{
    wchar_t dest[CFG_PATH_CAP];

    if (error != NULL && error_cap > 0) {
        error[0] = L'\0';
    }
    if (source_exe == NULL || source_exe[0] == L'\0' || install_dir == NULL ||
        install_dir[0] == L'\0') {
        si_error(error, error_cap, L"Программа удаления: не задан путь.");
        return FALSE;
    }
    if (!si_path_join(dest, CFG_PATH_CAP, install_dir, SI_UNINSTALLER_NAME)) {
        si_error(error, error_cap,
                 L"Программа удаления: слишком длинный путь к %ls.",
                 install_dir);
        return FALSE;
    }
    if (out_path != NULL && out_cap > 0) {
        out_path[0] = L'\0';
    }
    /* setup.exe already *is* the uninstaller (started from the folder). */
    if (_wcsicmp(source_exe, dest) != 0) {
        if (!si_copy_file(source_exe, dest, error, error_cap)) {
            return FALSE;
        }
    }
    if (out_path != NULL && out_cap > 0) {
        (void)lstrcpynW(out_path, dest, (int)out_cap);
    }
    return TRUE;
}

/*
 * Paths remembered by si_uninstall_schedule_cleanup().  They live in this
 * translation unit (and therefore in this process) only: the helper itself is
 * started by wWinMain() after every dialog has been closed.
 */
static wchar_t g_cleanup_exe[CFG_PATH_CAP];
static wchar_t g_cleanup_dir[CFG_PATH_CAP];

/*
 * Starts a detached, windowless cmd.exe that deletes `file` after a short pause
 * and then removes `folder` bottom-up, one empty directory at a time:
 *
 *   cmd.exe /d /c ping 127.0.0.1 -n 3 >nul & del /f /q "<file>" &
 *       (for /f "delims=" %d in ('dir /ad /b /s "<folder>" 2^>nul ^| sort /r')
 *           do rd "%d" 2>nul) &
 *       rd "<folder>" 2>nul
 *
 * A running image cannot delete itself, so the deletion has to come from another
 * process; ping is the "sleep" that exists on every Windows version (cmd.exe has
 * no built-in wait).  CREATE_NO_WINDOW keeps the console from flashing.  The
 * child runs with %TEMP% as its current directory: a working directory inside
 * the installation folder is a reference to that folder and would make the
 * final rd fail.  The parentheses around for make sure that rd of the folder
 * also runs when the folder has no subdirectories at all.  `sort /r` removes the
 * deepest directories first and rd without /s only ever removes empty
 * directories, so files the user added are kept.
 * FALSE when the helper could not be started at all.
 */
static BOOL si_schedule_delete(const wchar_t *file, const wchar_t *folder)
{
    wchar_t comspec[CFG_PATH_CAP];
    wchar_t command[CFG_PATH_CAP * 3];
    wchar_t temp_dir[CFG_PATH_CAP];
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    DWORD temp_len;
    int used;

    if (file == NULL || file[0] == L'\0') {
        return FALSE;
    }
    if (GetEnvironmentVariableW(L"COMSPEC", comspec, CFG_PATH_CAP) == 0) {
        (void)lstrcpynW(comspec, L"cmd.exe", CFG_PATH_CAP);
    }
    temp_len = GetTempPathW(CFG_PATH_CAP, temp_dir);
    if (temp_len == 0 || temp_len >= CFG_PATH_CAP) {
        return FALSE;
    }
    if (folder != NULL && folder[0] != L'\0') {
        used = swprintf(command, sizeof command / sizeof command[0],
                        L"/d /c ping 127.0.0.1 -n 3 >nul & del /f /q \"%ls\" & "
                        L"(for /f \"delims=\" %%d in ('dir /ad /b /s \"%ls\" "
                        L"2^>nul ^| sort /r') do rd \"%%d\" 2>nul) & "
                        L"rd \"%ls\" 2>nul",
                        file, folder, folder);
    } else {
        used = swprintf(command, sizeof command / sizeof command[0],
                        L"/d /c ping 127.0.0.1 -n 3 >nul & del /f /q \"%ls\"",
                        file);
    }
    if (used < 0) {
        return FALSE;
    }

    ZeroMemory(&startup, sizeof startup);
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    ZeroMemory(&process, sizeof process);
    if (!CreateProcessW(comspec, command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, temp_dir, &startup, &process)) {
        return FALSE;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return TRUE;
}

/*
 * Remembers <install_dir>\unins000.exe and the installation folder.  The actual
 * cmd.exe is started by si_uninstall_schedule_cleanup() from the end of
 * wWinMain(), i.e. after the "removed successfully" box has been closed.
 */
static void si_uninstall_pending_cleanup(const wchar_t *install_dir)
{
    g_cleanup_exe[0] = L'\0';
    g_cleanup_dir[0] = L'\0';
    if (install_dir == NULL || install_dir[0] == L'\0') {
        return;
    }
    if (!si_path_join(g_cleanup_exe, CFG_PATH_CAP, install_dir,
                      SI_UNINSTALLER_NAME)) {
        g_cleanup_exe[0] = L'\0';
        return;
    }
    (void)lstrcpynW(g_cleanup_dir, install_dir, CFG_PATH_CAP);
}

BOOL si_uninstall_schedule_cleanup(void)
{
    BOOL started;

    if (g_cleanup_exe[0] == L'\0') {
        return TRUE;                 /* nothing to remove / not an uninstall */
    }
    started = si_schedule_delete(g_cleanup_exe,
                                 (g_cleanup_dir[0] != L'\0') ? g_cleanup_dir
                                                            : NULL);
    /* A second call must not start a second helper. */
    g_cleanup_exe[0] = L'\0';
    g_cleanup_dir[0] = L'\0';
    return started;
}

/*
 * TRUE when `file` is the running uninstaller itself.  `self` can be empty when
 * GetModuleFileNameW() failed, so the conventional
 * <install_dir>\unins000.exe is compared as well: deleting the own image from
 * inside this process always fails and must never turn into an entry in the
 * error list ("finished with errors" after a normal uninstall).
 */
static BOOL si_is_own_image(const wchar_t *file, const wchar_t *self,
                            const wchar_t *install_dir)
{
    wchar_t conventional[CFG_PATH_CAP];

    if (file == NULL || file[0] == L'\0') {
        return FALSE;
    }
    if (self != NULL && self[0] != L'\0' && _wcsicmp(file, self) == 0) {
        return TRUE;
    }
    if (install_dir == NULL || install_dir[0] == L'\0' ||
        !si_path_join(conventional, CFG_PATH_CAP, install_dir,
                      SI_UNINSTALLER_NAME)) {
        return FALSE;
    }
    return _wcsicmp(file, conventional) == 0;
}


/* Confirm -> elevate -> remove.  See the file comment for the order. */
SiUninstallResult si_uninstall_run(const wchar_t *manifest_path, BOOL quiet,
                                   wchar_t *error, size_t error_cap)
{
    InstallManifest record;
    const SiUninstallText *text;
    wchar_t message[CFG_TEXT_CAP];
    wchar_t box[CFG_TEXT_CAP * 2];
    wchar_t self[CFG_PATH_CAP];
    SiUninstallResult outcome = SI_UNINSTALL_COMPLETED;
    size_t i;

    if (error != NULL && error_cap > 0) {
        error[0] = L'\0';
    }
    if (manifest_path == NULL || manifest_path[0] == L'\0') {
        si_error(error, error_cap, L"Удаление: не задан файл uninstall.dat.");
        return SI_UNINSTALL_FAILED;
    }
    manifest_init(&record);
    message[0] = L'\0';
    if (!manifest_read(manifest_path, &record, message, CFG_TEXT_CAP)) {
        CfgLanguage guess = si_resolve_language(CFG_LANG_AUTO);

        text = (guess == CFG_LANG_EN) ? &SI_TEXT_EN : &SI_TEXT_RU;
        (void)swprintf(box, sizeof box / sizeof box[0], text->missing,
                       (message[0] != L'\0') ? message : manifest_path);
        if (!quiet) {
            (void)MessageBoxW(NULL, box, text->title,
                              MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
        }
        si_note(error, error_cap,
                (message[0] != L'\0') ? message : manifest_path);
        manifest_free(&record);
        return SI_UNINSTALL_FAILED;
    }
    text = (si_resolve_language(record.language) == CFG_LANG_EN) ? &SI_TEXT_EN
                                                                : &SI_TEXT_RU;

    if (!quiet) {
        (void)swprintf(box, sizeof box / sizeof box[0], text->confirm,
                       record.app_name, record.install_dir);
        if (MessageBoxW(NULL, box,
                        (record.app_name[0] != L'\0') ? record.app_name
                                                      : text->title,
                        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2 |
                            MB_SETFOREGROUND) != IDYES) {
            manifest_free(&record);
            return SI_UNINSTALL_CANCELLED;
        }
    }

    /*
     * Machine-wide values were written by an elevated copy, so they can only
     * be undone by one.  The restarted process finishes the job and reports
     * its exit code back through the process handle.
     */
    if (record.needs_admin && !reg_is_admin() && !si_is_elevated_child()) {
        wchar_t parameters[CFG_PATH_CAP + 64];
        RegResult result;
        RegStatus status;
        DWORD child_code = 0;

        if (!si_self_path(self, CFG_PATH_CAP, error, error_cap)) {
            manifest_free(&record);
            return SI_UNINSTALL_FAILED;
        }
        if (swprintf(parameters, sizeof parameters / sizeof parameters[0],
                     L"--uninstall --quiet --uninstall-elevated \"%ls\"",
                     manifest_path) < 0) {
            si_error(error, error_cap,
                     L"Удаление: слишком длинный путь к uninstall.dat.");
            manifest_free(&record);
            return SI_UNINSTALL_FAILED;
        }
        reg_result_init(&result);
        status = reg_run_elevated_and_wait(self, parameters, &child_code,
                                           &result);
        manifest_free(&record);
        if (status != REG_OK) {
            si_error(error, error_cap, L"%ls",
                     (result.message[0] != L'\0') ? result.message
                                                  : reg_status_name(status));
            if (!quiet) {
                si_show_problem(text, error);
            }
            return SI_UNINSTALL_FAILED;
        }
        if (child_code == SI_EXIT_CANCELLED) {
            return SI_UNINSTALL_CANCELLED;
        }
        if (child_code != SI_EXIT_COMPLETED) {
            si_error(error, error_cap,
                     L"Программа удаления завершилась с ошибкой (код %lu).",
                     (unsigned long)child_code);
            if (!quiet) {
                si_show_problem(text, error);
            }
            return SI_UNINSTALL_FAILED;
        }
        return SI_UNINSTALL_COMPLETED;
    }


    /* 1. the "Programs and Features" entry */
    message[0] = L'\0';
    if (!si_uninstall_entry_remove(record.app_name, message, CFG_TEXT_CAP)) {
        si_note(error, error_cap, message);
        outcome = SI_UNINSTALL_FAILED;
    }

    /* 2. the values added by the .reg payloads (best effort) */
    si_registry_cleanup(&record);

    /* 3. shortcuts and the Start Menu folder they lived in */
    si_remove_shortcuts(&record);

    /* 4. the installed files, newest first, then the folders.  The running
     *    uninstaller itself is handled in step 5. */
    if (!si_self_path(self, CFG_PATH_CAP, message, CFG_TEXT_CAP)) {
        self[0] = L'\0';
    }
    for (i = record.file_count; i > 0; --i) {
        const wchar_t *file = record.files[i - 1];

        /*
         * The running image is deleted by the detached helper at process exit;
         * it is not an error and therefore never reaches `error`.
         */
        if (si_is_own_image(file, self, record.install_dir)) {
            continue;
        }
        if (!si_remove_file(file)) {
            (void)swprintf(message, CFG_TEXT_CAP, L"Не удалось удалить %ls.",
                           file);
            si_note(error, error_cap, message);
            outcome = SI_UNINSTALL_FAILED;
        }
    }
    for (i = record.dir_count; i > 0; --i) {
        (void)RemoveDirectoryW(record.dirs[i - 1]);
    }

    /* 5. the record and the running image.  The installation folder itself is
     *    pruned by the detached cmd.exe that wWinMain() starts after this
     *    function has shown its summary: the process, its image and its working
     *    directory cannot be deleted from inside this process.  A folder that
     *    still contains user files is left alone and is not an error. */
    if (!manifest_remove(manifest_path)) {
        (void)swprintf(message, CFG_TEXT_CAP, L"Не удалось удалить %ls.",
                       manifest_path);
        si_note(error, error_cap, message);
        outcome = SI_UNINSTALL_FAILED;
    }
    if (record.install_dir[0] != L'\0') {
        si_uninstall_pending_cleanup(record.install_dir);
    }

    if (!quiet) {
        if (outcome == SI_UNINSTALL_COMPLETED) {
            (void)swprintf(box, sizeof box / sizeof box[0], text->done,
                           record.app_name);
            (void)MessageBoxW(NULL, box, text->title,
                              MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
        } else {
            si_show_problem(text, error);
        }
    }
    manifest_free(&record);
    return outcome;
}
