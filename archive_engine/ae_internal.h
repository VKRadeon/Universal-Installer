/*
 * ae_internal.h - declarations shared by the archive_engine translation units.
 * Nothing in here is part of the public API.
 */

#ifndef AE_INTERNAL_H
#define AE_INTERNAL_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

#include "archive_engine.h"

/* Maximum number of UTF-16 code units a single archive path may have. */
#define AE_PATH_CHARS 32768
/* Maximum length of a diagnostic message. */
#define AE_ERROR_CHARS 512

/*
 * Volume resolution for multi-volume archives.  The hook is owned by the engine
 * (stack), the backends only point at it.  missing_volume records that the user
 * declined / could not supply a volume, so the error can be mapped to
 * ARCHIVE_ERR_MISSING_VOLUME.
 */
typedef struct AeVolumeHook {
    archive_volume_fn fn;
    void *user_data;
    bool missing_volume;
} AeVolumeHook;

/*
 * Per-call extraction state.  The backends fill it while the engine owns it;
 * ae_ctx_free() releases every allocation and deletes whatever was created
 * when the call did not finish successfully.
 */
typedef struct AeExtractCtx {
    wchar_t *dest; /* normalized destination, no trailing backslash */

    uint64_t total;      /* exact unpacked size in bytes */
    uint64_t total_hint; /* size known by the caller (0 = unknown) */
    uint64_t done;       /* bytes written so far */

    bool cancelled;
    bool io_error;
    bool corrupt;
    bool missing_volume;

    /* File currently being written (used by the RAR callback). */
    const wchar_t *current_rel;

    wchar_t error[AE_ERROR_CHARS];

    archive_progress_fn on_progress;
    archive_item_fn on_item;
    void *user_data;

    /* NULL when the caller did not ask for disk-swap prompting. */
    AeVolumeHook *volume;

    /* Absolute paths created by this call, in creation order. */
    wchar_t **files;
    size_t file_count;
    size_t file_capacity;

    wchar_t **dirs;
    size_t dir_count;
    size_t dir_capacity;
} AeExtractCtx;

/* ---- ae_util.c ---------------------------------------------------------- */

wchar_t *ae_wcsdup(const wchar_t *text);
void ae_copy(wchar_t *dst, size_t cap, const wchar_t *src);
void ae_set_error(wchar_t *buf, size_t cap, const wchar_t *fmt, ...);

/* True for "C:\...", "\\server\share" and "\\?\..." style paths. */
bool ae_path_is_absolute(const wchar_t *path);
/* dst = dir + "\\" + name (dir may be empty, duplicate separators are fixed). */
void ae_path_join(wchar_t *dst, size_t cap, const wchar_t *dir,
                  const wchar_t *name);
/* dst = directory part of path (without the trailing backslash). */
void ae_path_dirname(const wchar_t *path, wchar_t *dst, size_t cap);

bool ae_path_exists(const wchar_t *path);
bool ae_path_is_dir(const wchar_t *path);
/* Size of a regular file in bytes; false when it is missing or not a file. */
bool ae_path_size(const wchar_t *path, uint64_t *out_size);

/*
 * Converts an archive-internal name into a safe relative path: separators are
 * normalized to backslashes, "./" and duplicate separators are removed and any
 * name that could escape the destination ("..", "C:", leading "\" or "/") is
 * rejected.  out must have room for wcslen(in)+1 characters.
 */
bool ae_sanitize_rel(const wchar_t *in, wchar_t *out, size_t cap);

/*
 * Creates every directory of dest\rel (rel is already sanitized).  want_dir
 * tells whether rel itself is a directory (created and reported) or a file
 * (only its parent components are created).
 */
bool ae_ensure_dir_path(AeExtractCtx *ctx, const wchar_t *rel, bool want_dir);

bool ae_ctx_init(AeExtractCtx *ctx, const wchar_t *dest,
                 archive_progress_fn on_progress, archive_item_fn on_item,
                 void *user_data, AeVolumeHook *volume, wchar_t *err_buf,
                 size_t err_buf_len);
