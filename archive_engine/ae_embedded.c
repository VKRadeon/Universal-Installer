/*
 * ae_embedded.c - payload DLL stored as RT_RCDATA inside setup.exe.
 *
 * build.bat embeds third_party\winrar\UnRAR64.dll in the executable
 * (ui_app/app.rc), which turns setup.exe into a single self-contained file.
 * This translation unit writes the resource into a private folder under %TEMP%
 * and loads that copy, because LoadLibraryW cannot map a resource directly.  The
 * folder is removed again by archive_release_embedded_dlls(), so a normal
 * installation leaves no DLLs behind.
 *
 * The extraction is lazy and happens once per process: the path is cached and
 * reused for every archive.  A DLL next to setup.exe still wins, because
 * ae_load_dll() only comes here after its normal search failed.
 */

#include "ae_internal.h"

#include "resource.h"

/* Resources embedded by ui_app/app.rc; the sub folder matches third_party\. */
#define AE_EMBEDDED_DIR_PREFIX L"InstallerSetup_"

typedef struct AeEmbeddedFile {
    const wchar_t *subdir;         /* "winrar", as in third_party          */
    const wchar_t *name;           /* canonical file name                   */
    int resource_id;               /* IDR_DLL_* in ui_app/resource.h        */
    wchar_t path[AE_PATH_CHARS];   /* extracted copy, "" = not extracted    */
} AeEmbeddedFile;

static AeEmbeddedFile g_embedded_files[] = {
    {L"winrar", L"UnRAR64.dll", IDR_DLL_UNRAR, L""}
};

/* %TEMP%\InstallerSetup_<pid>_<n>; empty when it has not been created. */
static wchar_t g_embedded_dir[AE_PATH_CHARS];

static AeEmbeddedFile *ae_embedded_find(const wchar_t *subdir)
{
    size_t i;

    if (subdir == NULL) {
        return NULL;
    }
    for (i = 0; i < sizeof g_embedded_files / sizeof g_embedded_files[0]; ++i) {
        if (lstrcmpiW(g_embedded_files[i].subdir, subdir) == 0) {
            return &g_embedded_files[i];
        }
    }
    return NULL;
}

/*
 * Creates the private folder that receives the extracted DLLs.  The name
 * contains the process id so two setups can run at the same time; the counter
 * covers a leftover folder of an earlier (crashed) run with the same pid.
 */
static bool ae_embedded_dir_create(wchar_t *err_buf, size_t err_buf_len)
{
    wchar_t temp[AE_PATH_CHARS];
    wchar_t leaf[64];
    DWORD temp_len;
    unsigned int attempt;

    if (g_embedded_dir[0] != L'\0') {
        return true;
    }
    temp_len = GetTempPathW((DWORD)(sizeof temp / sizeof temp[0]), temp);
    if (temp_len == 0 || temp_len >= (DWORD)(sizeof temp / sizeof temp[0])) {
        ae_set_error(err_buf, err_buf_len,
                     L"GetTempPathW failed (error %lu)",
                     (unsigned long)GetLastError());
        return false;
    }
    for (attempt = 0; attempt < 100; ++attempt) {
        if (swprintf(leaf, sizeof leaf / sizeof leaf[0], L"%ls%lu_%u",
                     AE_EMBEDDED_DIR_PREFIX,
                     (unsigned long)GetCurrentProcessId(), attempt) < 0) {
            break;
        }
        ae_path_join(g_embedded_dir, AE_PATH_CHARS, temp, leaf);
        if (CreateDirectoryW(g_embedded_dir, NULL)) {
            return true;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            break;
        }
        g_embedded_dir[0] = L'\0';
    }
    ae_set_error(err_buf, err_buf_len,
                 L"cannot create a temporary folder for the embedded DLLs "
                 L"(error %lu)", (unsigned long)GetLastError());
    g_embedded_dir[0] = L'\0';
    return false;
}


