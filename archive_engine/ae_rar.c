/*
 * ae_rar.c - UnRAR64.dll / UnRAR.dll backend.
 *
 * UnRAR does the file creation itself, so this backend only has to sanitize the
 * names, create the parent directories, register the target file for rollback
 * and hand the complete destination name to RARProcessFileW.  Progress comes
 * from the UCM_PROCESSDATA callback, which reports the size of every unpacked
 * block.
 */

#include "ae_internal.h"

#include "../third_party/winrar/unrar.h"

#include <stdlib.h>
#include <string.h>

/* The DLL exports these with the PASCAL convention; on x64 it is the same as
 * the default one, but the typedefs keep the intent explicit. */
typedef HANDLE(PASCAL *AeRarOpenFn)(struct RAROpenArchiveDataEx *data);
typedef int(PASCAL *AeRarCloseFn)(HANDLE arc);
typedef int(PASCAL *AeRarReadFn)(HANDLE arc, struct RARHeaderDataEx *header);
typedef int(PASCAL *AeRarProcessFn)(HANDLE arc, int operation, wchar_t *dest_path,
                                    wchar_t *dest_name);
typedef void(PASCAL *AeRarSetCallbackFn)(HANDLE arc, UNRARCALLBACK callback,
                                         LPARAM user_data);

typedef struct AeRarApi {
    AeRarOpenFn open;
    AeRarCloseFn close;
    AeRarReadFn read;
    AeRarProcessFn process;
    AeRarSetCallbackFn set_callback;
} AeRarApi;

/* Copies a FARPROC into a typed function pointer without a cast (ISO C only
 * guarantees the round trip through memcpy). */
static bool ae_rar_proc(HMODULE dll, const char *name, void *out,
                        size_t out_size)
{
    FARPROC proc = GetProcAddress(dll, name);

    if (proc == NULL || out_size != sizeof(proc)) {
        return false;
    }
    memcpy(out, &proc, sizeof(proc));
    return true;
}

static bool ae_rar_api(HMODULE dll, AeRarApi *api)
{
    ZeroMemory(api, sizeof(*api));
    if (!ae_rar_proc(dll, "RAROpenArchiveEx", &api->open, sizeof(api->open)) ||
        !ae_rar_proc(dll, "RARCloseArchive", &api->close, sizeof(api->close)) ||
        !ae_rar_proc(dll, "RARReadHeaderEx", &api->read, sizeof(api->read)) ||
        !ae_rar_proc(dll, "RARProcessFileW", &api->process,
                     sizeof(api->process)) ||
        !ae_rar_proc(dll, "RARSetCallback", &api->set_callback,
                     sizeof(api->set_callback))) {
        return false;
    }
    return true;
}

/* ---- callback ----------------------------------------------------------- */

/*
 * UnRAR hands UCM_CHANGEVOLUMEW a buffer of its own NM (2048) characters that
 * already holds the name it expects and keeps whatever is left there, so the
 * resolved path is written back in place.
 */
#define AE_RAR_VOLUME_CHARS 2048

static int PASCAL ae_rar_callback(UINT msg, LPARAM user, LPARAM p1, LPARAM p2)
{
    AeExtractCtx *ctx = (AeExtractCtx *)(intptr_t)user;

    if (ctx == NULL) {
        return 0;
    }
    switch (msg) {
    case UCM_PROCESSDATA:
        if (ctx->cancelled) {
            return 0;
        }
        if (p2 > 0) {
            ctx->done += (uint64_t)p2;
            /*
             * Without SizeMB the total may be only an estimate: the size
             * pre-scan could read just the volumes that were on hand at that
             * moment, and the first volume's size was used when the set spans
             * several disks.  Growing the total with the bytes that actually
             * arrive keeps the reported progress inside 0..100 %.
             */
            if (ctx->done > ctx->total) {
                ctx->total = ctx->done;
            }
            ae_ctx_progress(ctx, ctx->current_rel);
        }
        return ctx->cancelled ? 0 : 1;
    case UCM_CHANGEVOLUMEW:
        if (p1 != 0 && (int)p2 == RAR_VOL_ASK) {
            wchar_t *name = (wchar_t *)(intptr_t)p1;

            /*
             * The hook looks for the volume on the disks the user inserted and
             * may rewrite the name; UnRAR then continues reading from wherever
             * it now points, so no file is copied.
             */
            if (!ae_volume_resolve(ctx->volume, name, AE_RAR_VOLUME_CHARS)) {
                ctx->missing_volume = true;
                return 0;
            }
        }
        return 1;
    case UCM_CHANGEVOLUME:
        /*
         * ANSI variant, used by older DLLs: the expected name is a char buffer
         * of the same size.  It is converted around the lookup so the wizard
         * still gets to ask for the disk and the path stays usable.
         */
        if (p1 != 0 && (int)p2 == RAR_VOL_ASK) {
            char *name = (char *)(intptr_t)p1;
            wchar_t wide[AE_RAR_VOLUME_CHARS];
            char narrow[AE_RAR_VOLUME_CHARS];

            if (MultiByteToWideChar(CP_ACP, 0, name, -1, wide,
                                    AE_RAR_VOLUME_CHARS) <= 0 ||
                !ae_volume_resolve(ctx->volume, wide, AE_RAR_VOLUME_CHARS) ||
                WideCharToMultiByte(CP_ACP, 0, wide, -1, narrow,
                                    AE_RAR_VOLUME_CHARS, NULL, NULL) <= 0) {
                ctx->missing_volume = true;
                return 0;
            }
            (void)lstrcpynA(name, narrow, AE_RAR_VOLUME_CHARS);
        }
        return 1;
    case UCM_NEEDPASSWORD:
    case UCM_NEEDPASSWORDW:
        return 0; /* encrypted archives are not supported */
    default:
        return 1;
    }
}

