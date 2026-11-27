/*
 * manifest.c - reader/writer for uninstall.dat (see manifest.h).
 *
 * The file is plain text so it can be inspected with any editor; only the
 * embedded .reg copies are base64 encoded.  No global state, no console
 * output: every failure is reported through the caller supplied buffer.
 */

#include "manifest.h"
#include "text_encoding.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define MF_B64_CHUNK 72

/* ------------------------------------------------------------------ */
/*  Small string helpers                                               */
/* ------------------------------------------------------------------ */

static wchar_t *mf_strdup(const wchar_t *text)
{
    size_t length;
    wchar_t *copy;

    if (text == NULL) {
        return NULL;
    }
    length = wcslen(text);
    copy = (wchar_t *)malloc((length + 1) * sizeof *copy);
    if (copy != NULL) {
        memcpy(copy, text, (length + 1) * sizeof *copy);
    }
    return copy;
}

static void mf_set_error(wchar_t *error, size_t cap, const wchar_t *format, ...)
{
    va_list args;

    if (error == NULL || cap == 0) {
        return;
    }
    va_start(args, format);
    if (vswprintf(error, cap, format, args) < 0) {
        error[cap - 1] = L'\0';
    }
    va_end(args);
    error[cap - 1] = L'\0';
}

static wchar_t *mf_trim(wchar_t *text)
{
    wchar_t *end;

    while (*text == L' ' || *text == L'\t' || *text == L'\r' ||
           *text == L'\n') {
        ++text;
    }
    end = text + wcslen(text);
    while (end > text && (end[-1] == L' ' || end[-1] == L'\t' ||
                          end[-1] == L'\r' || end[-1] == L'\n')) {
        --end;
    }
    *end = L'\0';
    return text;
}

/* Replace CR/LF so a value always fits on one line. */
static void mf_sanitize(wchar_t *text)
{
    size_t i;

    for (i = 0; text[i] != L'\0'; ++i) {
        if (text[i] == L'\r' || text[i] == L'\n') {
            text[i] = L' ';
        }
    }
}

/* ------------------------------------------------------------------ */
/*  Path arrays                                                        */
/* ------------------------------------------------------------------ */

