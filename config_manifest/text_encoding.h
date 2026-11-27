/*
 * text_encoding.h - shared text loading for the installer (config + readme).
 *
 * Decodes UTF-8 (with or without BOM), UTF-16LE/BE (BOM) and Windows-1251
 * into a newly allocated wchar_t string.  The result always uses CRLF line
 * endings so that a Win32 EDIT control renders it correctly.
 *
 * Build (mingw-w64):
 *   gcc -std=c11 -Wall -Wextra -Werror -pedantic -DUNICODE -D_UNICODE \
 *       -D_WIN32_WINNT=0x0601 -DWIN32_LEAN_AND_MEAN file.c -ladvapi32
 */

#ifndef TEXT_ENCODING_H
#define TEXT_ENCODING_H

#include <windows.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Largest file the loader accepts; anything bigger is treated as an error. */
#define TEXT_MAX_BYTES (32u * 1024u * 1024u)

typedef enum TextEncoding {
    TEXT_ENC_UTF8 = 0,   /* strict UTF-8, no BOM                       */
    TEXT_ENC_UTF8_BOM,   /* UTF-8 with EF BB BF                        */
    TEXT_ENC_UTF16LE,    /* UTF-16 little endian                       */
    TEXT_ENC_UTF16BE,    /* UTF-16 big endian                          */
    TEXT_ENC_CP1251      /* Windows-1251 fallback                      */
} TextEncoding;

/*
 * Decode `size` bytes at `data`.  On success *text receives a NUL-terminated
 * buffer owned by the caller (release with text_free) and *encoding (optional)
 * receives the detected encoding.  Returns FALSE on allocation failure,
 * oversized input or undecodable UTF-16.
 */
BOOL text_decode(const void *data, size_t size, wchar_t **text,
                 TextEncoding *encoding);

/*
 * Read `path` completely and decode it.  Sets *text to NULL on failure;
 * `encoding` may be NULL.  The file must exist and be readable.
 */
BOOL text_load_file(const wchar_t *path, wchar_t **text,
                    TextEncoding *encoding);

void text_free(wchar_t *text);

/* Stable ASCII name ("utf-8", "cp1251", ...) for logs and diagnostics. */
const wchar_t *text_encoding_name(TextEncoding encoding);

#ifdef __cplusplus
}
#endif

#endif /* TEXT_ENCODING_H */
