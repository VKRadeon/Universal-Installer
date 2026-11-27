/*
 * shell_integration.h - everything the installer does *outside* its own
 * installation folder.
 *
 * The wizard unpacks the archives and writes uninstall.dat itself; this module
 * takes care of the operating system side of an installation:
 *
 *   - Start Menu / desktop shortcuts (.lnk through IShellLinkW);
 *   - the "Programs and Features" entry under
 *       HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\<AppName>;
 *   - applying the .reg files of the packages (through c_registry_module/),
 *     including the elevated second pass for HKLM/HKU/HKCC operations;
 *   - the optional post-install launches (RunAfter* / FinishLaunch*);
 *   - copying setup.exe next to the application as unins000.exe and running
 *     the uninstall flow driven by uninstall.dat ("unins000.exe --uninstall").
 *
 * Every function is side-effect free until it is called; nothing here shows a
 * dialog except si_uninstall_run(), which owns the small uninstall UI.  All
 * diagnostics are returned through the caller's buffer (Russian text, like the
 * rest of the project), except the uninstall confirm/summary boxes which are
 * bilingual (RU/EN) and follow the language stored in uninstall.dat.
 *
 * Build (mingw-w64): see build.bat; the module needs -ladvapi32 -lshell32
 * -lole32 -luuid and the includes of config_manifest/, c_registry_module/.
 */

#ifndef SHELL_INTEGRATION_H
#define SHELL_INTEGRATION_H

#include <windows.h>
#include <stddef.h>

#include "config.h"
#include "manifest.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Name of the copy of setup.exe inside the installation folder. */
#define SI_UNINSTALLER_NAME L"unins000.exe"

/* HKCU\...\Uninstall\<AppName> - per user, so no elevation is required. */
#define SI_UNINSTALL_KEY \
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\"

/* ------------------------------------------------------------------ */
/*  Paths and files                                                    */
/* ------------------------------------------------------------------ */

/* TRUE for "C:\...", "\\server\share\..." and "\folder" style paths. */
BOOL si_path_is_absolute(const wchar_t *path);

/*
 * Join `dir` and `leaf` with a single backslash.  An absolute `leaf` (or an
 * empty `dir`) is copied as-is.  Returns FALSE when the result does not fit.
 */
BOOL si_path_join(wchar_t *dest, size_t cap, const wchar_t *dir,
                  const wchar_t *leaf);

/* `install_dir` + `relative` (an absolute `relative` wins). */
BOOL si_path_from_install_dir(wchar_t *dest, size_t cap,
                              const wchar_t *install_dir,
                              const wchar_t *relative);

/*
 * Working folder for a launch/shortcut: `relative_dir` when it is set,
 * otherwise the folder that holds `relative_exe`, otherwise `install_dir`.
 */
void si_path_work_dir(wchar_t *dest, size_t cap, const wchar_t *install_dir,
                      const wchar_t *relative_exe, const wchar_t *relative_dir);

/* File name part of `path` (after the last '\' or '/'). */
void si_path_file_name(const wchar_t *path, wchar_t *dest, size_t cap);

BOOL si_file_exists(const wchar_t *path);
BOOL si_directory_exists(const wchar_t *path);

/* Create `path` and every missing parent.  TRUE when it exists afterwards. */
BOOL si_ensure_directory(const wchar_t *path);

/* <user desktop> and <user Start Menu>\Programs; FALSE when unavailable. */
BOOL si_desktop_dir(wchar_t *dest, size_t cap);
BOOL si_start_menu_programs_dir(wchar_t *dest, size_t cap);

/* ------------------------------------------------------------------ */
/*  Shortcuts                                                          */
/* ------------------------------------------------------------------ */

typedef struct SiShortcutSpec {
    const wchar_t *link_path;   /* absolute .lnk path                     */
    const wchar_t *target;      /* absolute executable                    */
    const wchar_t *arguments;   /* optional command line                  */
    const wchar_t *icon;        /* optional; empty = the target itself    */
    const wchar_t *work_dir;    /* optional; empty = folder of the target */
    const wchar_t *description; /* optional tooltip                       */
} SiShortcutSpec;