/* ---- small helpers ------------------------------------------------------ */

static void ae_rar_name(const struct RARHeaderDataEx *header, wchar_t *out,
                        size_t cap)
{
    out[0] = L'\0';
    if (header->FileNameW[0] != L'\0') {
        ae_copy(out, cap, header->FileNameW);
        return;
    }
    if (header->FileName[0] != '\0' &&
        MultiByteToWideChar(CP_ACP, 0, header->FileName, -1, out,
                            (int)cap) <= 0) {
        out[0] = L'\0';
    }
}

static int ae_rar_open_archive(const wchar_t *path, const AeRarApi *api,
                               unsigned int mode, AeExtractCtx *ctx,
                               HANDLE *out)
{
    struct RAROpenArchiveDataEx data;
    int code;

    ZeroMemory(&data, sizeof(data));
    data.ArcNameW = (wchar_t *)path;
    data.OpenMode = mode;
    if (ctx != NULL) {
        data.Callback = ae_rar_callback;
        data.UserData = (LPARAM)(intptr_t)ctx;
    }
    *out = api->open(&data);
    code = (int)data.OpenResult;
    if (*out == NULL && code == ERAR_SUCCESS) {
        code = ERAR_EOPEN;
    }
    return code;
}

/*
 * True when `path` belongs to a multi-volume set (ROADF_VOLUME).  The archive is
 * opened without a callback, so the check itself never asks for a disk.
 */
static bool ae_rar_is_multivolume(const wchar_t *path, const AeRarApi *api,
                                  bool *out_multivolume)
{
    struct RAROpenArchiveDataEx data;
    HANDLE arc;

    *out_multivolume = false;
    ZeroMemory(&data, sizeof(data));
    data.ArcNameW = (wchar_t *)path;
    data.OpenMode = RAR_OM_LIST;
    arc = api->open(&data);
    if (arc == NULL) {
        return false;
    }
    *out_multivolume = (data.Flags & ROADF_VOLUME) != 0;
    (void)api->close(arc);
    return true;
}

static ArchiveResult ae_rar_map(int code, const AeExtractCtx *ctx)
{
    if (ctx != NULL && ctx->cancelled) {
        return ARCHIVE_ERR_CANCELLED;
    }
    if (ctx != NULL && ctx->missing_volume) {
        return ARCHIVE_ERR_MISSING_VOLUME;
    }
    if (ctx != NULL && ctx->io_error) {
        return ARCHIVE_ERR_IO;
    }
    switch (code) {
    case ERAR_SUCCESS:
        return ARCHIVE_OK;
    case ERAR_EOPEN:
        return ARCHIVE_ERR_MISSING_VOLUME;
    case ERAR_ECREATE:
    case ERAR_EWRITE:
    case ERAR_ECLOSE:
    case ERAR_NO_MEMORY:
        return ARCHIVE_ERR_IO;
    case ERAR_BAD_DATA:
    case ERAR_BAD_ARCHIVE:
    case ERAR_EREAD:
        return ARCHIVE_ERR_CRC_OR_CORRUPT;
    case ERAR_UNKNOWN_FORMAT:
        return ARCHIVE_ERR_UNSUPPORTED;
    case ERAR_MISSING_PASSWORD:
    case ERAR_BAD_PASSWORD:
        return ARCHIVE_ERR_OPEN_FAILED;
    default:
        return ARCHIVE_ERR_OPEN_FAILED;
    }
}