/* Releases memory only; call ae_ctx_cleanup() first to delete created files. */
void ae_ctx_free(AeExtractCtx *ctx);
/* Deletes files and directories recorded during this call (best effort). */
void ae_ctx_cleanup(AeExtractCtx *ctx);
void ae_ctx_progress(AeExtractCtx *ctx, const wchar_t *rel);
void ae_ctx_item(AeExtractCtx *ctx, const wchar_t *rel, bool is_dir);
bool ae_ctx_add_file(AeExtractCtx *ctx, const wchar_t *full_path);
bool ae_ctx_add_dir(AeExtractCtx *ctx, const wchar_t *full_path);

/* Creates path and all missing parent directories. */
bool ae_create_dir_tree(const wchar_t *path, wchar_t *err_buf,
                        size_t err_buf_len);

/*
 * Makes sure the volume at `path` is readable.  When it is not, hook (when not
 * NULL) is asked to locate it - the callback may rewrite `path` in place, so
 * `cap` is the capacity of that buffer in characters.  Returns false and sets
 * hook->missing_volume when the volume stays unavailable; a NULL hook simply
 * reports whatever is on the disk.
 */
bool ae_volume_resolve(AeVolumeHook *hook, wchar_t *path, size_t cap);

/* File helpers; long paths are transparently prefixed with \\?\ when needed. */
HANDLE ae_open_read(const wchar_t *path);
HANDLE ae_create_new(const wchar_t *path);
void ae_close_handle(HANDLE *handle);
bool ae_delete_file(const wchar_t *path);
bool ae_delete_dir(const wchar_t *path);
/* Absolute path of the running executable's directory, with trailing '\'. */
void ae_exe_dir(wchar_t *dst, size_t cap);

/* ---- DLL loading (archive_engine.c) ------------------------------------ */

/*
 * Searches dll_dir, then the executable directory, then
 * <exe>\third_party\<subdir>, <exe>\..\third_party\<subdir>, the current
 * directory and <cwd>\third_party\<subdir>.  names is a NULL-terminated array
 * (e.g. {"UnRAR64.dll", "UnRAR.dll", NULL}).  When nothing is found there the
 * DLL embedded in setup.exe (RT_RCDATA) is extracted to %TEMP% and loaded from
 * that copy (ae_embedded.c), which is what makes a standalone setup.exe work.
 * Returns NULL when nothing loads.
 */
HMODULE ae_load_dll(const wchar_t *dll_dir, const wchar_t *subdir,
                    const wchar_t *const *names, wchar_t *err_buf,
                    size_t err_buf_len);

/* ---- Embedded payload DLLs (ae_embedded.c) ------------------------------ */

/*
 * Extracts the DLL embedded for `subdir` ("winrar") into a private folder under
 * %TEMP% and loads it with LoadLibraryExW.  The extraction happens
 * once per process and engine, the copy is deleted by
 * archive_release_embedded_dlls().  Returns NULL and fills err_buf when the
 * executable has no such resource or the copy cannot be written/loaded.
 * `names` is accepted for symmetry with ae_load_dll() but the canonical file
 * name of the embedded copy is used.
 */
HMODULE ae_load_embedded_dll(const wchar_t *subdir, const wchar_t *const *names,
                             wchar_t *err_buf, size_t err_buf_len);

/* Deletes the extracted copies and their %TEMP% folder (best effort). */
void ae_release_embedded_dlls(void);


/* ---- Backends ----------------------------------------------------------- */

ArchiveResult ae_rar_get_size(const wchar_t *archive, HMODULE dll,
                              AeVolumeHook *volume, uint64_t *out_size,
                              wchar_t *err_buf, size_t err_buf_len);
ArchiveResult ae_rar_extract(const wchar_t *archive, HMODULE dll,
                             AeExtractCtx *ctx);

#endif /* AE_INTERNAL_H */
