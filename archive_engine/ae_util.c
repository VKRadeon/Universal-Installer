/*
 * ae_util.c - path handling, directory creation, bookkeeping and file I/O
 * shared by the archive backends.
 */

#include "ae_internal.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ---- small helpers ------------------------------------------------------ */

wchar_t *ae_wcsdup(const wchar_t *text)
{
    size_t len;
    wchar_t *copy;

    if (text == NULL) {
        return NULL;
    }
    len = wcslen(text) + 1;
    copy = (wchar_t *)malloc(len * sizeof(wchar_t));
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, text, len * sizeof(wchar_t));
    return copy;
}

void ae_copy(wchar_t *dst, size_t cap, const wchar_t *src)
{
    size_t i = 0;

    if (dst == NULL || cap == 0) {
        return;
    }
    if (src != NULL) {
        while (src[i] != L'\0' && i + 1 < cap) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = L'\0';
}

void ae_set_error(wchar_t *buf, size_t cap, const wchar_t *fmt, ...)
{
    va_list args;

    if (buf == NULL || cap == 0) {
        return;
    }
    va_start(args, fmt);
    (void)vswprintf(buf, cap, fmt, args);
    va_end(args);
    buf[cap - 1] = L'\0';
}

/* ---- paths -------------------------------------------------------------- */

bool ae_path_is_absolute(const wchar_t *path)
{
    if (path == NULL || path[0] == L'\0') {
        return false;
    }
    if (path[0] == L'\\' && path[1] == L'\\') {
        return true;
    }
    if (((path[0] >= L'A' && path[0] <= L'Z') ||
         (path[0] >= L'a' && path[0] <= L'z')) &&
        path[1] == L':') {
        return true;
    }
    return false;
}

void ae_path_join(wchar_t *dst, size_t cap, const wchar_t *dir,
                  const wchar_t *name)
{
    size_t pos = 0;
    size_t i;

    if (dst == NULL || cap == 0) {
        return;
    }
    dst[0] = L'\0';
    if (dir != NULL) {
        while (dir[pos] != L'\0' && pos + 1 < cap) {
            dst[pos] = dir[pos];
            pos++;
        }
        while (pos > 0 && (dst[pos - 1] == L'\\' || dst[pos - 1] == L'/')) {
            if (pos == 3 && dst[1] == L':') {
                break; /* keep the root "C:\" */
            }
            pos--;
        }
    }
    if (name != NULL && name[0] != L'\0') {
        if (pos > 0 && pos + 1 < cap) {
            dst[pos++] = L'\\';
        }
        i = 0;
        while (name[i] != L'\0' && pos + 1 < cap) {
            dst[pos++] = name[i];
            i++;
        }
    }
    dst[pos] = L'\0';
}

void ae_path_dirname(const wchar_t *path, wchar_t *dst, size_t cap)
{
    size_t len;

    if (dst == NULL || cap == 0) {
        return;
    }
    dst[0] = L'\0';
    if (path == NULL) {
        return;
    }
    ae_copy(dst, cap, path);
    len = wcslen(dst);
    while (len > 0 && (dst[len - 1] == L'\\' || dst[len - 1] == L'/')) {
        if (len == 3 && dst[1] == L':') {
            break;
        }
        dst[--len] = L'\0';
    }
    while (len > 0 && dst[len - 1] != L'\\' && dst[len - 1] != L'/') {
        dst[--len] = L'\0';
    }
    if (len > 0) {
        if (len == 3 && dst[1] == L':') {
            if (len + 1 < cap) { /* "C:\" keeps its root separator */
                dst[len] = L'\\';
                dst[len + 1] = L'\0';
            }
        } else {
            dst[len - 1] = L'\0';
        }
    }
}

bool ae_sanitize_rel(const wchar_t *in, wchar_t *out, size_t cap)
{
    size_t i = 0;
    size_t pos = 0;
    size_t len;

    if (in == NULL || out == NULL || cap == 0) {
        return false;
    }
    out[0] = L'\0';
    len = wcslen(in);
    if (len == 0) {
        return false;
    }
    /* Reject drive letters, alternate data streams and absolute names. */
    if (in[0] == L'\\' || in[0] == L'/' || wcschr(in, L':') != NULL) {
        return false;
    }

    while (i < len) {
        size_t start;
        size_t complen;

        while (i < len && (in[i] == L'\\' || in[i] == L'/')) {
            i++;
        }
        if (i >= len) {
            break;
        }
        start = i;
        while (i < len && in[i] != L'\\' && in[i] != L'/') {
            i++;
        }
        complen = i - start;
        if (complen == 0) {
            continue;
        }
        if (complen == 1 && in[start] == L'.') {
            continue; /* "./" */
        }
        if (complen == 2 && in[start] == L'.' && in[start + 1] == L'.') {
            return false; /* parent traversal */
        }
        if (pos > 0) {
            if (pos + 1 >= cap) {
                return false;
            }
            out[pos++] = L'\\';
        }
        if (pos + complen >= cap) {
            return false;
        }
        memcpy(out + pos, in + start, complen * sizeof(wchar_t));
        pos += complen;
    }
    if (pos == 0) {
        return false;
    }
    out[pos] = L'\0';
    return true;
}

/* Adds the \\?\ prefix so paths longer than MAX_PATH still work. */
static void ae_fs_path(const wchar_t *path, wchar_t *dst, size_t cap)
{
    size_t len;

    if (dst == NULL || cap == 0) {
        return;
    }
    dst[0] = L'\0';
    if (path == NULL) {
        return;
    }
    if (!ae_path_is_absolute(path)) {
        ae_copy(dst, cap, path);
        return;
    }
    len = wcslen(path);
    if (path[0] == L'\\' && path[1] == L'\\' &&
        (path[2] == L'?' || path[2] == L'.')) {
        ae_copy(dst, cap, path);
        return;
    }
    if (path[0] == L'\\' && path[1] == L'\\') {
        if (len + 8 < cap) {
            (void)swprintf(dst, cap, L"\\\\?\\UNC\\%ls", path + 2);
        } else {
            ae_copy(dst, cap, path);
        }
        return;
    }
    if (len + 4 < cap) {
        (void)swprintf(dst, cap, L"\\\\?\\%ls", path);
    } else {
        ae_copy(dst, cap, path);
    }
}

bool ae_path_exists(const wchar_t *path)
{
    wchar_t fs[AE_PATH_CHARS];

    if (path == NULL || path[0] == L'\0') {
        return false;
    }
    ae_fs_path(path, fs, AE_PATH_CHARS);
    return GetFileAttributesW(fs) != INVALID_FILE_ATTRIBUTES;
}

bool ae_path_is_dir(const wchar_t *path)
{
    wchar_t fs[AE_PATH_CHARS];
    DWORD attr;

    if (path == NULL || path[0] == L'\0') {
        return false;
    }
    ae_fs_path(path, fs, AE_PATH_CHARS);
    attr = GetFileAttributesW(fs);
    return attr != INVALID_FILE_ATTRIBUTES &&
           (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool ae_path_size(const wchar_t *path, uint64_t *out_size)
{
    wchar_t fs[AE_PATH_CHARS];
    WIN32_FILE_ATTRIBUTE_DATA data;

    if (out_size != NULL) {
        *out_size = 0;
    }
    if (path == NULL || path[0] == L'\0') {
        return false;
    }
    ae_fs_path(path, fs, AE_PATH_CHARS);
    if (!GetFileAttributesExW(fs, GetFileExInfoStandard, &data)) {
        return false;
    }
    if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    if (out_size != NULL) {
        *out_size = ((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow;
    }
    return true;
}

/* ---- file I/O ----------------------------------------------------------- */

HANDLE ae_open_read(const wchar_t *path)
{
    wchar_t fs[AE_PATH_CHARS];

    ae_fs_path(path, fs, AE_PATH_CHARS);
    return CreateFileW(fs, GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                       NULL);
}

HANDLE ae_create_new(const wchar_t *path)
{
    wchar_t fs[AE_PATH_CHARS];

    ae_fs_path(path, fs, AE_PATH_CHARS);
    return CreateFileW(fs, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
}

void ae_close_handle(HANDLE *handle)
{
    if (handle != NULL && *handle != NULL && *handle != INVALID_HANDLE_VALUE) {
        (void)CloseHandle(*handle);
    }
    if (handle != NULL) {
        *handle = NULL;
    }
}

bool ae_delete_file(const wchar_t *path)
{
    wchar_t fs[AE_PATH_CHARS];

    ae_fs_path(path, fs, AE_PATH_CHARS);
    if (DeleteFileW(fs)) {
        return true;
    }
    if (GetLastError() == ERROR_ACCESS_DENIED) {
        (void)SetFileAttributesW(fs, FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(fs)) {
            return true;
        }
    }
    return false;
}

bool ae_delete_dir(const wchar_t *path)
{
    wchar_t fs[AE_PATH_CHARS];

    ae_fs_path(path, fs, AE_PATH_CHARS);
    return RemoveDirectoryW(fs) != 0;
}

void ae_exe_dir(wchar_t *dst, size_t cap)
{
    wchar_t buf[AE_PATH_CHARS];
    DWORD len;
    size_t i;

    if (dst == NULL || cap == 0) {
        return;
    }
    dst[0] = L'\0';
    len = GetModuleFileNameW(NULL, buf, (DWORD)AE_PATH_CHARS);
    if (len == 0 || len >= (DWORD)AE_PATH_CHARS) {
        return;
    }
    i = (size_t)len;
    while (i > 0 && buf[i - 1] != L'\\' && buf[i - 1] != L'/') {
        i--;
    }
    buf[i] = L'\0';
    ae_copy(dst, cap, buf);
}

/* ---- volume resolution -------------------------------------------------- */

bool ae_volume_resolve(AeVolumeHook *hook, wchar_t *path, size_t cap)
{
    if (path == NULL || cap == 0) {
        return false;
    }
    if (ae_path_exists(path)) {
        return true;
    }
    if (hook != NULL) {
        if (hook->fn != NULL && hook->fn(path, cap, hook->user_data) &&
            ae_path_exists(path)) {
            return true;
        }
        hook->missing_volume = true;
    }
    return false;
}

/* ---- extraction context ------------------------------------------------- */

bool ae_ctx_init(AeExtractCtx *ctx, const wchar_t *dest,
                 archive_progress_fn on_progress, archive_item_fn on_item,
                 void *user_data, AeVolumeHook *volume, wchar_t *err_buf,
                 size_t err_buf_len)
{
    size_t len;

    ZeroMemory(ctx, sizeof(*ctx));
    ctx->on_progress = on_progress;
    ctx->on_item = on_item;
    ctx->user_data = user_data;
    ctx->volume = volume;

    if (dest == NULL || dest[0] == L'\0') {
        ae_set_error(err_buf, err_buf_len, L"empty destination directory");
        return false;
    }
    ctx->dest = ae_wcsdup(dest);
    if (ctx->dest == NULL) {
        ae_set_error(err_buf, err_buf_len, L"out of memory");
        return false;
    }
    for (len = 0; ctx->dest[len] != L'\0'; len++) {
        if (ctx->dest[len] == L'/') {
            ctx->dest[len] = L'\\';
        }
    }
    while (len > 0 && ctx->dest[len - 1] == L'\\') {
        if (len == 3 && ctx->dest[1] == L':') {
            break;
        }
        ctx->dest[--len] = L'\0';
    }
    return true;
}

void ae_ctx_free(AeExtractCtx *ctx)
{
    size_t i;

    if (ctx == NULL) {
        return;
    }
    for (i = 0; i < ctx->file_count; i++) {
        free(ctx->files[i]);
    }
    free(ctx->files);
    for (i = 0; i < ctx->dir_count; i++) {
        free(ctx->dirs[i]);
    }
    free(ctx->dirs);
    free(ctx->dest);
    ZeroMemory(ctx, sizeof(*ctx));
}

void ae_ctx_cleanup(AeExtractCtx *ctx)
{
    size_t i;

    if (ctx == NULL) {
        return;
    }
    for (i = ctx->file_count; i > 0; i--) {
        (void)ae_delete_file(ctx->files[i - 1]);
    }
    for (i = ctx->dir_count; i > 0; i--) {
        (void)ae_delete_dir(ctx->dirs[i - 1]);
    }
}

void ae_ctx_progress(AeExtractCtx *ctx, const wchar_t *rel)
{
    if (ctx == NULL || ctx->cancelled || ctx->on_progress == NULL) {
        return;
    }
    if (!ctx->on_progress(ctx->done, ctx->total, rel, ctx->user_data)) {
        ctx->cancelled = true;
    }
}

void ae_ctx_item(AeExtractCtx *ctx, const wchar_t *rel, bool is_dir)
{
    if (ctx == NULL || ctx->on_item == NULL || rel == NULL || rel[0] == L'\0') {
        return;
    }
    ctx->on_item(rel, is_dir, ctx->user_data);
}

static bool ae_push_path(wchar_t ***list, size_t *count, size_t *capacity,
                         const wchar_t *full_path)
{
    wchar_t **grown;
    wchar_t *copy;
    size_t new_capacity;

    if (*count == *capacity) {
        new_capacity = (*capacity == 0) ? 32 : (*capacity * 2);
        grown = (wchar_t **)realloc(*list, new_capacity * sizeof(wchar_t *));
        if (grown == NULL) {
            return false;
        }
        *list = grown;
        *capacity = new_capacity;
    }
    copy = ae_wcsdup(full_path);
    if (copy == NULL) {
        return false;
    }
    (*list)[(*count)++] = copy;
    return true;
}

bool ae_ctx_add_file(AeExtractCtx *ctx, const wchar_t *full_path)
{
    if (ctx == NULL || full_path == NULL) {
        return false;
    }
    return ae_push_path(&ctx->files, &ctx->file_count, &ctx->file_capacity,
                        full_path);
}

bool ae_ctx_add_dir(AeExtractCtx *ctx, const wchar_t *full_path)
{
    if (ctx == NULL || full_path == NULL) {
        return false;
    }
    return ae_push_path(&ctx->dirs, &ctx->dir_count, &ctx->dir_capacity,
                        full_path);
}

/* ---- directory creation ------------------------------------------------- */

static bool ae_make_one_dir(const wchar_t *path)
{
    wchar_t fs[AE_PATH_CHARS];
    DWORD attr;

    ae_fs_path(path, fs, AE_PATH_CHARS);
    attr = GetFileAttributesW(fs);
    if (attr != INVALID_FILE_ATTRIBUTES) {
        return (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    if (CreateDirectoryW(fs, NULL)) {
        return true;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        attr = GetFileAttributesW(fs);
        return attr != INVALID_FILE_ATTRIBUTES &&
               (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }
    return false;
}

bool ae_create_dir_tree(const wchar_t *path, wchar_t *err_buf,
                        size_t err_buf_len)
{
    wchar_t tmp[AE_PATH_CHARS];
    size_t len;
    size_t i;
    size_t start = 0;

    if (path == NULL || path[0] == L'\0') {
        ae_set_error(err_buf, err_buf_len, L"empty directory path");
        return false;
    }
    if (wcsncmp(path, L"\\\\?\\UNC\\", 8) == 0) {
        ae_copy(tmp, AE_PATH_CHARS, L"\\\\");
        ae_copy(tmp + 2, AE_PATH_CHARS - 2, path + 8);
    } else if (wcsncmp(path, L"\\\\?\\", 4) == 0) {
        ae_copy(tmp, AE_PATH_CHARS, path + 4);
    } else {
        ae_copy(tmp, AE_PATH_CHARS, path);
    }
    for (i = 0; tmp[i] != L'\0'; i++) {
        if (tmp[i] == L'/') {
            tmp[i] = L'\\';
        }
    }
    if (tmp[0] == L'\\' && tmp[1] == L'\\') {
        int seen = 0;
        for (i = 0; tmp[i] != L'\0'; i++) {
            if (tmp[i] == L'\\') {
                seen++;
                if (seen == 4) {
                    break;
                }
            }
        }
        start = i; /* \\server\share already exists */
    }
    len = wcslen(tmp);
    while (len > 0 && tmp[len - 1] == L'\\') {
        if (len == 3 && tmp[1] == L':') {
            break;
        }
        tmp[--len] = L'\0';
    }
    if (len == 0) {
        ae_set_error(err_buf, err_buf_len, L"empty directory path");
        return false;
    }

    for (i = start; i <= len; i++) {
        if (tmp[i] == L'\\' || tmp[i] == L'\0') {
            wchar_t saved = tmp[i];

            if (!(saved == L'\\' && i == 2 && tmp[1] == L':') && i > 0) {
                tmp[i] = L'\0';
                if (!ae_make_one_dir(tmp)) {
                    DWORD code = GetLastError();
                    tmp[i] = saved;
                    ae_set_error(err_buf, err_buf_len,
                                 L"cannot create directory \"%ls\" (error %lu)",
                                 tmp, (unsigned long)code);
                    return false;
                }
                tmp[i] = saved;
            }
            if (saved == L'\0') {
                break;
            }
        }
    }
    return true;
}

static bool ae_ensure_one(AeExtractCtx *ctx, const wchar_t *full,
                          const wchar_t *rel)
{
    wchar_t fs[AE_PATH_CHARS];
    DWORD attr;

    ae_fs_path(full, fs, AE_PATH_CHARS);
    attr = GetFileAttributesW(fs);
    if (attr != INVALID_FILE_ATTRIBUTES) {
        if ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            ctx->io_error = true;
            ae_set_error(ctx->error, AE_ERROR_CHARS,
                         L"\"%ls\" exists and is not a directory", rel);
            return false;
        }
        return true; /* created earlier by this run or already installed */
    }
    if (!CreateDirectoryW(fs, NULL)) {
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            DWORD code = GetLastError();
            ctx->io_error = true;
            ae_set_error(ctx->error, AE_ERROR_CHARS,
                         L"cannot create directory \"%ls\" (error %lu)", rel,
                         (unsigned long)code);
            return false;
        }
        attr = GetFileAttributesW(fs);
        if (attr == INVALID_FILE_ATTRIBUTES ||
            (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            ctx->io_error = true;
            ae_set_error(ctx->error, AE_ERROR_CHARS,
                         L"cannot create directory \"%ls\"", rel);
            return false;
        }
        return true;
    }
    if (!ae_ctx_add_dir(ctx, full)) {
        ctx->io_error = true;
        ae_set_error(ctx->error, AE_ERROR_CHARS, L"out of memory");
        return false;
    }
    ae_ctx_item(ctx, rel, true);
    return true;
}

bool ae_ensure_dir_path(AeExtractCtx *ctx, const wchar_t *rel, bool want_dir)
{
    wchar_t full[AE_PATH_CHARS];
    wchar_t *tmp;
    size_t len;
    size_t i;
    bool ok = true;

    if (ctx == NULL || rel == NULL) {
        return false;
    }
    len = wcslen(rel);
    if (len == 0) {
        return true;
    }
    tmp = ae_wcsdup(rel);
    if (tmp == NULL) {
        ctx->io_error = true;
        ae_set_error(ctx->error, AE_ERROR_CHARS, L"out of memory");
        return false;
    }
    for (i = 0; i <= len; i++) {
        if (tmp[i] == L'\\' || tmp[i] == L'\0') {
            bool is_last = (tmp[i] == L'\0');

            if (tmp[i] == L'\\') {
                tmp[i] = L'\0';
            }
            if (i > 0 && (!is_last || want_dir)) {
                ae_path_join(full, AE_PATH_CHARS, ctx->dest, tmp);
                if (!ae_ensure_one(ctx, full, tmp)) {
                    ok = false;
                    break;
                }
            }
            if (is_last) {
                break;
            }
        }
    }
    free(tmp);
    return ok;
}