/* Writes the RCDATA payload of `file` to its %TEMP% path (once per process). */
static bool ae_embedded_write_resource(AeEmbeddedFile *file, wchar_t *err_buf,
                                       size_t err_buf_len)
{
    HRSRC info;
    HGLOBAL loaded;
    const unsigned char *data;
    DWORD size;
    DWORD offset;
    HANDLE out;

    if (file->path[0] != L'\0' && ae_path_exists(file->path)) {
        return true;
    }
    file->path[0] = L'\0';
    info = FindResourceW(NULL, MAKEINTRESOURCEW(file->resource_id), RT_RCDATA);
    if (info == NULL) {
        ae_set_error(err_buf, err_buf_len,
                     L"setup.exe has no embedded %ls (resource %d); place the "
                     L"DLL next to the executable or in third_party\\%ls",
                     file->name, file->resource_id, file->subdir);
        return false;
    }
    size = SizeofResource(NULL, info);
    loaded = LoadResource(NULL, info);
    data = (loaded != NULL) ? (const unsigned char *)LockResource(loaded)
                            : NULL;
    if (data == NULL || size == 0) {
        ae_set_error(err_buf, err_buf_len,
                     L"cannot read the embedded %ls resource", file->name);
        return false;
    }
    if (!ae_embedded_dir_create(err_buf, err_buf_len)) {
        return false;
    }
    ae_path_join(file->path, AE_PATH_CHARS, g_embedded_dir, file->name);
    out = ae_create_new(file->path);
    if (out == NULL || out == INVALID_HANDLE_VALUE) {
        ae_set_error(err_buf, err_buf_len,
                     L"cannot create \"%ls\" (error %lu)", file->path,
                     (unsigned long)GetLastError());
        file->path[0] = L'\0';
        return false;
    }
    for (offset = 0; offset < size; ) {
        DWORD chunk = size - offset;
        DWORD written = 0;

        if (!WriteFile(out, data + offset, chunk, &written, NULL) ||
            written != chunk) {
            ae_set_error(err_buf, err_buf_len,
                         L"cannot write \"%ls\" (error %lu)", file->path,
                         (unsigned long)GetLastError());
            ae_close_handle(&out);
            (void)ae_delete_file(file->path);
            file->path[0] = L'\0';
            return false;
        }
        offset += written;
    }
    ae_close_handle(&out);
    return true;
}

HMODULE ae_load_embedded_dll(const wchar_t *subdir, const wchar_t *const *names,
                             wchar_t *err_buf, size_t err_buf_len)
{
    AeEmbeddedFile *file = ae_embedded_find(subdir);
    HMODULE dll;

    (void)names;   /* the embedded copy always uses the canonical name */
    if (file == NULL) {
        ae_set_error(err_buf, err_buf_len,
                     L"setup.exe has no embedded DLL for \"%ls\"",
                     (subdir != NULL) ? subdir : L"");
        return NULL;
    }
    if (!ae_embedded_write_resource(file, err_buf, err_buf_len)) {
        return NULL;
    }
    dll = LoadLibraryExW(file->path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (dll == NULL) {
        ae_set_error(err_buf, err_buf_len,
                     L"cannot load the embedded %ls (error %lu)",
                     file->name, (unsigned long)GetLastError());
        (void)ae_delete_file(file->path);
        file->path[0] = L'\0';
    }
    return dll;
}

void ae_release_embedded_dlls(void)
{
    size_t i;

    for (i = 0; i < sizeof g_embedded_files / sizeof g_embedded_files[0]; ++i) {
        if (g_embedded_files[i].path[0] == L'\0') {
            continue;
        }
        /* Best effort: a copy that is still mapped cannot be deleted. */
        (void)ae_delete_file(g_embedded_files[i].path);
        g_embedded_files[i].path[0] = L'\0';
    }
    if (g_embedded_dir[0] != L'\0') {
        (void)ae_delete_dir(g_embedded_dir);
        g_embedded_dir[0] = L'\0';
    }
}
