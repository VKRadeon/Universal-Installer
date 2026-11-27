/*
 * text_encoding.c - UTF-8/UTF-16/CP1251 decoding for installer text files.
 *
 * Detection order (matches the contract in text_encoding.h):
 *   1. EF BB BF  -> UTF-8 with the BOM stripped
 *   2. FF FE     -> UTF-16LE (BOM stripped)
 *   3. FE FF     -> UTF-16BE (BOM stripped)
 *   4. BOM-less input whose odd bytes are all zero -> UTF-16LE
 *   5. strict UTF-8 (MultiByteToWideChar + MB_ERR_INVALID_CHARS)
 *   6. Windows-1251
 */

#include "text_encoding.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/*
 * Allocate room for `units` characters.  Callers reserve twice the decoded
 * length so that te_normalise_newlines() can expand LF into CRLF in place.
 */
static wchar_t *te_alloc(size_t units)
{
    wchar_t *buffer;

    if (units > (SIZE_MAX / sizeof(wchar_t)) - 2) {
        return NULL;
    }
    buffer = (wchar_t *)malloc((units + 1) * sizeof(wchar_t));
    if (buffer != NULL) {
        buffer[0] = L'\0';
    }
    return buffer;
}

/*
 * Convert every lone LF into CRLF.  Works backwards so that the expansion
 * never overwrites input that has not been read yet; the buffer must hold at
 * least 2 * length + 1 characters.
 */
static void te_normalise_newlines(wchar_t *text, size_t length)
{
    size_t read = length;
    size_t write = length;
    size_t i;

    for (i = 0; i < length; ++i) {
        if (text[i] == L'\n' && (i == 0 || text[i - 1] != L'\r')) {
            ++write;
        }
    }
    text[write] = L'\0';
    while (read > 0) {
        wchar_t c = text[--read];
        if (c == L'\n' && (read == 0 || text[read - 1] != L'\r')) {
            text[--write] = L'\n';
            text[--write] = L'\r';
        } else {
            text[--write] = c;
        }
    }
}

static wchar_t *te_from_utf16(const unsigned char *bytes, size_t units,
                              BOOL big_endian)
{
    wchar_t *text;
    size_t i;

    if (units > (SIZE_MAX / 2) - 2) {
        return NULL;
    }
    text = te_alloc(units * 2 + 1);
    if (text == NULL) {
        return NULL;
    }
    for (i = 0; i < units; ++i) {
        unsigned int lo = bytes[i * 2];
        unsigned int hi = bytes[i * 2 + 1];
        text[i] = (wchar_t)(big_endian ? ((lo << 8) | hi) : ((hi << 8) | lo));
    }
    text[units] = L'\0';
    te_normalise_newlines(text, units);
    return text;
}

static wchar_t *te_from_codepage(const unsigned char *bytes, size_t size,
                                 UINT codepage, DWORD flags)
{
    wchar_t *text;
    int needed;

    if (size == 0) {
        return te_alloc(1);
    }
    if (size > (size_t)INT_MAX) {
        return NULL;
    }
    needed = MultiByteToWideChar(codepage, flags, (const char *)bytes,
                                 (int)size, NULL, 0);
    if (needed <= 0) {
        return NULL;
    }
    text = te_alloc((size_t)needed * 2 + 1);
    if (text == NULL) {
        return NULL;
    }
    if (MultiByteToWideChar(codepage, flags, (const char *)bytes, (int)size,
                            text, needed) != needed) {
        free(text);
        return NULL;
    }
    text[needed] = L'\0';
    te_normalise_newlines(text, (size_t)needed);
    return text;
}

/* BOM-less UTF-16LE: even length with zero high bytes in the first bytes. */
static BOOL te_looks_utf16le(const unsigned char *bytes, size_t size)
{
    size_t i;
    size_t limit;

    if (size < 4 || (size % 2) != 0) {
        return FALSE;
    }
    limit = (size < 64) ? size : 64;
    for (i = 1; i < limit; i += 2) {
        if (bytes[i] != 0) {
            return FALSE;
        }
    }
    return TRUE;
}