/*
 * Walks the whole archive with RAR_SKIP and sums the unpacked sizes.  `cb_ctx`
 * is optional: when it is not NULL its callback (and therefore the volume
 * prompting) is installed, and missing_volume is left in it when a volume could
 * not be resolved.  ae_rar_extract() always pre-counts with NULL, so a set that
 * spans several disks is only measured up to the headers on hand; *total keeps
 * that partial sum when the function fails and the caller may use it as a
 * starting estimate.
 */
static bool ae_rar_sum(const wchar_t *path, const AeRarApi *api,
                       AeExtractCtx *cb_ctx, uint64_t *total, int *code)
{
    HANDLE arc = NULL;
    struct RARHeaderDataEx header;
    int rc;

    *total = 0;
    rc = ae_rar_open_archive(path, api, RAR_OM_LIST, cb_ctx, &arc);
    if (rc != ERAR_SUCCESS) {
        *code = rc;
        return false;
    }
    for (;;) {
        ZeroMemory(&header, sizeof(header));
        rc = api->read(arc, &header);
        if (rc == ERAR_END_ARCHIVE) {
            rc = ERAR_SUCCESS;
            break;
        }
        if (rc != ERAR_SUCCESS) {
            break;
        }
        if ((header.Flags & RHDF_DIRECTORY) == 0) {
            *total += ((uint64_t)header.UnpSizeHigh << 32) | header.UnpSize;
        }
        rc = api->process(arc, RAR_SKIP, NULL, NULL);
        if (rc != ERAR_SUCCESS) {
            break;
        }
    }
    (void)api->close(arc);
    *code = rc;
    return rc == ERAR_SUCCESS;
}

ArchiveResult ae_rar_get_size(const wchar_t *archive, HMODULE dll,
                              AeVolumeHook *volume, uint64_t *out_size,
                              wchar_t *err_buf, size_t err_buf_len)
{
    AeRarApi api;
    AeExtractCtx listing;
    uint64_t total = 0;
    int code = ERAR_SUCCESS;

    if (out_size != NULL) {
        *out_size = 0;
    }
    if (archive == NULL || dll == NULL || out_size == NULL) {
        ae_set_error(err_buf, err_buf_len, L"invalid RAR request");
        return ARCHIVE_ERR_IO;
    }
    if (!ae_rar_api(dll, &api)) {
        ae_set_error(err_buf, err_buf_len,
                     L"UnRAR64.dll does not export the RAR API");
        return ARCHIVE_ERR_DLL_MISSING;
    }
    /*
     * The listing only needs the callback for UCM_CHANGEVOLUMEW, so a minimal
     * context is enough: it lets the user supply a volume that is not in the
     * folder of the archive.
     */
    ZeroMemory(&listing, sizeof listing);
    listing.volume = volume;
    if (!ae_rar_sum(archive, &api, &listing, &total, &code)) {
        if (listing.missing_volume) {
            ae_set_error(err_buf, err_buf_len,
                         L"volume of \"%ls\" is not available", archive);
            return ARCHIVE_ERR_MISSING_VOLUME;
        }
        ae_set_error(err_buf, err_buf_len,
                     L"UnRAR cannot read \"%ls\" (code %d)", archive, code);
        return ae_rar_map(code, NULL);
    }
    *out_size = total;
    return ARCHIVE_OK;
}