/* Create/replace one .lnk.  COM is initialised on demand. */
BOOL si_shortcut_create(const SiShortcutSpec *spec, wchar_t *error,
                        size_t error_cap);

/* Delete one file, clearing FILE_ATTRIBUTE_READONLY first; missing is OK. */
BOOL si_shortcut_delete(const wchar_t *path);

/*
 * Create every shortcut described by `config` (the [Shortcut.N] sections,
 * gated by CreateDesktopShortcut / CreateStartMenuShortcut) and record the
 * created .lnk paths plus the Start Menu folder in `record`.
 *
 * Failures are collected: the remaining shortcuts are still attempted, FALSE
 * is returned and `error` names the first failure.
 */
BOOL si_create_shortcuts(const CfgManifest *config, const wchar_t *install_dir,
                         InstallManifest *record, wchar_t *error,
                         size_t error_cap);

/* Delete the recorded .lnk files and the (empty) Start Menu folder. */
void si_remove_shortcuts(const InstallManifest *record);

/* ------------------------------------------------------------------ */
/*  Launching programs                                                 */
/* ------------------------------------------------------------------ */

/*
 * Start `exe` through ShellExecuteExW.  With `wait` the call blocks until the
 * program exits and stores its exit code in `exit_code` (may be NULL).
 * `arguments`, `work_dir` and `exit_code` are optional.
 */
BOOL si_launch(const wchar_t *exe, const wchar_t *arguments,
               const wchar_t *work_dir, BOOL wait, DWORD *exit_code,
               wchar_t *error, size_t error_cap);

/* ------------------------------------------------------------------ */
/*  Add/Remove Programs entry                                          */
/* ------------------------------------------------------------------ */

typedef struct SiUninstallEntry {
    const wchar_t *app_name;      /* DisplayName, also the key name      */
    const wchar_t *app_version;   /* DisplayVersion, optional            */
    const wchar_t *publisher;     /* Publisher, optional                 */
    const wchar_t *install_dir;   /* InstallLocation                     */
    const wchar_t *uninstaller;   /* absolute unins000.exe               */
    const wchar_t *manifest_path; /* absolute uninstall.dat              */
    const wchar_t *display_icon;  /* optional .ico/.exe                  */
    unsigned long long estimated_bytes;  /* 0 = leave EstimatedSize out  */
    BOOL needs_admin;             /* uninstall has to elevate            */
} SiUninstallEntry;

/* Create/overwrite HKCU\...\Uninstall\<AppName> with the entry. */
BOOL si_uninstall_entry_write(const SiUninstallEntry *entry, wchar_t *error,
                              size_t error_cap);

/* Remove the entry (values then key); a missing key is not an error. */
BOOL si_uninstall_entry_remove(const wchar_t *app_name, wchar_t *error,
                               size_t error_cap);

/* ------------------------------------------------------------------ */
/*  Registry payload (.reg files of the packages)                      */
/* ------------------------------------------------------------------ */

typedef enum SiRegOutcome {
    SI_REG_APPLIED = 0,     /* every operation succeeded                    */
    SI_REG_NEEDS_ADMIN = 1, /* the file contains HKLM/HKU/HKCC operations   */
    SI_REG_FAILED = 2       /* syntax error, I/O error, other Win32 failure */
} SiRegOutcome;

/*
 * Apply one .reg file.  `base_dir` resolves %CD%, %VAR% is expanded, so the
 * file follows the installing machine.
 *
 * `admin_only == FALSE` applies the whole file; a failing HKLM/HKU/HKCC
 * operation is reported as SI_REG_NEEDS_ADMIN so the caller can run the
 * elevated second pass.  `admin_only == TRUE` applies only the elevated roots
 * (used by the helper started with --apply-reg).
 */
