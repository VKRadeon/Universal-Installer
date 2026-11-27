/*
 * archive_engine.c - public API, DLL lookup and RAR backend dispatch.
 *
 * UnRAR64.dll is the only engine: the installer supports RAR (including
 * multi-volume sets) and detects the format from the first bytes of the file,
 * so a package does not have to declare its format and a misnamed file still
 * works.  Any other container is reported as ARCHIVE_ERR_UNSUPPORTED.
 */

#include "ae_internal.h"

#include <string.h>

static const wchar_t *const g_ae_rar_names[] = {L"UnRAR64.dll", L"UnRAR.dll",
                                                NULL};

/* ---- DLL lookup --------------------------------------------------------- */

static HMODULE ae_try_dll(const wchar_t *dir, const wchar_t *name)
{
    wchar_t full[AE_PATH_CHARS];
    HMODULE dll;

    if (dir == NULL || dir[0] == L'\0' || name == NULL) {
        return NULL;
    }
    ae_path_join(full, AE_PATH_CHARS, dir, name);
    if (ae_path_is_absolute(full)) {
        dll = LoadLibraryExW(full, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    } else {
        dll = LoadLibraryW(full);
    }
    return dll;
}

HMODULE ae_load_dll(const wchar_t *dll_dir, const wchar_t *subdir,
                    const wchar_t *const *names, wchar_t *err_buf,
                    size_t err_buf_len)
{
    wchar_t dirs[6][AE_PATH_CHARS];
    wchar_t exe[AE_PATH_CHARS];
    wchar_t cwd[AE_PATH_CHARS];
    wchar_t tmp[AE_PATH_CHARS];
    wchar_t tmp2[AE_PATH_CHARS];
    size_t count = 0;
    size_t i;
    size_t n;
    HMODULE dll = NULL;

    if (names == NULL || names[0] == NULL || subdir == NULL) {
        ae_set_error(err_buf, err_buf_len, L"invalid DLL request");
        return NULL;
    }
    ae_exe_dir(exe, AE_PATH_CHARS);
    if (GetCurrentDirectoryW((DWORD)AE_PATH_CHARS, cwd) == 0) {
        cwd[0] = L'\0';
    }
    if (dll_dir != NULL && dll_dir[0] != L'\0') {
        ae_copy(dirs[count++], AE_PATH_CHARS, dll_dir);
    }
    if (exe[0] != L'\0') {
        ae_copy(dirs[count++], AE_PATH_CHARS, exe);
        ae_path_join(tmp, AE_PATH_CHARS, exe, L"third_party");
        ae_path_join(dirs[count++], AE_PATH_CHARS, tmp, subdir);
        ae_path_join(tmp, AE_PATH_CHARS, exe, L"..");
        ae_path_join(tmp2, AE_PATH_CHARS, tmp, L"third_party");
        ae_path_join(dirs[count++], AE_PATH_CHARS, tmp2, subdir);
    }
    if (cwd[0] != L'\0') {
        ae_copy(dirs[count++], AE_PATH_CHARS, cwd);
        ae_path_join(tmp, AE_PATH_CHARS, cwd, L"third_party");
        ae_path_join(dirs[count++], AE_PATH_CHARS, tmp, subdir);
    }

    for (i = 0; i < count && dll == NULL; i++) {
        for (n = 0; names[n] != NULL && dll == NULL; n++) {
            dll = ae_try_dll(dirs[i], names[n]);
        }
    }
    if (dll == NULL) {
        /*
         * Self-contained setup.exe: the engine (and its error diagnostic) is
         * stored as RT_RCDATA, extracted to %TEMP% and loaded from there.
         */
        wchar_t embedded_error[AE_ERROR_CHARS];

        embedded_error[0] = L'\0';
        dll = ae_load_embedded_dll(subdir, names, embedded_error,
                                   AE_ERROR_CHARS);
        if (dll != NULL) {
            return dll;
        }
        if (embedded_error[0] != L'\0') {
            ae_set_error(err_buf, err_buf_len,
                         L"cannot load %ls (searched setup.exe folder, "
                         L"third_party\\%ls and the embedded resources; %ls)",
                         names[0], subdir, embedded_error);
        } else {
            ae_set_error(err_buf, err_buf_len,
                         L"cannot load %ls (searched setup.exe folder and "
                         L"third_party\\%ls)",
                         names[0], subdir);
        }
    }
    return dll;
}

/* Public wrapper of ae_embedded.c, declared in archive_engine.h. */
void archive_release_embedded_dlls(void)
{
    ae_release_embedded_dlls();
}

/* ---- format detection --------------------------------------------------- */

static ArchiveResult ae_detect_rar(const wchar_t *path, wchar_t *err_buf,
                                   size_t err_buf_len)
{
    static const unsigned char sig_rar[6] = {'R', 'a', 'r', '!', 0x1A, 0x07};
    unsigned char head[8];
    HANDLE file;
    DWORD got = 0;

    file = ae_open_read(path);
    if (file == NULL || file == INVALID_HANDLE_VALUE) {
        ae_set_error(err_buf, err_buf_len,
                     L"cannot open archive \"%ls\" (error %lu)", path,
                     (unsigned long)GetLastError());
        return ARCHIVE_ERR_OPEN_FAILED;
    }
    ZeroMemory(head, sizeof(head));
    if (!ReadFile(file, head, (DWORD)sizeof(head), &got, NULL)) {
        got = 0;
    }
    ae_close_handle(&file);
    if (got >= 6 && memcmp(head, sig_rar, sizeof(sig_rar)) == 0) {
        return ARCHIVE_OK;
    }
    ae_set_error(err_buf, err_buf_len, L"\"%ls\" is not a RAR archive", path);
    return ARCHIVE_ERR_UNSUPPORTED;
}

/* ---- public API --------------------------------------------------------- */

static ArchiveResult ae_size_backend(const wchar_t *archive_path,
                                     const wchar_t *dll_dir,
                                     AeVolumeHook *volume, uint64_t *out_size,
                                     wchar_t *err_buf, size_t err_buf_len)
{
    HMODULE dll = ae_load_dll(dll_dir, L"winrar", g_ae_rar_names, err_buf,
                              err_buf_len);
    ArchiveResult result;

    if (dll == NULL) {
        return ARCHIVE_ERR_DLL_MISSING;
    }
    result = ae_rar_get_size(archive_path, dll, volume, out_size, err_buf,
                             err_buf_len);
    (void)FreeLibrary(dll);
    return result;
}

ArchiveResult archive_get_unpacked_size(const wchar_t *archive_path,
                                        const wchar_t *dll_dir,
                                        uint64_t *out_size,
                                        archive_volume_fn on_volume_required,
                                        void *volume_user_data,
                                        wchar_t *err_buf,
                                        size_t err_buf_len)
{
    AeVolumeHook volume;
    ArchiveResult result;

    if (err_buf != NULL && err_buf_len > 0) {
        err_buf[0] = L'\0';
    }
    if (out_size != NULL) {
        *out_size = 0;
    }
    if (archive_path == NULL || archive_path[0] == L'\0' || out_size == NULL) {
        ae_set_error(err_buf, err_buf_len, L"invalid archive request");
        return ARCHIVE_ERR_IO;
    }
    ZeroMemory(&volume, sizeof volume);
    volume.fn = on_volume_required;
    volume.user_data = volume_user_data;
    result = ae_detect_rar(archive_path, err_buf, err_buf_len);
    if (result != ARCHIVE_OK) {
        return result;
    }
    return ae_size_backend(archive_path, dll_dir, &volume, out_size, err_buf,
                           err_buf_len);
}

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
                                  size_t err_buf_len)
{
    AeExtractCtx ctx;
    AeVolumeHook volume;
    HMODULE dll = NULL;
    ArchiveResult result;

    ZeroMemory(&volume, sizeof volume);
    volume.fn = on_volume_required;
    volume.user_data = volume_user_data;

    if (err_buf != NULL && err_buf_len > 0) {
        err_buf[0] = L'\0';
    }
    if (archive_path == NULL || archive_path[0] == L'\0' || dest_dir == NULL) {
        ae_set_error(err_buf, err_buf_len, L"invalid archive request");
        return ARCHIVE_ERR_IO;
    }
    if (!ae_ctx_init(&ctx, dest_dir, on_progress, on_item_created, user_data,
                     &volume, ctx.error, AE_ERROR_CHARS)) {
        ae_ctx_free(&ctx);
        return ARCHIVE_ERR_IO;
    }
    /*
     * A size the caller already knows (installer.ini SizeMB) is used as the
     * progress total and lets the backends skip their own pre-scan.
     */
    ctx.total_hint = total_bytes_hint;
    if (total_bytes_hint > 0) {
        ctx.total = total_bytes_hint;
    }

    result = ae_detect_rar(archive_path, ctx.error, AE_ERROR_CHARS);
    if (result == ARCHIVE_OK &&
        !ae_create_dir_tree(ctx.dest, ctx.error, AE_ERROR_CHARS)) {
        result = ARCHIVE_ERR_IO;
    }
    if (result == ARCHIVE_OK) {
        dll = ae_load_dll(dll_dir, L"winrar", g_ae_rar_names, ctx.error,
                          AE_ERROR_CHARS);
        if (dll == NULL) {
            result = ARCHIVE_ERR_DLL_MISSING;
        }
    }
    if (result == ARCHIVE_OK) {
        result = ae_rar_extract(archive_path, dll, &ctx);
    }
    if (result == ARCHIVE_OK) {
        ctx.done = ctx.total; /* make sure the UI ends up at 100 % */
        ae_ctx_progress(&ctx, NULL);
    } else {
        ae_ctx_cleanup(&ctx);
    }
    if (dll != NULL) {
        (void)FreeLibrary(dll);
    }
    ae_copy(err_buf, err_buf_len, ctx.error);
    ae_ctx_free(&ctx);
    return result;
}
