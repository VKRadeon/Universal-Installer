/*
 * main.c - installer entry point.
 *
 * Order of operations:
 *   0. handle the command line helpers (see the list below);
 *   1. locate the manifest: --ini <path>, then <exe name>.ini next to the
 *      executable (setup.exe -> setup.ini, MySetup.exe -> MySetup.ini), then
 *      installer.ini.  Parse it (config_manifest);
 *   2. pick the UI language (i18n) and apply the localized manifest values;
 *   3. show the optional splash screen (ui_app/splash.c);
 *   4. run the wizard (ui_app/wizard.c) and return its exit code.
 *
 * Command line (all optional, order independent):
 *   --ini <path>
 *       use this manifest instead of the auto-detected one.
 *   --uninstall [<uninstall.dat>] [--quiet]
 *       run the uninstall flow (shell_integration/si_uninstall.c) instead of
 *       the wizard; without a path the record next to the executable is used.
 *       This is the UninstallString / QuietUninstallString of the
 *       "Programs and Features" entry written by the wizard.
 *   --uninstall-elevated
 *       internal marker of the elevated copy that --uninstall starts itself.
 *   --apply-reg <file> [--apply-base <dir>]
 *       internal elevated helper: applies only the HKLM/HKU/HKCC operations of
 *       one .reg file (started by si_registry_apply_file_elevated()).  No UI;
 *       the outcome is reported through the exit code.
 *
 * Exit codes: 0 = installed / uninstalled, 1 = cancelled by the user,
 * 2 = fatal error (manifest missing/invalid, uninstall or the elevated .reg
 * pass failed, the window could not be created).
 */

#include <windows.h>
#include <shellapi.h>

#include <stdio.h>
#include <wchar.h>

#include "config.h"
#include "i18n.h"
#include "manifest.h"
#include "archive_engine.h"
#include "shell_integration.h"
#include "splash.h"
#include "wizard.h"

/* Exit codes, mirroring SiUninstallResult. */
#define INSTALLER_EXIT_OK        0
#define INSTALLER_EXIT_CANCELLED 1
#define INSTALLER_EXIT_FAILED    2

/* Everything the command line can ask for. */
typedef struct InstallerArgs {
    BOOL uninstall;
    BOOL quiet;
    wchar_t ini_path[CFG_PATH_CAP];   /* --ini                          */
    wchar_t reg_file[CFG_PATH_CAP];   /* --apply-reg                    */
    wchar_t base_dir[CFG_PATH_CAP];   /* --apply-base                   */
    wchar_t manifest[CFG_PATH_CAP];   /* optional --uninstall argument  */
} InstallerArgs;

/* Folder of the running executable, including the trailing backslash. */
static void installer_directory(wchar_t *path, size_t capacity)
{
    DWORD length = GetModuleFileNameW(NULL, path, (DWORD)capacity);
    DWORD i;

    if (length == 0 || length >= capacity) {
        path[0] = L'\0';
        return;
    }
    for (i = length; i > 0; --i) {
        if (path[i - 1] == L'\\' || path[i - 1] == L'/') {
            path[i] = L'\0';
            return;
        }
    }
    path[0] = L'\0';   /* no separator: refuse to guess */
}

/*
 * Splits GetCommandLineW() with the same quoting rules Explorer uses, so a
 * "C:\Program Files\..." argument survives.  Unknown arguments are ignored,
 * which keeps setup.exe usable from shortcuts with extra switches.
 */
static void installer_parse_arguments(InstallerArgs *args)
{
    int count = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &count);
    int i;

    ZeroMemory(args, sizeof *args);
    if (argv == NULL) {
        return;
    }
    for (i = 1; i < count; ++i) {
        const wchar_t *argument = argv[i];

        if (_wcsicmp(argument, L"--uninstall") == 0 ||
            _wcsicmp(argument, L"--uninstall-elevated") == 0) {
            args->uninstall = TRUE;
        } else if (_wcsicmp(argument, L"--quiet") == 0) {
            args->quiet = TRUE;
        } else if (_wcsicmp(argument, L"--ini") == 0 && i + 1 < count) {
            (void)lstrcpynW(args->ini_path, argv[++i], CFG_PATH_CAP);
        } else if (_wcsicmp(argument, L"--apply-reg") == 0 && i + 1 < count) {
            (void)lstrcpynW(args->reg_file, argv[++i], CFG_PATH_CAP);
        } else if (_wcsicmp(argument, L"--apply-base") == 0 && i + 1 < count) {
            (void)lstrcpynW(args->base_dir, argv[++i], CFG_PATH_CAP);
        } else if (args->uninstall && args->manifest[0] == L'\0') {
            /* the first non-option argument after --uninstall is the record */
            (void)lstrcpynW(args->manifest, argument, CFG_PATH_CAP);
        }
    }
    LocalFree(argv);
}