ArchiveResult ae_rar_extract(const wchar_t *archive, HMODULE dll,
                             AeExtractCtx *ctx)
{
    AeRarApi api;
    HANDLE arc = NULL;
    struct RARHeaderDataEx header;
    wchar_t raw[AE_PATH_CHARS];
    wchar_t rel[AE_PATH_CHARS];
    wchar_t full[AE_PATH_CHARS];
    uint64_t total = 0;
    int code = ERAR_SUCCESS;
    int size_code = ERAR_SUCCESS;
    ArchiveResult result;

    if (ctx == NULL || archive == NULL || dll == NULL) {
        if (ctx != NULL) {
            ae_set_error(ctx->error, AE_ERROR_CHARS, L"invalid RAR request");
            ctx->io_error = true;
        }
        return ARCHIVE_ERR_IO;
    }
    if (!ae_rar_api(dll, &api)) {
        ae_set_error(ctx->error, AE_ERROR_CHARS,
                     L"UnRAR64.dll does not export the RAR API");
        return ARCHIVE_ERR_DLL_MISSING;
    }
    /*
     * The unpacked size does not have to be counted first: a manifest may state
     * it ([Package.N] SizeMB), and then RAR_OM_EXTRACT runs straight away.
     *
     * When the size is unknown the pre-count never installs the volume hook:
     * asking for the next disk while only counting would block the UI at 0 %
     * before the first byte is written.  The disk is requested from
     * RAR_OM_EXTRACT instead (UCM_CHANGEVOLUMEW), i.e. exactly when the reader
     * reaches the end of the volume it has.
     */
    if (ctx->total_hint > 0) {
        total = ctx->total_hint;
    } else {
        bool multivolume = false;
        bool identified = ae_rar_is_multivolume(archive, &api, &multivolume);

        if (!ae_rar_sum(archive, &api, NULL, &total, &size_code)) {
            if (identified && multivolume) {
                /*
                 * The next disk is not in the folder of the first volume.  The
                 * pre-scan kept the sum of the headers it could read; when even
                 * those were not available the size of the first volume is a
                 * usable starting value.  Both are estimates only: the totals
                 * are grown by UCM_PROCESSDATA as the missing disks are read,
                 * so extraction starts immediately instead of waiting for the
                 * whole set to be measured.
                 */
                uint64_t first_volume = 0;

                if (total == 0 && ae_path_size(archive, &first_volume)) {
                    total = first_volume;
                }
            } else {
                ae_set_error(ctx->error, AE_ERROR_CHARS,
                             L"UnRAR cannot read \"%ls\" (code %d)", archive,
                             size_code);
                return ae_rar_map(size_code, ctx);
            }
        }
    }
    ctx->total = total;

    code = ae_rar_open_archive(archive, &api, RAR_OM_EXTRACT, ctx, &arc);
    if (code != ERAR_SUCCESS || arc == NULL) {
        ae_set_error(ctx->error, AE_ERROR_CHARS,
                     L"UnRAR cannot open \"%ls\" (code %d)", archive, code);
        if (arc != NULL) {
            (void)api.close(arc);
        }
        return ae_rar_map(code, ctx);
    }
    api.set_callback(arc, ae_rar_callback, (LPARAM)(intptr_t)ctx);

    for (;;) {
        ZeroMemory(&header, sizeof(header));
        code = api.read(arc, &header);
        if (code == ERAR_END_ARCHIVE) {
            code = ERAR_SUCCESS;
            break;
        }
        if (code != ERAR_SUCCESS) {
            break;
        }
        if (ctx->cancelled) {
            code = ERAR_SUCCESS;
            break;
        }
        ae_rar_name(&header, raw, AE_PATH_CHARS);
        if (!ae_sanitize_rel(raw, rel, AE_PATH_CHARS)) {
            code = api.process(arc, RAR_SKIP, NULL, NULL);
            if (code != ERAR_SUCCESS) {
                break;
            }
            continue;
        }
        if ((header.Flags & RHDF_DIRECTORY) != 0) {
            if (!ae_ensure_dir_path(ctx, rel, true)) {
                code = ERAR_SUCCESS;
                break;
            }
            code = api.process(arc, RAR_SKIP, NULL, NULL);
            if (code != ERAR_SUCCESS) {
                break;
            }
            continue;
        }
        if (!ae_ensure_dir_path(ctx, rel, false)) {
            code = ERAR_SUCCESS;
            break;
        }
        ae_path_join(full, AE_PATH_CHARS, ctx->dest, rel);
        if (!ae_ctx_add_file(ctx, full)) {
            ctx->io_error = true;
            ae_set_error(ctx->error, AE_ERROR_CHARS, L"out of memory");
            code = ERAR_SUCCESS;
            break;
        }
        ctx->current_rel = rel;
        ae_ctx_progress(ctx, rel);
        if (ctx->cancelled) {
            code = ERAR_SUCCESS;
            break;
        }
        /*
         * UnRAR uses DestName as the complete target path and ignores
         * DestPath when both are given (RAR 7 dll), so hand it the whole
         * destination file name and let the engine own dest_dir handling.
         */
        code = api.process(arc, RAR_EXTRACT, NULL, full);
        if (code != ERAR_SUCCESS) {
            break;
        }
        ae_ctx_item(ctx, rel, false);
    }
    ctx->current_rel = NULL;
    (void)api.close(arc);

    result = ae_rar_map(code, ctx);
    if (result != ARCHIVE_OK && ctx->error[0] == L'\0') {
        if (result == ARCHIVE_ERR_CANCELLED) {
            ae_set_error(ctx->error, AE_ERROR_CHARS,
                         L"extraction was cancelled");
        } else if (result == ARCHIVE_ERR_MISSING_VOLUME) {
            ae_set_error(ctx->error, AE_ERROR_CHARS,
                         L"archive volume is missing (code %d)", code);
        } else {
            ae_set_error(ctx->error, AE_ERROR_CHARS,
                         L"UnRAR error %d while unpacking \"%ls\"", code,
                         archive);
        }
    }
    return result;
}