SiRegOutcome si_registry_apply_file(const wchar_t *path,
                                    const wchar_t *base_dir, BOOL admin_only,
                                    wchar_t *error, size_t error_cap);

/*
 * Re-run setup.exe elevated with "--apply-reg <path> --apply-base <dir>" and
 * wait for it.  Used for the admin part of a mixed .reg file.
 */
SiRegOutcome si_registry_apply_file_elevated(const wchar_t *setup_exe,
                                             const wchar_t *path,
                                             const wchar_t *base_dir,
                                             wchar_t *error,
                                             size_t error_cap);

/*
 * Best-effort undo of every recorded .reg file: the values the file set are
 * deleted (newest first) and then the keys it created, so an uninstall leaves
 * no trace behind.  Failures are ignored - the data may belong to the user.
 */
void si_registry_cleanup(const InstallManifest *record);

/* ------------------------------------------------------------------ */
/*  Uninstaller                                                        */
/* ------------------------------------------------------------------ */

/* Copy `source_exe` to <install_dir>\unins000.exe (overwrites). */
BOOL si_install_uninstaller(const wchar_t *source_exe,
                            const wchar_t *install_dir, wchar_t *out_path,
                            size_t out_cap, wchar_t *error, size_t error_cap);

/*
 * Cache the running setup.exe as "%TEMP%\setup_stage_<pid>.exe" and store that
 * path in `dest` (`cap` characters).  `error` is optional.
 *
 * A multi-disc installation keeps running from the medium it was started from,
 * but that disc is normally swapped out long before the last package has been
 * unpacked.  GetModuleFileNameW() then names a file that can no longer be read,
 * so both unins000.exe and the elevated --apply-reg pass would fail.  Calling
 * this function once, before the first archive is located, gives the final
 * steps a stable source that stays readable for the whole installation.
 */
BOOL si_stage_self_exe(wchar_t *dest, size_t cap, wchar_t *error,
                       size_t error_cap);

/*
 * Delete the copy created by si_stage_self_exe().  An empty or NULL path is a
 * no-op and repeated calls are safe.
 */
void si_stage_discard(const wchar_t *path);

typedef enum SiUninstallResult {
    SI_UNINSTALL_COMPLETED = 0,
    SI_UNINSTALL_CANCELLED = 1,
    SI_UNINSTALL_FAILED = 2
} SiUninstallResult;

/*
 * Run the uninstall flow of `manifest_path` (normally <exe dir>\uninstall.dat):
 * confirm (unless `quiet`), remove the Add/Remove entry, undo the .reg files,
 * delete the shortcuts, files and folders, then the record itself.  The running
 * unins000.exe and the installation folder are queued for removal; call
 * si_uninstall_schedule_cleanup() from the end of main() to start the detached
 * helper that performs it.  When the record says NeedsAdmin=1 the function
 * first restarts itself elevated (--uninstall --quiet) and waits for that copy.
 *
 * Returns SI_UNINSTALL_COMPLETED on success, SI_UNINSTALL_CANCELLED when the
 * user declined and SI_UNINSTALL_FAILED when something could not be removed
 * (`error` then names the first problem).
 */
SiUninstallResult si_uninstall_run(const wchar_t *manifest_path, BOOL quiet,
                                   wchar_t *error, size_t error_cap);

/*
 * Start the detached, windowless cmd.exe that deletes <install_dir>\unins000.exe
 * and then prunes every empty directory of the installation folder, deepest
 * first.  Must be called once, after every window and message box is closed and
 * immediately before the process exits: the helper waits a couple of seconds,
 * so by then the image is unlocked and its working directory no longer holds
 * the folder.  The folder itself is left in place when it still contains files
 * the user added.  Does nothing when no cleanup was queued; TRUE when there was
 * nothing to do or the helper was started.
 */
BOOL si_uninstall_schedule_cleanup(void);

#ifdef __cplusplus
}
#endif

#endif /* SHELL_INTEGRATION_H */