/*
 * Manifest lookup: an explicit --ini path, otherwise <exe name>.ini next to the
 * executable (the splash screen uses the same rule for its image), otherwise
 * the generic installer.ini.  The first existing candidate wins, so one folder
 * can hold several installers, each with its own <ExeName>.ini.
 */
static void installer_manifest_path(const wchar_t *directory,
                                    const wchar_t *requested, wchar_t *path,
                                    size_t capacity)
{
    wchar_t exe[MAX_PATH];
    wchar_t *dot = NULL;
    DWORD length;
    DWORD i;

    if (requested != NULL && requested[0] != L'\0') {
        (void)lstrcpynW(path, requested, (int)capacity);
        return;
    }
    length = GetModuleFileNameW(NULL, exe, (DWORD)(sizeof exe / sizeof exe[0]));
    if (length > 0 && length < (DWORD)(sizeof exe / sizeof exe[0])) {
        for (i = 0; i < length; ++i) {
            if (exe[i] == L'\\' || exe[i] == L'/') {
                dot = NULL;
            } else if (exe[i] == L'.') {
                dot = exe + i;
            }
        }
        if (dot != NULL) {
            *dot = L'\0';
        }
        if (swprintf(path, capacity, L"%ls.ini", exe) > 0 &&
            GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) {
            return;
        }
    }
    (void)swprintf(path, capacity, L"%lsinstaller.ini", directory);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, PWSTR command_line,
                    int show_command)
{
    CfgManifest manifest;
    InstallerArgs args;
    wchar_t directory[CFG_PATH_CAP];
    wchar_t ini_path[CFG_PATH_CAP];
    wchar_t error[CFG_TEXT_CAP];
    int result;

    (void)previous;
    (void)command_line;
    (void)show_command;

    installer_directory(directory, CFG_PATH_CAP);
    installer_parse_arguments(&args);

    /*
     * Elevated helper of a mixed .reg file: only the HKLM/HKU/HKCC part is
     * written, the user part was already applied by the caller.  It runs
     * without any UI, so the parent only sees the exit code.
     */
    if (args.reg_file[0] != L'\0') {
        return (si_registry_apply_file(args.reg_file, args.base_dir, TRUE,
                                       NULL, 0) == SI_REG_APPLIED)
                   ? INSTALLER_EXIT_OK
                   : INSTALLER_EXIT_FAILED;
    }

    /* unins000.exe --uninstall: the wizard is not involved at all. */
    if (args.uninstall) {
        if (args.manifest[0] == L'\0') {
            (void)swprintf(args.manifest,
                           sizeof args.manifest / sizeof args.manifest[0],
                           L"%ls%ls", directory, MANIFEST_FILE_NAME);
        }
        error[0] = L'\0';
        result = (int)si_uninstall_run(args.manifest, args.quiet, error,
                                       sizeof error / sizeof error[0]);
        /*
         * The uninstall flow queues the running image and the installation
         * folder.  The detached cmd.exe is started on the single exit path at
         * the end of this function, after the summary box has been closed.
         * The helper is best effort and its self-deletion of unins000.exe is
         * never written to `error`: a normal uninstall stays a success and
         * does not show the "finished with errors" box.
         */
        goto exit;
    }

    installer_manifest_path(directory, args.ini_path, ini_path,
                            sizeof ini_path / sizeof ini_path[0]);
    error[0] = L'\0';

    cfg_manifest_init(&manifest);
    /* Errors of the load itself follow the Windows UI language. */
    (void)i18n_select(manifest.general.language);
    if (!cfg_manifest_load(ini_path, &manifest, error,
                           sizeof error / sizeof error[0])) {
        if (error[0] == L'\0') {
            (void)swprintf(error, sizeof error / sizeof error[0],
                           i18n_text(I18N_LOAD_FAILED), ini_path);
        }
        MessageBoxW(NULL, error, i18n_text(I18N_CAPTION),
                    MB_ICONERROR | MB_OK);
        cfg_manifest_free(&manifest);
        return 2;
    }

    /*
     * [General] Language=auto|ru|en now decides the UI language ("auto" follows
     * the system); the same choice selects AppName_xx / Name_xx / ReadmeFile_xx
     * with a fallback to the untranslated key.
     */
    cfg_manifest_localize(&manifest,
                          (CfgLanguage)i18n_select(manifest.general.language));

    if (manifest.wizard.show_splash) {
        splash_run(manifest.wizard.splash_duration_ms);
    }
    result = wizard_run(instance, &manifest);
    cfg_manifest_free(&manifest);
    /*
     * Drop the UnRAR64.dll copy that was extracted from the embedded resource
     * into %TEMP%.  Every archive_engine call frees its library before
     * returning, so nothing is mapped any more at this point.
     */
    archive_release_embedded_dlls();
exit:
    /*
     * Last action of main(): when the uninstall flow queued the running image
     * and the installation folder, start the detached windowless cmd.exe now.
     * Nothing is queued for a normal installation, so the call is a no-op
     * there, and its outcome never changes the exit code.
     */
    (void)si_uninstall_schedule_cleanup();
    return result;
}