static BOOL mf_path_exists(wchar_t *const *paths, size_t count,
                           const wchar_t *path)
{
    size_t i;

    for (i = 0; i < count; ++i) {
        if (lstrcmpiW(paths[i], path) == 0) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL mf_path_add(wchar_t ***array, size_t *count, size_t *capacity,
                        const wchar_t *path)
{
    wchar_t **grown;
    wchar_t *copy;

    if (path == NULL || path[0] == L'\0') {
        return FALSE;
    }
    if (mf_path_exists(*array, *count, path)) {
        return TRUE;
    }
    if (*count == *capacity) {
        size_t next = (*capacity == 0) ? 8 : (*capacity * 2);

        grown = (wchar_t **)realloc(*array, next * sizeof *grown);
        if (grown == NULL) {
            return FALSE;
        }
        *array = grown;
        *capacity = next;
    }
    copy = mf_strdup(path);
    if (copy == NULL) {
        return FALSE;
    }
    (*array)[*count] = copy;
    ++*count;
    return TRUE;
}

static void mf_path_free(wchar_t **array, size_t count)
{
    size_t i;

    for (i = 0; i < count; ++i) {
        free(array[i]);
    }
    free(array);
}

/* ------------------------------------------------------------------ */
/*  UTF-8 conversion                                                   */
/* ------------------------------------------------------------------ */

static BOOL mf_wide_to_utf8(const wchar_t *text, char **out)
{
    int needed;
    char *buffer;

    *out = NULL;
    needed = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
    if (needed <= 0) {
        return FALSE;
    }
    buffer = (char *)malloc((size_t)needed);
    if (buffer == NULL) {
        return FALSE;
    }
    if (WideCharToMultiByte(CP_UTF8, 0, text, -1, buffer, needed, NULL,
                            NULL) <= 0) {
        free(buffer);
        return FALSE;
    }
    *out = buffer;
    return TRUE;
}

static BOOL mf_utf8_to_wide(const char *text, wchar_t *dest, size_t cap)
{
    int needed;

    if (cap == 0) {
        return FALSE;
    }
    needed = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    if (needed <= 0 || (size_t)needed > cap) {
        return FALSE;
    }
    if (MultiByteToWideChar(CP_UTF8, 0, text, -1, dest, (int)cap) <= 0) {
        return FALSE;
    }
    dest[cap - 1] = L'\0';
    return TRUE;
}

/* ------------------------------------------------------------------ */
/*  Base64                                                             */
/* ------------------------------------------------------------------ */

static const char mf_b64_alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Encode `size` bytes; returns a NUL terminated string or NULL. */
static char *mf_base64_encode(const unsigned char *data, size_t size)
{
    size_t out_size = ((size + 2) / 3) * 4;
    char *out = (char *)malloc(out_size + 1);
    size_t in = 0;
    size_t pos = 0;

    if (out == NULL) {
        return NULL;
    }
    while (in + 3 <= size) {
        unsigned long value = ((unsigned long)data[in] << 16) |
                              ((unsigned long)data[in + 1] << 8) |
                              (unsigned long)data[in + 2];
        out[pos++] = mf_b64_alphabet[(value >> 18) & 0x3F];
        out[pos++] = mf_b64_alphabet[(value >> 12) & 0x3F];
        out[pos++] = mf_b64_alphabet[(value >> 6) & 0x3F];
        out[pos++] = mf_b64_alphabet[value & 0x3F];
        in += 3;
    }
    if (in < size) {
        unsigned long value = (unsigned long)data[in] << 16;
        if (in + 1 < size) {
            value |= (unsigned long)data[in + 1] << 8;
        }
        out[pos++] = mf_b64_alphabet[(value >> 18) & 0x3F];
        out[pos++] = mf_b64_alphabet[(value >> 12) & 0x3F];
        out[pos++] = (in + 1 < size) ? mf_b64_alphabet[(value >> 6) & 0x3F]
                                     : '=';
        out[pos++] = '=';
    }
    out[pos] = '\0';
    return out;
}

static int mf_base64_value(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

/* Decode into a freshly allocated buffer; empty input yields NULL/0. */
static BOOL mf_base64_decode(const char *text, unsigned char **out,
                             size_t *out_size)
{
    size_t length = strlen(text);
    size_t capacity;
    unsigned char *buffer;
    size_t pos = 0;
    size_t i;

    *out = NULL;
    *out_size = 0;
    if (length == 0) {
        return TRUE;
    }
    if (length % 4 != 0) {
        return FALSE;
    }
    capacity = (length / 4) * 3;
    buffer = (unsigned char *)malloc(capacity);
    if (buffer == NULL) {
        return FALSE;
    }
    for (i = 0; i < length; i += 4) {
        int a = mf_base64_value(text[i]);
        int b = mf_base64_value(text[i + 1]);
        int c = (text[i + 2] == '=') ? 0 : mf_base64_value(text[i + 2]);
        int d = (text[i + 3] == '=') ? 0 : mf_base64_value(text[i + 3]);
        unsigned long value;

        if (a < 0 || b < 0 || c < 0 || d < 0) {
            free(buffer);
            return FALSE;
        }
        value = ((unsigned long)a << 18) | ((unsigned long)b << 12) |
                ((unsigned long)c << 6) | (unsigned long)d;
        buffer[pos++] = (unsigned char)((value >> 16) & 0xFF);
        if (text[i + 2] != '=') {
            buffer[pos++] = (unsigned char)((value >> 8) & 0xFF);
        }
        if (text[i + 3] != '=') {
            buffer[pos++] = (unsigned char)(value & 0xFF);
        }
    }
    *out = buffer;
    *out_size = pos;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/*  Public record management                                           */
/* ------------------------------------------------------------------ */

void manifest_init(InstallManifest *manifest)
{
    if (manifest == NULL) {
        return;
    }
    memset(manifest, 0, sizeof *manifest);
    manifest->language = CFG_LANG_AUTO;
}

void manifest_free(InstallManifest *manifest)
{
    size_t i;

    if (manifest == NULL) {
        return;
    }
    mf_path_free(manifest->shortcuts, manifest->shortcut_count);
    mf_path_free(manifest->dirs, manifest->dir_count);
    mf_path_free(manifest->files, manifest->file_count);
    for (i = 0; i < manifest->reg_file_count; ++i) {
        free(manifest->reg_files[i].data);
    }
    manifest_init(manifest);
}

BOOL manifest_add_shortcut(InstallManifest *manifest, const wchar_t *path)
{
    if (manifest == NULL) {
        return FALSE;
    }
    return mf_path_add(&manifest->shortcuts, &manifest->shortcut_count,
                       &manifest->shortcut_capacity, path);
}

BOOL manifest_add_dir(InstallManifest *manifest, const wchar_t *path)
{
    if (manifest == NULL) {
        return FALSE;
    }
    return mf_path_add(&manifest->dirs, &manifest->dir_count,
                       &manifest->dir_capacity, path);
}

BOOL manifest_add_file(InstallManifest *manifest, const wchar_t *path)
{
    if (manifest == NULL) {
        return FALSE;
    }
    return mf_path_add(&manifest->files, &manifest->file_count,
                       &manifest->file_capacity, path);
}

BOOL manifest_add_reg_file(InstallManifest *manifest, const wchar_t *name,
                           const void *data, size_t size)
{
    ManifestRegFile *entry;
    unsigned char *copy = NULL;

    if (manifest == NULL || name == NULL || name[0] == L'\0') {
        return FALSE;
    }
    if (manifest->reg_file_count >= MANIFEST_MAX_REG_FILES) {
        return FALSE;
    }
    if (size > 0) {
        if (data == NULL) {
            return FALSE;
        }
        copy = (unsigned char *)malloc(size);
        if (copy == NULL) {
            return FALSE;
        }
        memcpy(copy, data, size);
    }
    entry = &manifest->reg_files[manifest->reg_file_count];
    memset(entry, 0, sizeof *entry);
    lstrcpynW(entry->name, name, CFG_NAME_CAP);
    entry->data = copy;
    entry->size = size;
    ++manifest->reg_file_count;
    return TRUE;
}
/* ------------------------------------------------------------------ */
/*  Writer                                                             */
/* ------------------------------------------------------------------ */

typedef struct MfText {
    wchar_t *data;
    size_t length;
    size_t capacity;
    BOOL failed;
} MfText;

static void mf_text_append(MfText *text, const wchar_t *value)
{
    size_t length;

    if (text->failed || value == NULL) {
        return;
    }
    length = wcslen(value);
    if (text->length + length + 1 > text->capacity) {
        size_t next = (text->capacity == 0) ? 4096 : text->capacity;
        wchar_t *grown;

        while (next < text->length + length + 1) {
            next *= 2;
        }
        grown = (wchar_t *)realloc(text->data, next * sizeof *grown);
        if (grown == NULL) {
            text->failed = TRUE;
            return;
        }
        text->data = grown;
        text->capacity = next;
    }
    memcpy(text->data + text->length, value,
           (length + 1) * sizeof *value);
    text->length += length;
}

static void mf_text_line(MfText *text, const wchar_t *key,
                         const wchar_t *value)
{
    wchar_t clean[CFG_PATH_CAP + CFG_TEXT_CAP];

    lstrcpynW(clean, value != NULL ? value : L"",
              CFG_PATH_CAP + CFG_TEXT_CAP);
    mf_sanitize(clean);
    mf_text_append(text, key);
    mf_text_append(text, L"=");
    mf_text_append(text, clean);
    mf_text_append(text, L"\r\n");
}

/* Append an ASCII string (base64 output) in bounded chunks. */
static void mf_text_append_ascii(MfText *text, const char *value)
{
    wchar_t wide[MF_B64_CHUNK + 1];

    while (value != NULL && *value != '\0') {
        size_t i = 0;

        while (i < MF_B64_CHUNK && value[i] != '\0') {
            wide[i] = (wchar_t)(unsigned char)value[i];
            ++i;
        }
        wide[i] = L'\0';
        mf_text_append(text, wide);
        value += i;
    }
}

static void mf_text_reg_file(MfText *text, const ManifestRegFile *reg)
{
    char *name_utf8 = NULL;
    char *name_b64 = NULL;
    char *data_b64 = NULL;

    if (!mf_wide_to_utf8(reg->name, &name_utf8)) {
        text->failed = TRUE;
        return;
    }
    name_b64 = mf_base64_encode((const unsigned char *)name_utf8,
                                strlen(name_utf8));
    free(name_utf8);
    if (name_b64 == NULL) {
        text->failed = TRUE;
        return;
    }
    mf_text_append(text, L"RegFileName=");
    mf_text_append_ascii(text, name_b64);
    mf_text_append(text, L"\r\n");
    free(name_b64);

    if (reg->size > 0) {
        data_b64 = mf_base64_encode(reg->data, reg->size);
        if (data_b64 == NULL) {
            text->failed = TRUE;
            return;
        }
    }
    if (data_b64 != NULL) {
        size_t length = strlen(data_b64);
        size_t offset;

        for (offset = 0; offset < length; offset += MF_B64_CHUNK) {
            wchar_t wide[MF_B64_CHUNK + 1];
            size_t chunk = length - offset;
            size_t i;

            if (chunk > MF_B64_CHUNK) {
                chunk = MF_B64_CHUNK;
            }
            for (i = 0; i < chunk; ++i) {
                wide[i] = (wchar_t)(unsigned char)data_b64[offset + i];
            }
            wide[chunk] = L'\0';
            mf_text_append(text, L"RegFileData=");
            mf_text_append(text, wide);
            mf_text_append(text, L"\r\n");
        }
        free(data_b64);
    }
    mf_text_append(text, L"RegFileEnd=1\r\n");
}
static BOOL mf_write_bytes(const wchar_t *path, const char *data, size_t size,
                           wchar_t *error, size_t error_cap)
{
    wchar_t temp[CFG_PATH_CAP + 8];
    HANDLE file;
    DWORD written = 0;
    BOOL ok;
    DWORD last_error;

    if (swprintf(temp, CFG_PATH_CAP + 8, L"%ls.tmp", path) < 0) {
        mf_set_error(error, error_cap, L"Слишком длинный путь: %ls", path);
        return FALSE;
    }
    file = CreateFileW(temp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        mf_set_error(error, error_cap,
                     L"Не удалось создать %ls (код %lu).", temp,
                     (unsigned long)GetLastError());
        return FALSE;
    }
    ok = WriteFile(file, data, (DWORD)size, &written, NULL) &&
         written == (DWORD)size;
    if (!ok) {
        last_error = GetLastError();
        CloseHandle(file);
        DeleteFileW(temp);
        mf_set_error(error, error_cap,
                     L"Не удалось записать %ls (код %lu).", temp,
                     (unsigned long)last_error);
        return FALSE;
    }
    CloseHandle(file);
    if (!MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING)) {
        last_error = GetLastError();
        DeleteFileW(temp);
        mf_set_error(error, error_cap,
                     L"Не удалось сохранить %ls (код %lu).", path,
                     (unsigned long)last_error);
        return FALSE;
    }
    return TRUE;
}

BOOL manifest_write(const InstallManifest *manifest, const wchar_t *path,
                    wchar_t *error, size_t error_cap)
{
    MfText text;
    char *utf8 = NULL;
    char *file_data;
    size_t utf8_size;
    size_t i;
    BOOL ok;

    if (error != NULL && error_cap > 0) {
        error[0] = L'\0';
    }
    if (manifest == NULL || path == NULL || path[0] == L'\0') {
        mf_set_error(error, error_cap, L"Данные удаления: неверный аргумент.");
        return FALSE;
    }
    memset(&text, 0, sizeof text);
    mf_text_append(&text, L"InstallerProjectUninstall=1\r\n");
    mf_text_line(&text, L"AppName", manifest->app_name);
    mf_text_line(&text, L"AppVersion", manifest->app_version);
    mf_text_line(&text, L"Publisher", manifest->publisher);
    mf_text_line(&text, L"InstallDir", manifest->install_dir);
    mf_text_line(&text, L"StartMenuDir", manifest->start_menu_dir);
    mf_text_line(&text, L"Language",
                 manifest->language == CFG_LANG_RU ? L"ru" :
                 manifest->language == CFG_LANG_EN ? L"en" : L"auto");
    mf_text_line(&text, L"NeedsAdmin", manifest->needs_admin ? L"1" : L"0");

    for (i = 0; i < manifest->shortcut_count; ++i) {
        mf_text_line(&text, L"Shortcut", manifest->shortcuts[i]);
    }
    for (i = 0; i < manifest->dir_count; ++i) {
        mf_text_line(&text, L"Dir", manifest->dirs[i]);
    }
    for (i = 0; i < manifest->file_count; ++i) {
        mf_text_line(&text, L"File", manifest->files[i]);
    }
    for (i = 0; i < manifest->reg_file_count; ++i) {
        mf_text_reg_file(&text, &manifest->reg_files[i]);
    }

    ok = !text.failed;
    if (!ok) {
        mf_set_error(error, error_cap,
                     L"Недостаточно памяти для данных удаления.");
    }
    if (ok && !mf_wide_to_utf8(text.data != NULL ? text.data : L"", &utf8)) {
        mf_set_error(error, error_cap,
                     L"Не удалось закодировать данные удаления.");
        ok = FALSE;
    }
    free(text.data);
    if (!ok) {
        free(utf8);
        return FALSE;
    }
    utf8_size = strlen(utf8);
    file_data = (char *)malloc(utf8_size + 3);
    if (file_data == NULL) {
        free(utf8);
        mf_set_error(error, error_cap,
                     L"Недостаточно памяти для данных удаления.");
        return FALSE;
    }
    file_data[0] = (char)0xEF;
    file_data[1] = (char)0xBB;
    file_data[2] = (char)0xBF;
    memcpy(file_data + 3, utf8, utf8_size);
    free(utf8);
    ok = mf_write_bytes(path, file_data, utf8_size + 3, error, error_cap);
    free(file_data);
    return ok;
}
/* ------------------------------------------------------------------ */
/*  Reader                                                             */
/* ------------------------------------------------------------------ */

/* Split `line` in place at the first '='; trims both halves. */
static BOOL mf_split_line(wchar_t *line, wchar_t **key, wchar_t **value)
{
    wchar_t *equals = wcschr(line, L'=');

    if (equals == NULL) {
        return FALSE;
    }
    *equals = L'\0';
    *key = mf_trim(line);
    *value = mf_trim(equals + 1);
    return (*key)[0] != L'\0';
}

static BOOL mf_append_bytes(unsigned char **buffer, size_t *size,
                            const unsigned char *extra, size_t extra_size)
{
    unsigned char *grown;

    if (extra_size == 0) {
        return TRUE;
    }
    grown = (unsigned char *)realloc(*buffer, *size + extra_size);
    if (grown == NULL) {
        return FALSE;
    }
    memcpy(grown + *size, extra, extra_size);
    *buffer = grown;
    *size += extra_size;
    return TRUE;
}

/* Decode the base64 part of `value`; empty input yields NULL/0. */
static BOOL mf_decode_into(const wchar_t *value, unsigned char **out,
                           size_t *out_size)
{
    char *utf8;
    BOOL ok;

    if (!mf_wide_to_utf8(value, &utf8)) {
        return FALSE;
    }
    ok = mf_base64_decode(utf8, out, out_size);
    free(utf8);
    return ok;
}

BOOL manifest_read(const wchar_t *path, InstallManifest *manifest,
                   wchar_t *error, size_t error_cap)
{
    wchar_t *text = NULL;
    wchar_t *line;
    TextEncoding encoding = TEXT_ENC_UTF8;
    wchar_t pending_name[CFG_NAME_CAP];
    unsigned char *pending_data = NULL;
    size_t pending_size = 0;
    BOOL pending = FALSE;
    BOOL header = FALSE;
    BOOL ok = TRUE;
    unsigned int line_no = 0;

    if (error != NULL && error_cap > 0) {
        error[0] = L'\0';
    }
    if (manifest == NULL || path == NULL || path[0] == L'\0') {
        mf_set_error(error, error_cap, L"Данные удаления: неверный аргумент.");
        return FALSE;
    }
    manifest_init(manifest);
    pending_name[0] = L'\0';
    if (!text_load_file(path, &text, &encoding)) {
        mf_set_error(error, error_cap,
                     L"Не удалось прочитать файл данных удаления:\n%ls\n"
                     L"Код ошибки Windows: %lu.",
                     path, (unsigned long)GetLastError());
        return FALSE;
    }

    line = text;
    while (line != NULL && ok) {
        wchar_t *next = wcschr(line, L'\n');
        wchar_t *key;
        wchar_t *value;

        if (next != NULL) {
            *next = L'\0';
            ++next;
        }
        ++line_no;
        line = mf_trim(line);
        if (line[0] == L'\0' || line[0] == L';' || line[0] == L'#') {
            line = next;
            continue;
        }
        if (!mf_split_line(line, &key, &value)) {
            ok = FALSE;
            mf_set_error(error, error_cap,
                         L"Строка %u: повреждён файл данных удаления.",
                         line_no);
            break;
        }
        if (!header) {
            if (lstrcmpiW(key, L"InstallerProjectUninstall") == 0 &&
                wcscmp(value, L"1") == 0) {
                header = TRUE;
            } else {
                ok = FALSE;
                mf_set_error(error, error_cap,
                             L"Файл %ls не является данными удаления.", path);
            }
            line = next;
            continue;
        }

        if (lstrcmpiW(key, L"AppName") == 0) {
            lstrcpynW(manifest->app_name, value, CFG_NAME_CAP);
        } else if (lstrcmpiW(key, L"AppVersion") == 0) {
            lstrcpynW(manifest->app_version, value, CFG_NAME_CAP);
        } else if (lstrcmpiW(key, L"Publisher") == 0) {
            lstrcpynW(manifest->publisher, value, CFG_TEXT_CAP);
        } else if (lstrcmpiW(key, L"InstallDir") == 0) {
            lstrcpynW(manifest->install_dir, value, CFG_PATH_CAP);
        } else if (lstrcmpiW(key, L"StartMenuDir") == 0) {
            lstrcpynW(manifest->start_menu_dir, value, CFG_PATH_CAP);
        } else if (lstrcmpiW(key, L"Language") == 0) {
            manifest->language = cfg_parse_language(value, CFG_LANG_AUTO);
        } else if (lstrcmpiW(key, L"NeedsAdmin") == 0) {
            manifest->needs_admin = cfg_parse_bool(value, FALSE);
        } else if (lstrcmpiW(key, L"Shortcut") == 0) {
            if (!manifest_add_shortcut(manifest, value)) {
                ok = FALSE;
                mf_set_error(error, error_cap,
                             L"Строка %u: недостаточно памяти.", line_no);
            }
        } else if (lstrcmpiW(key, L"Dir") == 0) {
            if (!manifest_add_dir(manifest, value)) {
                ok = FALSE;
                mf_set_error(error, error_cap,
                             L"Строка %u: недостаточно памяти.", line_no);
            }
        } else if (lstrcmpiW(key, L"File") == 0) {
            if (!manifest_add_file(manifest, value)) {
                ok = FALSE;
                mf_set_error(error, error_cap,
                             L"Строка %u: недостаточно памяти.", line_no);
            }
        } else if (lstrcmpiW(key, L"RegFileName") == 0) {
            unsigned char *raw = NULL;
            size_t raw_size = 0;

            free(pending_data);
            pending_data = NULL;
            pending_size = 0;
            pending = FALSE;
            if (!mf_decode_into(value, &raw, &raw_size) || raw == NULL ||
                !mf_utf8_to_wide((const char *)raw, pending_name,
                                 CFG_NAME_CAP)) {
                ok = FALSE;
                mf_set_error(error, error_cap,
                             L"Строка %u: повреждено имя .reg файла.", line_no);
            } else {
                pending = TRUE;
            }
            free(raw);
        } else if (lstrcmpiW(key, L"RegFileData") == 0) {
            unsigned char *raw = NULL;
            size_t raw_size = 0;

            if (!pending || !mf_decode_into(value, &raw, &raw_size)) {
                free(raw);
                ok = FALSE;
                mf_set_error(error, error_cap,
                             L"Строка %u: повреждены данные .reg файла.",
                             line_no);
            } else if (!mf_append_bytes(&pending_data, &pending_size, raw,
                                        raw_size)) {
                free(raw);
                ok = FALSE;
                mf_set_error(error, error_cap,
                             L"Строка %u: недостаточно памяти.", line_no);
            } else {
                free(raw);
            }
        } else if (lstrcmpiW(key, L"RegFileEnd") == 0) {
            if (pending) {
                if (!manifest_add_reg_file(manifest, pending_name,
                                           pending_data, pending_size)) {
                    ok = FALSE;
                    mf_set_error(error, error_cap,
                                 L"Строка %u: слишком много .reg файлов.",
                                 line_no);
                }
                pending = FALSE;
                free(pending_data);
                pending_data = NULL;
                pending_size = 0;
                pending_name[0] = L'\0';
            }
        }
        line = next;
    }
    if (ok && pending) {
        /* Tolerate a missing RegFileEnd: keep what was read so far. */
        if (!manifest_add_reg_file(manifest, pending_name, pending_data,
                                   pending_size)) {
            ok = FALSE;
            mf_set_error(error, error_cap,
                         L"Слишком много .reg файлов в данных удаления.");
        }
    }
    free(pending_data);
    text_free(text);
    if (!ok) {
        manifest_free(manifest);
        return FALSE;
    }
    if (!header) {
        mf_set_error(error, error_cap,
                     L"Файл %ls не является данными удаления.", path);
        manifest_free(manifest);
        return FALSE;
    }
    return TRUE;
}

BOOL manifest_exists(const wchar_t *path)
{
    DWORD attributes;

    if (path == NULL || path[0] == L'\0') {
        return FALSE;
    }
    attributes = GetFileAttributesW(path);
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

BOOL manifest_remove(const wchar_t *path)
{
    DWORD last_error;

    if (path == NULL || path[0] == L'\0') {
        return FALSE;
    }
    if (DeleteFileW(path)) {
        return TRUE;
    }
    last_error = GetLastError();
    return last_error == ERROR_FILE_NOT_FOUND ||
           last_error == ERROR_PATH_NOT_FOUND;
}