BOOL text_decode(const void *data, size_t size, wchar_t **text,
                 TextEncoding *encoding)
{
    const unsigned char *bytes = (const unsigned char *)data;
    TextEncoding detected = TEXT_ENC_UTF8;
    size_t offset = 0;
    BOOL wide16 = FALSE;
    BOOL big_endian = FALSE;
    wchar_t *result = NULL;

    if (text == NULL) {
        return FALSE;
    }
    *text = NULL;
    if (encoding != NULL) {
        *encoding = TEXT_ENC_UTF8;
    }
    if (data == NULL && size > 0) {
        return FALSE;
    }
    if (size > TEXT_MAX_BYTES) {
        return FALSE;
    }

    if (size >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
        detected = TEXT_ENC_UTF8_BOM;
        offset = 3;
    } else if (size >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
        detected = TEXT_ENC_UTF16LE;
        wide16 = TRUE;
        offset = 2;
    } else if (size >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) {
        detected = TEXT_ENC_UTF16BE;
        wide16 = TRUE;
        big_endian = TRUE;
        offset = 2;
    } else if (te_looks_utf16le(bytes, size)) {
        detected = TEXT_ENC_UTF16LE;
        wide16 = TRUE;
    }

    if (wide16) {
        result = te_from_utf16(bytes + offset, (size - offset) / 2, big_endian);
    } else {
        result = te_from_codepage(bytes + offset, size - offset, CP_UTF8,
                                  MB_ERR_INVALID_CHARS);
        if (result == NULL) {
            detected = TEXT_ENC_CP1251;
            result = te_from_codepage(bytes + offset, size - offset, 1251, 0);
        }
    }
    if (result == NULL) {
        return FALSE;
    }

    *text = result;
    if (encoding != NULL) {
        *encoding = detected;
    }
    return TRUE;
}

BOOL text_load_file(const wchar_t *path, wchar_t **text,
                    TextEncoding *encoding)
{
    HANDLE file;
    LARGE_INTEGER file_size;
    unsigned char *buffer;
    size_t total = 0;
    size_t expected;
    BOOL ok;

    if (text == NULL) {
        return FALSE;
    }
    *text = NULL;
    if (encoding != NULL) {
        *encoding = TEXT_ENC_UTF8;
    }
    if (path == NULL || path[0] == L'\0') {
        return FALSE;
    }

    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    if (!GetFileSizeEx(file, &file_size) || file_size.QuadPart < 0 ||
        file_size.QuadPart > (LONGLONG)TEXT_MAX_BYTES) {
        CloseHandle(file);
        return FALSE;
    }

    expected = (size_t)file_size.QuadPart;
    buffer = (unsigned char *)malloc(expected + 1);
    if (buffer == NULL) {
        CloseHandle(file);
        return FALSE;
    }
    while (total < expected) {
        DWORD chunk = 0;
        DWORD want = (DWORD)(expected - total);
        if (!ReadFile(file, buffer + total, want, &chunk, NULL) || chunk == 0) {
            free(buffer);
            CloseHandle(file);
            return FALSE;
        }
        total += chunk;
    }
    CloseHandle(file);

    buffer[total] = 0;
    ok = text_decode(buffer, total, text, encoding);
    free(buffer);
    return ok;
}

void text_free(wchar_t *text)
{
    free(text);
}

const wchar_t *text_encoding_name(TextEncoding encoding)
{
    switch (encoding) {
    case TEXT_ENC_UTF8:
        return L"utf-8";
    case TEXT_ENC_UTF8_BOM:
        return L"utf-8-bom";
    case TEXT_ENC_UTF16LE:
        return L"utf-16le";
    case TEXT_ENC_UTF16BE:
        return L"utf-16be";
    case TEXT_ENC_CP1251:
        return L"cp1251";
    default:
        break;
    }
    return L"unknown";
}
