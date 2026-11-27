/*
 * manifest.h - the installer's own record of what it put on the disk.
 *
 * At the end of a successful installation the wizard writes uninstall.dat
 * next to the installed files.  The uninstaller (unins000.exe --uninstall)
 * reads it back, so it knows the application name, the language of the UI,
 * which shortcuts/folders/files to remove and which .reg files were applied
 * (their contents are embedded so the added values can be cleared later).
 *
 * File format: UTF-8 with BOM, one `Key=Value` per line, CRLF or LF accepted:
 *
 *   InstallerProjectUninstall=1
 *   AppName=My Game
 *   AppVersion=2.5.1
 *   Publisher=VKRadeon
 *   InstallDir=C:\Program Files\My Game
 *   StartMenuDir=C:\Users\me\AppData\Roaming\...\Programs\My Game
 *   Language=ru
 *   NeedsAdmin=0
 *   Shortcut=<absolute path>.lnk
 *   Dir=<absolute directory>
 *   File=<absolute file>
 *   RegFileName=<base64 of the UTF-8 file name>
 *   RegFileData=<base64 chunk of the raw .reg bytes>
 *   RegFileEnd=1
 *
 * Paths are stored as-is (no escaping) because Windows paths cannot contain
 * CR/LF.  Unknown keys are ignored, which keeps older uninstallers compatible
 * with manifests written by newer installers.
 *
 * Build (mingw-w64):
 *   gcc -std=c11 -Wall -Wextra -Werror -pedantic -DUNICODE -D_UNICODE \
 *       -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN file.c -ladvapi32
 */

#ifndef CONFIG_MANIFEST_MANIFEST_H
#define CONFIG_MANIFEST_MANIFEST_H

#include "config.h"

#include <windows.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Name of the record inside the installation folder. */
#define MANIFEST_FILE_NAME L"uninstall.dat"

/* Upper bound on the .reg files whose contents are embedded. */
#define MANIFEST_MAX_REG_FILES 64

typedef struct ManifestRegFile {
    wchar_t name[CFG_NAME_CAP];   /* original .reg file name, for messages */
    unsigned char *data;          /* raw bytes exactly as applied          */
    size_t size;
} ManifestRegFile;

typedef struct InstallManifest {
    wchar_t app_name[CFG_NAME_CAP];
    wchar_t app_version[CFG_NAME_CAP];
    wchar_t publisher[CFG_TEXT_CAP];
    wchar_t install_dir[CFG_PATH_CAP];
    wchar_t start_menu_dir[CFG_PATH_CAP];
    CfgLanguage language;
    BOOL needs_admin;             /* at least one .reg needed HKLM         */

    wchar_t **shortcuts;          /* absolute .lnk paths                   */
    size_t shortcut_count;
    size_t shortcut_capacity;

    wchar_t **dirs;               /* absolute directories, parent first    */
    size_t dir_count;
    size_t dir_capacity;

    wchar_t **files;              /* absolute files, extraction order      */
    size_t file_count;
    size_t file_capacity;

    ManifestRegFile reg_files[MANIFEST_MAX_REG_FILES];
    size_t reg_file_count;
} InstallManifest;

/* Reset to an empty record (safe on zero-filled memory). */
void manifest_init(InstallManifest *manifest);

/* Release every owned string/buffer and reset the record. */
void manifest_free(InstallManifest *manifest);

/*
 * Append a path.  Duplicates are ignored, NULL/empty paths are rejected.
 * The functions return FALSE only on allocation failure.
 */
BOOL manifest_add_shortcut(InstallManifest *manifest, const wchar_t *path);
BOOL manifest_add_dir(InstallManifest *manifest, const wchar_t *path);
BOOL manifest_add_file(InstallManifest *manifest, const wchar_t *path);

/*
 * Embed a copy of an applied .reg file (raw bytes, as read from the disk).
 * The copy is owned by the manifest.
 */
BOOL manifest_add_reg_file(InstallManifest *manifest, const wchar_t *name,
                           const void *data, size_t size);

/*
 * Serialise `manifest` to `path` atomically (temp file + replace).
 * On failure `error` receives a Russian message.
 */
BOOL manifest_write(const InstallManifest *manifest, const wchar_t *path,
                    wchar_t *error, size_t error_cap);

/*
 * Read `path` into `manifest`.  The record is always left consistent: on
 * failure it is empty.  Returns FALSE when the file is missing/corrupt.
 */
BOOL manifest_read(const wchar_t *path, InstallManifest *manifest,
                   wchar_t *error, size_t error_cap);

/* TRUE when `path` exists and is a regular file. */
BOOL manifest_exists(const wchar_t *path);

/* Delete the record; a missing file is not an error. */
BOOL manifest_remove(const wchar_t *path);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_MANIFEST_MANIFEST_H */
