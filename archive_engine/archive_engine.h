/*
 * archive_engine.h - native x86_64 RAR extraction for the installer.
 *
 * The engine talks directly to UnRAR64.dll/UnRAR.dll (RARLAB) through
 * LoadLibraryW/GetProcAddress.  No console utilities and no CreateProcess are
 * used, so setup.exe can unpack archives with exact byte progress inside its
 * own process.
 *
 * Supported containers:
 *   - RAR: .rar, .part1.rar, .r00, ...  (multi-volume is followed automatically)
 *
 * A file with any other signature is rejected with ARCHIVE_ERR_UNSUPPORTED.
 *
 * Both functions are synchronous and safe to call from a worker thread.  All
 * paths are UTF-16; relative paths passed to the callbacks use backslashes and
 * are relative to dest_dir.
 */

#ifndef ARCHIVE_ENGINE_H
#define ARCHIVE_ENGINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Result codes; also used as the exit codes of archive_engine/test_extract.c. */
typedef enum ArchiveResult {
    ARCHIVE_OK = 0,                 /* everything was extracted             */
    ARCHIVE_ERR_DLL_MISSING = 1,    /* UnRAR64.dll not found                 */
    ARCHIVE_ERR_OPEN_FAILED = 2,    /* archive cannot be opened/parsed      */
    ARCHIVE_ERR_MISSING_VOLUME = 3, /* next .partN.rar / .rNN is absent     */
    ARCHIVE_ERR_CRC_OR_CORRUPT = 4, /* CRC mismatch / damaged archive       */
    ARCHIVE_ERR_CANCELLED = 5,      /* on_progress returned false           */
    ARCHIVE_ERR_IO = 6,             /* cannot create/write/delete files     */
    ARCHIVE_ERR_UNSUPPORTED = 7     /* not a RAR archive                    */
} ArchiveResult;

/*
 * Progress callback.  bytes_done grows monotonically inside one
 * archive_extract_all() call, bytes_total is the exact unpacked size of the
 * whole archive and current_rel_path is the file being written (it may be NULL
 * when a package has no files).  Returning false aborts the extraction: the
 * engine closes every handle, deletes the files it created during this call and
 * returns ARCHIVE_ERR_CANCELLED from archive_extract_all().
 */
typedef bool (*archive_progress_fn)(uint64_t bytes_done, uint64_t bytes_total,
                                    const wchar_t *current_rel_path,
                                    void *user_data);

/*
 * Manifest callback: called once for every directory that was actually created
 * and once for every file that was successfully extracted.  It is needed by the
 * uninstaller step to record the installed file list.
 */
typedef void (*archive_item_fn)(const wchar_t *rel_path, bool is_dir,
                                void *user_data);

/*
 * Volume callback: called when one volume of a multi-volume archive is not
 * where the engine expects it (the set was copied from several disks, so the
 * next .002 / .partN.rar sits in another folder or on another drive).
 *
 * path holds the full path the engine is looking for and has room for
 * path_len UTF-16 characters including the terminator.  The callback may
 * overwrite it with the location the user selected and returns true when the
 * volume is now readable at `path`.  Returning false aborts the call with
 * ARCHIVE_ERR_MISSING_VOLUME (the files of the current archive are deleted
 * again).  The callback runs on the thread that called the engine, so a UI has
 * to marshal its dialog to its own thread (the wizard does this with
 * WM_WIZARD_VOLUME).
 */
typedef bool (*archive_volume_fn)(wchar_t *path, size_t path_len,
                                  void *user_data);

/*
 * Sum of the unpacked sizes of all non-directory items.  Multi-volume archives
 * are opened through their first volume; the following volumes are located in
 * the same directory.  When one of them is missing, on_volume_required (when not
 * NULL) is called with volume_user_data so the user can insert the disk; a
 * callback that declines yields ARCHIVE_ERR_MISSING_VOLUME.  On failure
 * *out_size is set to 0 and err_buf (when not NULL) receives a diagnostic
 * message.
 */
ArchiveResult archive_get_unpacked_size(const wchar_t *archive_path,
                                        const wchar_t *dll_dir,
                                        uint64_t *out_size,
                                        archive_volume_fn on_volume_required,
                                        void *volume_user_data,
                                        wchar_t *err_buf,
                                        size_t err_buf_len);

/*
 * Extract every item of archive_path into dest_dir (created recursively).
 * Relative paths containing "..", drive letters or leading backslashes are
 * skipped so an archive cannot escape dest_dir.  On cancellation or error the
 * files created by this call are deleted again (already existing files that were
 * overwritten are not restored).
 *
 * total_bytes_hint is the unpacked size of the whole archive when the caller
 * already knows it (installer.ini [Package.N] SizeMB).  A non-zero hint becomes
 * bytes_total of the progress callback and lets the backends skip their size
 * pre-scan, so a multi-volume RAR set is unpacked straight away instead of
 * being read once just to count the bytes.  0 means "unknown": the backend
 * counts the bytes first and reports them through bytes_total.
 *
 * dll_dir is searched first for UnRAR64.dll.  When the DLL is not there the
 * engine also looks next to setup.exe and in third_party/winrar (both next to
 * the executable and in the current folder).  Finally the copy embedded in
 * setup.exe itself (RT_RCDATA) is extracted to a private folder under %TEMP% and
 * loaded from there, so a standalone setup.exe needs no third_party\ folder at
 * all.
 *
 * Volumes of a multi-volume archive are opened lazily: the next volume is only
 * located when the reader really reaches the end of the volumes known so far,
 * so a set that is spread over several disks asks for the disk it needs at the
 * moment the data is required - never for the volume after the last one of a
 * complete set.  on_volume_required (when not NULL) is called with
 * volume_user_data for every volume that is not in the folder of the previous
 * one; the callback may point the engine to the disk the user inserted.
 * Declining it ends the stream at the last available byte (the read reports
 * 0 bytes) and the call fails with ARCHIVE_ERR_MISSING_VOLUME.
 */
ArchiveResult archive_extract_all(const wchar_t *archive_path,
                                  const wchar_t *dll_dir,
                                  const wchar_t *dest_dir,
                                  uint64_t total_bytes_hint,
                                  archive_progress_fn on_progress,
                                  archive_item_fn on_item_created,
                                  void *user_data,
                                  archive_volume_fn on_volume_required,
                                  void *volume_user_data,
                                  wchar_t *err_buf,
                                  size_t err_buf_len);

/*
 * Delete the DLL copies that were extracted from the embedded resources and
 * remove their %TEMP% folder.  Call it once when the installation (or the
 * size query) is over and no archive_engine function is running; every engine
 * call already frees its own library.  Best effort: a copy that is still
 * mapped by the process is left behind, and the folder is only removed when it
 * is empty.
 */
void archive_release_embedded_dlls(void);

#ifdef __cplusplus
}
#endif

#endif /* ARCHIVE_ENGINE_H */
