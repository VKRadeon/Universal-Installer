/*
 * win_reg_parse.c - decoding, lexing and parsing of .reg documents.
 *
 * Implements PROJECT_CONTEXT.md section 7.2 - 7.9 for the C engine.  The
 * parser is pure: it builds a RegPlan (operations in file order plus located
 * diagnostics) and never touches the registry.
 */

#include "win_reg_parse.h"

#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <wchar.h>
#include <strsafe.h>

/* ------------------------------------------------------------------ */
/*  Small utilities                                                    */
/* ------------------------------------------------------------------ */

void wrc_copy_message(wchar_t *destination, size_t capacity,
                      const wchar_t *source)
{
    if (destination == NULL || capacity == 0) {
        return;
    }
    if (source == NULL) {
        destination[0] = L'\0';
        return;
    }
    (void)StringCchCopyW(destination, capacity, source);
}

static BOOL wrc_alloc_string(const wchar_t *source, size_t length,
                             wchar_t **out)
{
    wchar_t *copy;

    if (out == NULL) {
        return FALSE;
    }
    *out = NULL;
    copy = (wchar_t *)malloc((length + 1) * sizeof(wchar_t));
    if (copy == NULL) {
        return FALSE;
    }
    if (length > 0 && source != NULL) {
        memcpy(copy, source, length * sizeof(wchar_t));
    }
    copy[length] = L'\0';
    *out = copy;
    return TRUE;
}

static wchar_t wrc_lower(wchar_t character)
{
    if (character >= L'A' && character <= L'Z') {
        return (wchar_t)(character - L'A' + L'a');
    }
    return character;
}

static BOOL wrc_equals_nocase(const wchar_t *text, size_t length,
                              const wchar_t *token)
{
    size_t index;

    if (token == NULL || wcslen(token) != length) {
        return FALSE;
    }
    for (index = 0; index < length; ++index) {
        if (wrc_lower(text[index]) != wrc_lower(token[index])) {
            return FALSE;
        }
    }
    return TRUE;
}

BOOL wrc_buf_init(WrcBuf *buffer, size_t initial_capacity)
{
    if (buffer == NULL) {
        return FALSE;
    }
    buffer->data = NULL;
    buffer->length = 0;
    buffer->capacity = 0;
    if (initial_capacity == 0) {
        return TRUE;
    }
    buffer->data = (wchar_t *)malloc(initial_capacity * sizeof(wchar_t));
    if (buffer->data == NULL) {
        return FALSE;
    }
    buffer->capacity = initial_capacity;
    buffer->data[0] = L'\0';
    return TRUE;
}

static BOOL wrc_buf_reserve(WrcBuf *buffer, size_t needed)
{
    wchar_t *grown;
    size_t capacity;

    if (buffer == NULL) {
        return FALSE;
    }
    if (needed <= buffer->capacity) {
        return TRUE;
    }
    capacity = buffer->capacity == 0 ? 32 : buffer->capacity;
    while (capacity < needed) {
        if (capacity > ((size_t)-1) / 2 / sizeof(wchar_t)) {
            return FALSE;
        }
        capacity *= 2;
    }
    grown = (wchar_t *)realloc(buffer->data, capacity * sizeof(wchar_t));
    if (grown == NULL) {
        return FALSE;
    }
    buffer->data = grown;
    buffer->capacity = capacity;
    return TRUE;
}

BOOL wrc_buf_append(WrcBuf *buffer, const wchar_t *text, size_t length)
{
    if (buffer == NULL || (text == NULL && length > 0)) {
        return FALSE;
    }
    if (!wrc_buf_reserve(buffer, buffer->length + length + 1)) {
        return FALSE;
    }
    if (length > 0) {
        memcpy(buffer->data + buffer->length, text, length * sizeof(wchar_t));
    }
    buffer->length += length;
    buffer->data[buffer->length] = L'\0';
    return TRUE;
}

BOOL wrc_buf_append_char(WrcBuf *buffer, wchar_t character)
{
    return wrc_buf_append(buffer, &character, 1);
}

wchar_t *wrc_buf_take(WrcBuf *buffer, size_t *length)
{
    wchar_t *result;

    if (buffer == NULL) {
        return NULL;
    }
    result = buffer->data;
    if (length != NULL) {
        *length = buffer->length;
    }
    buffer->data = NULL;
    buffer->length = 0;
    buffer->capacity = 0;
    return result;
}

void wrc_buf_free(WrcBuf *buffer)
{
    if (buffer == NULL) {
        return;
    }
    free(buffer->data);
    buffer->data = NULL;
    buffer->length = 0;
    buffer->capacity = 0;
}

/* ------------------------------------------------------------------ */
/*  Decoding (section 7.2)                                             */
/* ------------------------------------------------------------------ */

/* wchar_t must be UTF-16 for the whole module to make sense. */
typedef char wrc_wchar_is_utf16[(sizeof(wchar_t) == 2) ? 1 : -1];

static RegStatus wrc_fail(RegResult *result, RegStatus status,
                          unsigned int line, const wchar_t *message)
{
    if (result != NULL) {
        result->status = status;
        result->line_number = line;
        wrc_copy_message(result->message, 512, message);
    }
    return status;
}

static BOOL wrc_utf8_decode(const unsigned char *data, size_t size,
                            wchar_t **out, size_t *out_len,
                            size_t *bad_offset)
{
    WrcBuf buffer;
    size_t index = 0;
    BOOL ok = TRUE;

    *out = NULL;
    *out_len = 0;
    if (!wrc_buf_init(&buffer, size + 1)) {
        return FALSE;
    }
    while (index < size && ok) {
        unsigned char lead = data[index];
        unsigned int code = 0;
        size_t extra;
        size_t offset;

        if (lead < 0x80) {
            ok = wrc_buf_append_char(&buffer, (wchar_t)lead);
            index += 1;
            continue;
        }
        if (lead >= 0xC2 && lead <= 0xDF) {
            extra = 1;
            code = (unsigned int)(lead & 0x1F);
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            extra = 2;
            code = (unsigned int)(lead & 0x0F);
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            extra = 3;
            code = (unsigned int)(lead & 0x07);
        } else {
            ok = FALSE;
            break;
        }
        if (index + extra >= size) {
            ok = FALSE;
            break;
        }
        for (offset = 1; offset <= extra; ++offset) {
            unsigned char next = data[index + offset];
            if ((next & 0xC0) != 0x80) {
                ok = FALSE;
                break;
            }
            code = (code << 6) | (unsigned int)(next & 0x3F);
        }
        if (!ok) {
            break;
        }
        /* Reject overlong forms, surrogates and values above U+10FFFF. */
        if ((extra == 2 && code < 0x800) || (extra == 3 && code < 0x10000) ||
            (code >= 0xD800 && code <= 0xDFFF) || code > 0x10FFFF) {
            ok = FALSE;
            break;
        }
        if (code >= 0x10000) {
            unsigned int adjusted = code - 0x10000;
            ok = wrc_buf_append_char(&buffer,
                                     (wchar_t)(0xD800 + (adjusted >> 10))) &&
                 wrc_buf_append_char(&buffer,
                                     (wchar_t)(0xDC00 + (adjusted & 0x3FF)));
        } else {
            ok = wrc_buf_append_char(&buffer, (wchar_t)code);
        }
        index += extra + 1;
    }
    if (!ok) {
        if (bad_offset != NULL) {
            *bad_offset = index;
        }
        wrc_buf_free(&buffer);
        return FALSE;
    }
    *out_len = buffer.length;
    *out = wrc_buf_take(&buffer, NULL);
    wrc_buf_free(&buffer);
    return *out != NULL;
}

/* True when every UTF-16 code unit is properly paired. */
static BOOL wrc_utf16_validate(const wchar_t *text, size_t length,
                               size_t *bad_index)
{
    size_t index = 0;

    while (index < length) {
        wchar_t unit = text[index];
        if (unit >= 0xD800 && unit <= 0xDBFF) {
            if (index + 1 >= length) {
                if (bad_index != NULL) {
                    *bad_index = index;
                }
                return FALSE;
            }
            if (text[index + 1] < 0xDC00 || text[index + 1] > 0xDFFF) {
                if (bad_index != NULL) {
                    *bad_index = index;
                }
                return FALSE;
            }
            index += 2;
            continue;
        }
        if (unit >= 0xDC00 && unit <= 0xDFFF) {
            if (bad_index != NULL) {
                *bad_index = index;
            }
            return FALSE;
        }
        index += 1;
    }
    return TRUE;
}

static BOOL wrc_utf16le_decode(const unsigned char *data, size_t size,
                               wchar_t **out, size_t *out_len,
                               size_t *bad_index)
{
    size_t units = size / 2;
    size_t index;
    wchar_t *text;

    *out = NULL;
    *out_len = 0;
    if (units == 0) {
        return wrc_alloc_string(NULL, 0, out);
    }
    text = (wchar_t *)malloc((units + 1) * sizeof(wchar_t));
    if (text == NULL) {
        return FALSE;
    }
    for (index = 0; index < units; ++index) {
        text[index] = (wchar_t)((unsigned int)data[index * 2] |
                                ((unsigned int)data[index * 2 + 1] << 8));
    }
    text[units] = L'\0';
    if (!wrc_utf16_validate(text, units, bad_index)) {
        free(text);
        return FALSE;
    }
    *out = text;
    *out_len = units;
    return TRUE;
}

static BOOL wrc_utf16be_decode(const unsigned char *data, size_t size,
                               wchar_t **out, size_t *out_len,
                               size_t *bad_index)
{
    size_t units = size / 2;
    size_t index;
    wchar_t *text;

    *out = NULL;
    *out_len = 0;
    text = (wchar_t *)malloc((units + 1) * sizeof(wchar_t));
    if (text == NULL) {
        return FALSE;
    }
    for (index = 0; index < units; ++index) {
        text[index] = (wchar_t)(((unsigned int)data[index * 2] << 8) |
                                (unsigned int)data[index * 2 + 1]);
    }
    text[units] = L'\0';
    if (!wrc_utf16_validate(text, units, bad_index)) {
        free(text);
        return FALSE;
    }
    *out = text;
    *out_len = units;
    return TRUE;
}

static BOOL wrc_cp1251_decode(const unsigned char *data, size_t size,
                              wchar_t **out, size_t *out_len)
{
    int needed;
    wchar_t *text;
    int written;

    *out = NULL;
    *out_len = 0;
    if (size > (size_t)0x7FFFFFFF) {
        return FALSE;
    }
    if (size == 0) {
        return wrc_alloc_string(NULL, 0, out);
    }
    needed = MultiByteToWideChar(1251, 0, (const char *)data, (int)size, NULL,
                                 0);
    if (needed <= 0) {
        return FALSE;
    }
    text = (wchar_t *)malloc(((size_t)needed + 1) * sizeof(wchar_t));
    if (text == NULL) {
        return FALSE;
    }
    written = MultiByteToWideChar(1251, 0, (const char *)data, (int)size, text,
                                  needed);
    if (written <= 0) {
        free(text);
        return FALSE;
    }
    text[written] = L'\0';
    *out = text;
    *out_len = (size_t)written;
    return TRUE;
}

static RegStatus wrc_encoding_ok(RegResult *result, wchar_t *text,
                                 size_t length, wchar_t **out,
                                 size_t *out_len)
{
    *out = text;
    if (out_len != NULL) {
        *out_len = length;
    }
    if (result != NULL) {
        result->status = REG_OK;
        result->line_number = 0;
        result->message[0] = L'\0';
    }
    return REG_OK;
}

static RegStatus wrc_decode_utf8(const unsigned char *data, size_t size,
                                 size_t total, RegResult *result,
                                 wchar_t **out, size_t *out_len)
{
    wchar_t *text = NULL;
    size_t length = 0;
    size_t bad = 0;
    wchar_t message[512];

    if (!wrc_utf8_decode(data, size, &text, &length, &bad)) {
        (void)StringCchPrintfW(message, ARRAYSIZE(message),
                               L"UTF-8 decoding failed at byte %llu of %llu",
                               (unsigned long long)bad,
                               (unsigned long long)total);
        return wrc_fail(result, REG_ERR_ENCODING, 0, message);
    }
    return wrc_encoding_ok(result, text, length, out, out_len);
}

static RegStatus wrc_decode_utf16(const unsigned char *data, size_t size,
                                  BOOL big_endian, RegResult *result,
                                  wchar_t **out, size_t *out_len)
{
    wchar_t *text = NULL;
    size_t length = 0;
    size_t bad = 0;
    wchar_t message[512];
    BOOL ok;

    if (size % 2 != 0) {
        (void)StringCchPrintfW(message, ARRAYSIZE(message),
                               L"%s input has an odd byte length (%llu)",
                               big_endian ? L"UTF-16BE" : L"UTF-16LE",
                               (unsigned long long)size);
        return wrc_fail(result, REG_ERR_ENCODING, 0, message);
    }
    ok = big_endian ? wrc_utf16be_decode(data, size, &text, &length, &bad)
                    : wrc_utf16le_decode(data, size, &text, &length, &bad);
    if (!ok) {
        (void)StringCchPrintfW(message, ARRAYSIZE(message),
                               L"%s decoding failed at code unit %llu",
                               big_endian ? L"UTF-16BE" : L"UTF-16LE",
                               (unsigned long long)bad);
        return wrc_fail(result, REG_ERR_ENCODING, 0, message);
    }
    return wrc_encoding_ok(result, text, length, out, out_len);
}

static RegStatus wrc_decode_ex(const void *data, size_t size,
                               const RegOptions *options, wchar_t **text,
                               size_t *text_len, RegResult *result)
{
    const unsigned char *bytes = (const unsigned char *)data;
    int forced = options == NULL ? 0 : options->forced_encoding;
    size_t skip = 0;
    size_t index;
    wchar_t message[512];

    if (text == NULL || (data == NULL && size > 0)) {
        return wrc_fail(result, REG_ERR_ARGUMENT, 0,
                        L"reg_decode_bytes: invalid argument");
    }
    *text = NULL;
    if (text_len != NULL) {
        *text_len = 0;
    }

    if (forced != 0 && forced != 1251 && forced != 1200 && forced != 1201 &&
        forced != 65001) {
        (void)StringCchPrintfW(message, ARRAYSIZE(message),
                               L"unsupported forced encoding %d", forced);
        return wrc_fail(result, REG_ERR_ARGUMENT, 0, message);
    }

    if (forced == 1251) {
        wchar_t *decoded = NULL;
        size_t length = 0;
        if (!wrc_cp1251_decode(bytes, size, &decoded, &length)) {
            return wrc_fail(result, REG_ERR_MEMORY, 0,
                            L"out of memory while decoding Windows-1251");
        }
        return wrc_encoding_ok(result, decoded, length, text, text_len);
    }
    if (forced == 1200) {
        if (size >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
            skip = 2;
        }
        return wrc_decode_utf16(bytes + skip, size - skip, FALSE, result, text,
                                text_len);
    }
    if (forced == 1201) {
        if (size >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) {
            skip = 2;
        }
        return wrc_decode_utf16(bytes + skip, size - skip, TRUE, result, text,
                                text_len);
    }
    if (forced == 65001) {
        if (size >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB &&
            bytes[2] == 0xBF) {
            skip = 3;
        }
        return wrc_decode_utf8(bytes + skip, size - skip, size, result, text,
                               text_len);
    }

    if (size == 0) {
        wchar_t *empty = NULL;
        if (!wrc_alloc_string(NULL, 0, &empty)) {
            return wrc_fail(result, REG_ERR_MEMORY, 0,
                            L"out of memory while decoding");
        }
        return wrc_encoding_ok(result, empty, 0, text, text_len);
    }
    if (size >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
        return wrc_decode_utf16(bytes + 2, size - 2, FALSE, result, text,
                                text_len);
    }
    if (size >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) {
        return wrc_decode_utf16(bytes + 2, size - 2, TRUE, result, text,
                                text_len);
    }
    if (size >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
        return wrc_decode_utf8(bytes + 3, size - 3, size, result, text,
                               text_len);
    }
    if (size % 2 != 0) {
        (void)StringCchPrintfW(
            message, ARRAYSIZE(message),
            L"unable to determine encoding (odd byte length %llu); save the "
            L"file as UTF-16LE with BOM or as UTF-8",
            (unsigned long long)size);
        return wrc_fail(result, REG_ERR_ENCODING, 0, message);
    }
    if (size >= 4) {
        BOOL wide = TRUE;
        for (index = 1; index < size; index += 2) {
            if (bytes[index] != 0) {
                wide = FALSE;
                break;
            }
        }
        if (wide) {
            return wrc_decode_utf16(bytes, size, FALSE, result, text, text_len);
        }
    }
    return wrc_decode_utf8(bytes, size, size, result, text, text_len);
}

RegStatus reg_decode_bytes(const void *data, size_t size,
                           const RegOptions *options, wchar_t **text,
                           RegResult *result)
{
    if (!wrc_options_validate(options, result)) {
        return REG_ERR_ARGUMENT;
    }
    return wrc_decode_ex(data, size, options, text, NULL, result);
}

void reg_text_free(wchar_t *text)
{
    free(text);
}

/* ------------------------------------------------------------------ */
/*  Roots (section 7.4)                                                */
/* ------------------------------------------------------------------ */

typedef struct WrcRootToken {
    const wchar_t *token;
    RegRoot root;
} WrcRootToken;

static const WrcRootToken WRC_ROOTS[] = {
    { L"HKEY_CLASSES_ROOT", REG_ROOT_HKCR },
    { L"HKCR", REG_ROOT_HKCR },
    { L"HKEY_CURRENT_USER", REG_ROOT_HKCU },
    { L"HKCU", REG_ROOT_HKCU },
    { L"HKEY_LOCAL_MACHINE", REG_ROOT_HKLM },
    { L"HKLM", REG_ROOT_HKLM },
    { L"HKEY_USERS", REG_ROOT_HKU },
    { L"HKU", REG_ROOT_HKU },
    { L"HKEY_CURRENT_CONFIG", REG_ROOT_HKCC },
    { L"HKCC", REG_ROOT_HKCC }
};

BOOL wrc_root_from_token(const wchar_t *token, size_t length, RegRoot *root)
{
    size_t index;

    if (token == NULL || root == NULL) {
        return FALSE;
    }
    for (index = 0; index < ARRAYSIZE(WRC_ROOTS); ++index) {
        if (wrc_equals_nocase(token, length, WRC_ROOTS[index].token)) {
            *root = WRC_ROOTS[index].root;
            return TRUE;
        }
    }
    return FALSE;
}

BOOL wrc_root_needs_admin(RegRoot root)
{
    /* Parity with pyreg2core.RegRoot: HKCR is treated as a user root. */
    return root == REG_ROOT_HKLM || root == REG_ROOT_HKU ||
           root == REG_ROOT_HKCC;
}

const wchar_t *wrc_root_name(RegRoot root)
{
    switch (root) {
    case REG_ROOT_HKCR:
        return L"HKEY_CLASSES_ROOT";
    case REG_ROOT_HKCU:
        return L"HKEY_CURRENT_USER";
    case REG_ROOT_HKLM:
        return L"HKEY_LOCAL_MACHINE";
    case REG_ROOT_HKU:
        return L"HKEY_USERS";
    case REG_ROOT_HKCC:
        return L"HKEY_CURRENT_CONFIG";
    }
    return L"<unknown>";
}

HKEY wrc_root_handle(RegRoot root)
{
    switch (root) {
    case REG_ROOT_HKCR:
        return HKEY_CLASSES_ROOT;
    case REG_ROOT_HKCU:
        return HKEY_CURRENT_USER;
    case REG_ROOT_HKLM:
        return HKEY_LOCAL_MACHINE;
    case REG_ROOT_HKU:
        return HKEY_USERS;
    case REG_ROOT_HKCC:
        return HKEY_CURRENT_CONFIG;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Plan lifetime                                                      */
/* ------------------------------------------------------------------ */

static void wrc_value_clear(RegValue *value)
{
    size_t index;

    if (value == NULL) {
        return;
    }
    free(value->text);
    value->text = NULL;
    value->text_len = 0;
    if (value->items != NULL) {
        for (index = 0; index < value->item_count; ++index) {
            free(value->items[index]);
        }
        free(value->items);
        value->items = NULL;
    }
    free(value->item_lens);
    value->item_lens = NULL;
    value->item_count = 0;
    free(value->bytes);
    value->bytes = NULL;
    value->bytes_size = 0;
}

RegStatus wrc_plan_new(RegPlan **plan, RegResult *result)
{
    RegPlan *created;

    if (plan == NULL) {
        return wrc_fail(result, REG_ERR_ARGUMENT, 0,
                        L"reg_plan_parse: invalid argument");
    }
    *plan = NULL;
    created = (RegPlan *)calloc(1, sizeof(RegPlan));
    if (created == NULL) {
        return wrc_fail(result, REG_ERR_MEMORY, 0,
                        L"out of memory while creating the plan");
    }
    *plan = created;
    return REG_OK;
}

void wrc_plan_free(RegPlan *plan)
{
    size_t index;

    if (plan == NULL) {
        return;
    }
    for (index = 0; index < plan->op_count; ++index) {
        RegOperation *op = &plan->ops[index];
        free(op->path);
        free(op->name);
        wrc_value_clear(&op->value);
    }
    free(plan->ops);
    free(plan->diags);
    free(plan);
}

RegOperation *wrc_plan_add(RegPlan *plan, RegOpKind kind, RegRoot root,
                           unsigned int line, RegResult *result)
{
    RegOperation *op;
    RegOperation *grown;
    size_t capacity;

    if (plan == NULL) {
        (void)wrc_fail(result, REG_ERR_ARGUMENT, 0,
                       L"internal error: no plan for an operation");
        return NULL;
    }
    if (plan->op_count == plan->op_capacity) {
        capacity = plan->op_capacity == 0 ? 16 : plan->op_capacity * 2;
        grown = (RegOperation *)realloc(plan->ops,
                                        capacity * sizeof(RegOperation));
        if (grown == NULL) {
            (void)wrc_fail(result, REG_ERR_MEMORY, line,
                           L"out of memory while adding an operation");
            return NULL;
        }
        plan->ops = grown;
        plan->op_capacity = capacity;
    }
    op = &plan->ops[plan->op_count];
    memset(op, 0, sizeof(*op));
    op->kind = kind;
    op->root = root;
    op->line = line;
    plan->op_count += 1;
    return op;
}

void wrc_plan_emit(RegPlan *plan, const RegOptions *options, BOOL is_error,
                   RegStatus status, unsigned int line,
                   const wchar_t *message)
{
    RegDiagnostic *grown;
    RegDiagnostic *record;
    size_t capacity;

    if (plan == NULL || message == NULL) {
        return;
    }
    if (plan->diag_count == plan->diag_capacity) {
        capacity = plan->diag_capacity == 0 ? 8 : plan->diag_capacity * 2;
        grown = (RegDiagnostic *)realloc(plan->diags,
                                         capacity * sizeof(RegDiagnostic));
        if (grown == NULL) {
            /* Diagnostics are best effort; never fail the parse for them. */
            return;
        }
        plan->diags = grown;
        plan->diag_capacity = capacity;
    }
    record = &plan->diags[plan->diag_count];
    memset(record, 0, sizeof(*record));
    record->status = is_error ? status : REG_OK;
    record->line = line;
    record->is_error = is_error;
    wrc_copy_message(record->message, ARRAYSIZE(record->message), message);
    plan->diag_count += 1;

    if (is_error) {
        if (plan->error_count == 0) {
            plan->first_error_status = status;
            plan->first_error_line = line;
            wrc_copy_message(plan->first_error_message,
                             ARRAYSIZE(plan->first_error_message), message);
        }
        plan->error_count += 1;
    }
    if (options != NULL && options->log_fn != NULL) {
        options->log_fn(is_error ? REG_LOG_ERROR : REG_LOG_WARNING, message,
                        options->log_user);
    }
}

void wrc_plan_finish(RegPlan *plan, RegResult *result)
{
    size_t index;
    BOOL has_admin = FALSE;
    BOOL has_user = FALSE;

    if (plan == NULL) {
        return;
    }
    for (index = 0; index < plan->op_count; ++index) {
        if (wrc_root_needs_admin(plan->ops[index].root)) {
            has_admin = TRUE;
        } else {
            has_user = TRUE;
        }
    }
    plan->needs_admin = has_admin;
    if (has_admin && has_user) {
        plan->mode = REG_MODE_MIXED;
    } else if (has_admin) {
        plan->mode = REG_MODE_HKLM;
    } else if (has_user) {
        plan->mode = REG_MODE_HKCU;
    } else {
        plan->mode = 0;
    }

    if (result == NULL) {
        return;
    }
    result->diagnostics = (unsigned int)plan->diag_count;
    if (plan->error_count > 0) {
        result->status = plan->first_error_status;
        result->line_number = plan->first_error_line;
        wrc_copy_message(result->message, ARRAYSIZE(result->message),
                         plan->first_error_message);
        return;
    }
    result->status = REG_OK;
    result->line_number = 0;
    result->message[0] = L'\0';
}

/* ------------------------------------------------------------------ */
/*  Diagnostic helpers                                                 */
/* ------------------------------------------------------------------ */

static void wrc_error(WrcParser *parser, RegStatus status, unsigned int line,
                      const wchar_t *format, ...)
{
    wchar_t message[512];
    va_list arguments;

    if (parser == NULL || parser->plan == NULL || format == NULL) {
        return;
    }
    va_start(arguments, format);
    (void)StringCchVPrintfW(message, ARRAYSIZE(message), format, arguments);
    va_end(arguments);
    wrc_plan_emit(parser->plan, parser->options, TRUE, status, line, message);
}

static void wrc_warning(WrcParser *parser, unsigned int line,
                        const wchar_t *format, ...)
{
    wchar_t message[512];
    va_list arguments;

    if (parser == NULL || parser->plan == NULL || format == NULL) {
        return;
    }
    va_start(arguments, format);
    (void)StringCchVPrintfW(message, ARRAYSIZE(message), format, arguments);
    va_end(arguments);
    wrc_plan_emit(parser->plan, parser->options, FALSE, REG_OK, line, message);
}

/* ------------------------------------------------------------------ */
/*  Hex payloads (section 7.6)                                         */
/* ------------------------------------------------------------------ */

static BOOL wrc_is_space(wchar_t character)
{
    return character == L' ' || character == L'\t' || character == L'\r' ||
           character == L'\n' || character == L'\v' || character == L'\f';
}

static int wrc_hex_digit(wchar_t character)
{
    if (character >= L'0' && character <= L'9') {
        return (int)(character - L'0');
    }
    if (character >= L'a' && character <= L'f') {
        return (int)(character - L'a') + 10;
    }
    if (character >= L'A' && character <= L'F') {
        return (int)(character - L'A') + 10;
    }
    return -1;
}

RegStatus reg_parse_hex(WrcParser *parser, const wchar_t *payload,
                        size_t length, unsigned int line,
                        unsigned char **out, size_t *out_size)
{
    size_t start = 0;
    size_t end = length;
    size_t index;
    size_t produced = 0;
    unsigned char *bytes = NULL;

    if (out == NULL || out_size == NULL || (payload == NULL && length > 0)) {
        return REG_ERR_ARGUMENT;
    }
    *out = NULL;
    *out_size = 0;

    while (start < end && wrc_is_space(payload[start])) {
        start += 1;
    }
    while (end > start && wrc_is_space(payload[end - 1])) {
        end -= 1;
    }
    if (start == end) {
        return REG_OK;              /* empty payload: zero-length data */
    }

    bytes = (unsigned char *)malloc((end - start) / 2 + 1);
    if (bytes == NULL) {
        wrc_error(parser, REG_ERR_MEMORY, line,
                  L"out of memory while parsing hex data");
        return REG_ERR_MEMORY;
    }

    index = start;
    while (index <= end) {
        size_t token_start = index;
        size_t token_end;
        int high;
        int low;
        size_t digit;

        while (index < end && payload[index] != L',') {
            index += 1;
        }
        token_end = index;
        while (token_start < token_end && wrc_is_space(payload[token_start])) {
            token_start += 1;
        }
        while (token_end > token_start &&
               wrc_is_space(payload[token_end - 1])) {
            token_end -= 1;
        }
        if (token_start == token_end) {
            if (index >= end) {
                wrc_error(parser, REG_ERR_VALUE_DATA, line,
                          L"trailing comma in hex data");
            } else {
                wrc_error(parser, REG_ERR_VALUE_DATA, line,
                          L"empty byte in hex data");
            }
            free(bytes);
            return REG_ERR_VALUE_DATA;
        }
        for (digit = token_start; digit < token_end; ++digit) {
            if (wrc_hex_digit(payload[digit]) < 0) {
                wrc_error(parser, REG_ERR_VALUE_DATA, line,
                          L"invalid hex byte '%.*s' (expected two hexadecimal "
                          L"digits)",
                          (int)(token_end - token_start), payload + token_start);
                free(bytes);
                return REG_ERR_VALUE_DATA;
            }
        }
        if (token_end - token_start != 2) {
            wrc_error(parser, REG_ERR_VALUE_DATA, line,
                      L"hex byte '%.*s' must have exactly two digits",
                      (int)(token_end - token_start), payload + token_start);
            free(bytes);
            return REG_ERR_VALUE_DATA;
        }
        high = wrc_hex_digit(payload[token_start]);
        low = wrc_hex_digit(payload[token_start + 1]);
        bytes[produced] = (unsigned char)((high << 4) | low);
        produced += 1;
        if (index >= end) {
            break;
        }
        index += 1;                 /* skip the comma */
        if (index == end) {
            /* A comma followed only by whitespace is a trailing comma. */
            wrc_error(parser, REG_ERR_VALUE_DATA, line,
                      L"trailing comma in hex data");
            free(bytes);
            return REG_ERR_VALUE_DATA;
        }
    }
    *out = bytes;
    *out_size = produced;
    return REG_OK;
}

/* ------------------------------------------------------------------ */
/*  String escapes (section 7.7)                                       */
/* ------------------------------------------------------------------ */

RegStatus reg_unescape(WrcParser *parser, const wchar_t *text, size_t length,
                       const wchar_t *what, unsigned int line,
                       wchar_t **out, size_t *out_len)
{
    WrcBuf buffer;
    size_t index = 0;
    BOOL ok = TRUE;

    if (out == NULL || out_len == NULL || (text == NULL && length > 0)) {
        return REG_ERR_ARGUMENT;
    }
    *out = NULL;
    *out_len = 0;
    if (!wrc_buf_init(&buffer, length + 1)) {
        wrc_error(parser, REG_ERR_MEMORY, line,
                  L"out of memory while decoding %s", what);
        return REG_ERR_MEMORY;
    }
    while (index < length && ok) {
        wchar_t character = text[index];

        if (character != L'\\') {
            ok = wrc_buf_append_char(&buffer, character);
            index += 1;
            continue;
        }
        if (index + 1 >= length) {
            if (parser != NULL && parser->lenient) {
                wrc_warning(parser, line, L"trailing backslash in %s kept",
                            what);
                ok = wrc_buf_append_char(&buffer, character);
                index += 1;
                continue;
            }
            wrc_error(parser, REG_ERR_PARSE, line,
                      L"invalid escape sequence at the end of %s", what);
            wrc_buf_free(&buffer);
            return REG_ERR_PARSE;
        }
        if (text[index + 1] == L'\\' || text[index + 1] == L'"') {
            ok = wrc_buf_append_char(&buffer, text[index + 1]);
            index += 2;
            continue;
        }
        if (parser != NULL && parser->lenient) {
            wrc_warning(parser, line,
                        L"invalid escape sequence \\%c in %s kept verbatim",
                        text[index + 1], what);
            ok = wrc_buf_append_char(&buffer, character);
            index += 1;
            continue;
        }
        wrc_error(parser, REG_ERR_PARSE, line,
                  L"invalid escape sequence \\%c in %s (only \\\\ and \\\" are "
                  L"defined)",
                  text[index + 1], what);
        wrc_buf_free(&buffer);
        return REG_ERR_PARSE;
    }
    if (!ok) {
        wrc_error(parser, REG_ERR_MEMORY, line,
                  L"out of memory while decoding %s", what);
        wrc_buf_free(&buffer);
        return REG_ERR_MEMORY;
    }
    *out_len = buffer.length;
    *out = wrc_buf_take(&buffer, NULL);
    wrc_buf_free(&buffer);
    if (*out == NULL) {
        wrc_error(parser, REG_ERR_MEMORY, line,
                  L"out of memory while decoding %s", what);
        return REG_ERR_MEMORY;
    }
    return REG_OK;
}

/* ------------------------------------------------------------------ */
/*  Variable expansion (section 7.9)                                   */
/* ------------------------------------------------------------------ */

static BOOL wrc_is_alpha(wchar_t character)
{
    return (character >= L'A' && character <= L'Z') ||
           (character >= L'a' && character <= L'z');
}

static BOOL wrc_is_alnum(wchar_t character)
{
    return wrc_is_alpha(character) ||
           (character >= L'0' && character <= L'9');
}

/*
 * Appends the value of environment variable `name` to `buffer`.
 * Returns 1 when the variable is defined (even when empty), 0 when it is not
 * defined and -1 on allocation failure.
 */
static int wrc_env_append(const wchar_t *name, WrcBuf *buffer)
{
    DWORD needed;
    wchar_t *value;
    DWORD written;
    int result;

    SetLastError(ERROR_SUCCESS);
    needed = GetEnvironmentVariableW(name, NULL, 0);
    if (needed == 0) {
        return GetLastError() == ERROR_SUCCESS ? 1 : 0;
    }
    value = (wchar_t *)malloc((size_t)needed * sizeof(wchar_t));
    if (value == NULL) {
        return -1;
    }
    written = GetEnvironmentVariableW(name, value, needed);
    if (written == 0 || written >= needed) {
        free(value);
        return 0;
    }
    result = wrc_buf_append(buffer, value, (size_t)written) ? 1 : -1;
    free(value);
    return result;
}

typedef struct WrcMarkerVar {
    const wchar_t *marker;
    const wchar_t *variable;
} WrcMarkerVar;

static const WrcMarkerVar WRC_MARKERS[] = {
    { L"<reg2exewinpath>", L"WINDIR" },
    { L"<reg2exesyspath>", L"SYSTEMROOT" },
    { L"<reg2exetemppath>", L"TEMP" },
    { L"<reg2exeprogspath>", L"PROGRAMFILES" },
    { L"<reg2exeappdatapath>", L"APPDATA" },
    { L"<reg2exelocalappdatapath>", L"LOCALAPPDATA" },
    { L"<reg2exeusername>", L"USERNAME" },
    { L"<reg2execomputername>", L"COMPUTERNAME" },
    { L"<reg2exeprofilespath>", L"USERPROFILE" }
};

static const wchar_t *wrc_marker_variable(const wchar_t *marker,
                                          size_t length)
{
    size_t index;

    for (index = 0; index < ARRAYSIZE(WRC_MARKERS); ++index) {
        if (wrc_equals_nocase(marker, length, WRC_MARKERS[index].marker)) {
            return WRC_MARKERS[index].variable;
        }
    }
    return NULL;
}

static RegStatus wrc_expand_percent(const RegOptions *options, BOOL use_env,
                                    const wchar_t *text, size_t length,
                                    WrcBuf *out)
{
    size_t index = 0;

    while (index < length) {
        wchar_t character = text[index];

        if (character == L'%' && index + 1 < length &&
            (wrc_is_alpha(text[index + 1]) || text[index + 1] == L'_')) {
            size_t end = index + 2;
            BOOL replaced = FALSE;

            while (end < length &&
                   (wrc_is_alnum(text[end]) || text[end] == L'_')) {
                end += 1;
            }
            if (end < length && text[end] == L'%') {
                size_t name_len = end - index - 1;
                wchar_t *name = (wchar_t *)malloc((name_len + 1) *
                                                  sizeof(wchar_t));
                if (name == NULL) {
                    return REG_ERR_MEMORY;
                }
                memcpy(name, text + index + 1, name_len * sizeof(wchar_t));
                name[name_len] = L'\0';
                if (wrc_equals_nocase(name, name_len, L"CD") &&
                    options != NULL && options->base_dir != NULL &&
                    options->base_dir[0] != L'\0') {
                    replaced = wrc_buf_append(out, options->base_dir,
                                              wcslen(options->base_dir));
                } else if (use_env) {
                    wchar_t *upper = (wchar_t *)malloc((name_len + 1) *
                                                       sizeof(wchar_t));
                    size_t position;
                    int lookup = 0;
                    if (upper == NULL) {
                        free(name);
                        return REG_ERR_MEMORY;
                    }
                    for (position = 0; position < name_len; ++position) {
                        wchar_t letter = name[position];
                        upper[position] = letter >= L'a' && letter <= L'z'
                                              ? (wchar_t)(letter - L'a' + L'A')
                                              : letter;
                    }
                    upper[name_len] = L'\0';
                    lookup = wrc_env_append(upper, out);
                    free(upper);
                    if (lookup < 0) {
                        free(name);
                        return REG_ERR_MEMORY;
                    }
                    replaced = lookup > 0;
                }
                free(name);
                if (replaced) {
                    index = end + 1;
                    continue;
                }
            }
        }
        if (!wrc_buf_append_char(out, character)) {
            return REG_ERR_MEMORY;
        }
        index += 1;
    }
    return REG_OK;
}

static RegStatus wrc_expand_markers(const RegOptions *options, BOOL use_env,
                                    const wchar_t *text, size_t length,
                                    WrcBuf *out)
{
    size_t index = 0;

    while (index < length) {
        if (text[index] == L'<' && index + 7 < length &&
            wrc_lower(text[index + 1]) == L'r') {
            static const wchar_t PREFIX[] = L"reg2exe";
            size_t const prefix_len = 7;
            size_t position;
            BOOL matches = TRUE;

            for (position = 0; position < prefix_len; ++position) {
                if (wrc_lower(text[index + 1 + position]) != PREFIX[position]) {
                    matches = FALSE;
                    break;
                }
            }
            if (matches) {
                size_t end = index + 1 + prefix_len;

                while (end < length && wrc_is_alpha(text[end])) {
                    end += 1;
                }
                if (end < length && text[end] == L'>') {
                    size_t marker_len = end + 1 - index;
                    const wchar_t *marker = text + index;
                    BOOL replaced = FALSE;

                    if (wrc_equals_nocase(marker, marker_len,
                                          L"<reg2exepath>") &&
                        options != NULL && options->base_dir != NULL &&
                        options->base_dir[0] != L'\0') {
                        replaced = wrc_buf_append(out, options->base_dir,
                                                  wcslen(options->base_dir));
                    } else if (use_env) {
                        const wchar_t *variable = wrc_marker_variable(
                            marker, marker_len);
                        if (variable != NULL) {
                            int lookup = wrc_env_append(variable, out);
                            if (lookup < 0) {
                                return REG_ERR_MEMORY;
                            }
                            replaced = lookup > 0;
                        }
                    }
                    if (replaced) {
                        index = end + 1;
                        continue;
                    }
                }
            }
        }
        if (!wrc_buf_append_char(out, text[index])) {
            return REG_ERR_MEMORY;
        }
        index += 1;
    }
    return REG_OK;
}

RegStatus reg_expand_value(const RegOptions *options, BOOL use_env,
                           const wchar_t *text, size_t length, wchar_t **out,
                           size_t *out_len)
{
    WrcBuf first;
    WrcBuf second;
    BOOL has_percent = FALSE;
    BOOL has_angle = FALSE;
    size_t index;
    RegStatus status;

    if (out == NULL || out_len == NULL || (text == NULL && length > 0)) {
        return REG_ERR_ARGUMENT;
    }
    *out = NULL;
    *out_len = 0;
    if (length == 0) {
        return REG_OK;
    }
    for (index = 0; index < length; ++index) {
        if (text[index] == L'%') {
            has_percent = TRUE;
        } else if (text[index] == L'<') {
            has_angle = TRUE;
        }
    }
    if (!has_percent && !has_angle) {
        return REG_OK;
    }
    if (!wrc_buf_init(&first, length + 16)) {
        return REG_ERR_MEMORY;
    }
    if (!wrc_buf_init(&second, length + 16)) {
        wrc_buf_free(&first);
        return REG_ERR_MEMORY;
    }
    status = wrc_expand_percent(options, use_env, text, length, &first);
    if (status == REG_OK) {
        status = wrc_expand_markers(options, use_env, first.data, first.length,
                                    &second);
    }
    if (status != REG_OK) {
        wrc_buf_free(&first);
        wrc_buf_free(&second);
        return status;
    }
    if (second.length == length &&
        memcmp(second.data, text, length * sizeof(wchar_t)) == 0) {
        wrc_buf_free(&first);
        wrc_buf_free(&second);
        return REG_OK;              /* nothing changed: caller keeps its text */
    }
    *out_len = second.length;
    *out = wrc_buf_take(&second, NULL);
    wrc_buf_free(&first);
    wrc_buf_free(&second);
    return *out != NULL ? REG_OK : REG_ERR_MEMORY;
}

/* ------------------------------------------------------------------ */
/*  Line helpers (section 7.3)                                         */
/* ------------------------------------------------------------------ */

/* True when the final character of `text` sits inside a quoted string. */
static BOOL wrc_ends_inside_string(const wchar_t *text, size_t length)
{
    BOOL in_string = FALSE;
    size_t index = 0;

    while (index < length) {
        wchar_t character = text[index];

        if (in_string) {
            if (character == L'\\') {
                index += 2;
                continue;
            }
            if (character == L'"') {
                in_string = FALSE;
            }
        } else if (character == L'"') {
            in_string = TRUE;
        }
        index += 1;
    }
    return in_string;
}

/*
 * Index of the first '=' outside a quoted string, or `length` when there is
 * none.  A backslash inside a string escapes the next character.
 */
static size_t wrc_find_assignment(const wchar_t *text, size_t length)
{
    BOOL in_string = FALSE;
    size_t index = 0;

    while (index < length) {
        wchar_t character = text[index];

        if (in_string) {
            if (character == L'\\') {
                index += 2;
                continue;
            }
            if (character == L'"') {
                in_string = FALSE;
            }
        } else if (character == L'"') {
            in_string = TRUE;
        } else if (character == L'=') {
            return index;
        }
        index += 1;
    }
    return length;
}

static BOOL wrc_starts_with_nocase(const wchar_t *text, size_t length,
                                   const wchar_t *token)
{
    size_t token_len = wcslen(token);
    size_t index;

    if (length < token_len) {
        return FALSE;
    }
    for (index = 0; index < token_len; ++index) {
        if (wrc_lower(text[index]) != wrc_lower(token[index])) {
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL wrc_is_header(const wchar_t *text, size_t length)
{
    if (wrc_starts_with_nocase(text, length, L"windows registry editor")) {
        return TRUE;
    }
    return wrc_equals_nocase(text, length, L"REGEDIT4");
}

/* Returns FALSE at end of input.  `line_len` excludes the terminator. */
static BOOL wrc_next_line(const wchar_t *text, size_t length, size_t *position,
                          size_t *line_start, size_t *line_len)
{
    size_t start;

    if (position == NULL || line_start == NULL || line_len == NULL) {
        return FALSE;
    }
    if (*position >= length) {
        return FALSE;
    }
    start = *position;
    while (*position < length && text[*position] != L'\r' &&
           text[*position] != L'\n') {
        *position += 1;
    }
    *line_start = start;
    *line_len = *position - start;
    if (*position < length) {
        if (text[*position] == L'\r' && *position + 1 < length &&
            text[*position + 1] == L'\n') {
            *position += 2;
        } else {
            *position += 1;
        }
    }
    return TRUE;
}

/* Trims spaces and tabs from both ends of a slice. */
static void wrc_trim(const wchar_t *text, size_t *start, size_t *end)
{
    while (*start < *end && wrc_is_space(text[*start])) {
        *start += 1;
    }
    while (*end > *start && wrc_is_space(text[*end - 1])) {
        *end -= 1;
    }
}

/* ------------------------------------------------------------------ */
/*  Sections (section 7.4)                                             */
/* ------------------------------------------------------------------ */

RegStatus reg_parse_section(WrcParser *parser, const wchar_t *text,
                            size_t length, unsigned int line)
{
    size_t inner_start = 1;
    size_t inner_end = length;
    size_t token_start;
    size_t token_end;
    size_t path_start;
    size_t path_end;
    BOOL deleting = FALSE;
    RegRoot root;
    RegOperation *op;

    if (parser == NULL || parser->plan == NULL || text == NULL || length == 0) {
        return REG_ERR_ARGUMENT;
    }
    if (text[length - 1] != L']') {
        wrc_error(parser, REG_ERR_PARSE, line, L"unterminated section header");
        parser->has_section = FALSE;
        return REG_OK;
    }
    inner_end = length - 1;
    wrc_trim(text, &inner_start, &inner_end);
    if (inner_start < inner_end && text[inner_start] == L'-') {
        deleting = TRUE;
        inner_start += 1;
        wrc_trim(text, &inner_start, &inner_end);
    }

    token_start = inner_start;
    token_end = inner_start;
    while (token_end < inner_end && text[token_end] != L'\\') {
        token_end += 1;
    }
    if (token_end == token_start ||
        !wrc_root_from_token(text + token_start, token_end - token_start,
                             &root)) {
        wrc_error(parser, REG_ERR_ROOT, line,
                  L"unknown registry root '%.*s' (supported: "
                  L"HKEY_CLASSES_ROOT, HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE, "
                  L"HKEY_USERS, HKEY_CURRENT_CONFIG and their short forms)",
                  (int)(token_end - token_start), text + token_start);
        parser->has_section = FALSE;
        return REG_OK;
    }

    path_start = token_end < inner_end ? token_end + 1 : inner_end;
    path_end = inner_end;
    wrc_trim(text, &path_start, &path_end);
    while (path_start < path_end && text[path_start] == L'\\') {
        path_start += 1;
    }
    while (path_end > path_start && text[path_end - 1] == L'\\') {
        path_end -= 1;
    }
    wrc_trim(text, &path_start, &path_end);
    if (path_start == path_end) {
        wrc_error(parser, REG_ERR_PARSE, line,
                  L"empty key path (a section must name a subkey)");
        parser->has_section = FALSE;
        return REG_OK;
    }

    parser->seen_section = TRUE;
    op = wrc_plan_add(parser->plan,
                      deleting ? REG_OP_DELETE_KEY : REG_OP_CREATE_KEY, root,
                      line, NULL);
    if (op == NULL) {
        return REG_ERR_MEMORY;
    }
    if (!wrc_alloc_string(text + path_start, path_end - path_start, &op->path)) {
        wrc_error(parser, REG_ERR_MEMORY, line,
                  L"out of memory while adding a section");
        return REG_ERR_MEMORY;
    }
    if (deleting) {
        parser->has_section = FALSE;
        return REG_OK;
    }

    {
        wchar_t *copy = NULL;
        if (!wrc_alloc_string(text + path_start, path_end - path_start, &copy)) {
            wrc_error(parser, REG_ERR_MEMORY, line,
                      L"out of memory while adding a section");
            return REG_ERR_MEMORY;
        }
        free(parser->section_path);
        parser->section_path = copy;
        parser->section_path_len = path_end - path_start;
        parser->section_root = root;
        parser->has_section = TRUE;
    }
    return REG_OK;
}

/* ------------------------------------------------------------------ */
/*  Value lines (section 7.5) - keyword matchers                       */
/* ------------------------------------------------------------------ */

/* Matches `<keyword>` followed by optional spaces, ':' and optional spaces. */
static BOOL wrc_match_keyword(const wchar_t *text, size_t length,
                              const wchar_t *keyword, size_t *after)
{
    size_t keyword_len = wcslen(keyword);
    size_t index;

    if (length < keyword_len) {
        return FALSE;
    }
    for (index = 0; index < keyword_len; ++index) {
        if (wrc_lower(text[index]) != keyword[index]) {
            return FALSE;
        }
    }
    index = keyword_len;
    while (index < length && wrc_is_space(text[index])) {
        index += 1;
    }
    if (index >= length || text[index] != L':') {
        return FALSE;
    }
    index += 1;
    while (index < length && wrc_is_space(text[index])) {
        index += 1;
    }
    *after = index;
    return TRUE;
}

/*
 * Matches ^hex\s*\(\s*([0-9A-Fa-f]+)\s*\)\s*: and reports the subtype token
 * plus the offset of the payload (section 7.6).
 */
static BOOL wrc_match_hex_typed(const wchar_t *text, size_t length,
                                size_t *subtype_start, size_t *subtype_len,
                                size_t *after)
{
    size_t index;

    if (!wrc_starts_with_nocase(text, length, L"hex")) {
        return FALSE;
    }
    index = 3;
    while (index < length && wrc_is_space(text[index])) {
        index += 1;
    }
    if (index >= length || text[index] != L'(') {
        return FALSE;
    }
    index += 1;
    while (index < length && wrc_is_space(text[index])) {
        index += 1;
    }
    *subtype_start = index;
    while (index < length && wrc_hex_digit(text[index]) >= 0) {
        index += 1;
    }
    if (index == *subtype_start) {
        return FALSE;
    }
    *subtype_len = index - *subtype_start;
    while (index < length && wrc_is_space(text[index])) {
        index += 1;
    }
    if (index >= length || text[index] != L')') {
        return FALSE;
    }
    index += 1;
    while (index < length && wrc_is_space(text[index])) {
        index += 1;
    }
    if (index >= length || text[index] != L':') {
        return FALSE;
    }
    *after = index + 1;
    return TRUE;
}

/* True when the data part of a value line starts a hex keyword. */
static BOOL wrc_is_hex_payload_line(const wchar_t *text, size_t length)
{
    size_t equals = wrc_find_assignment(text, length);
    size_t start;
    size_t end;
    size_t subtype_start;
    size_t subtype_len;
    size_t after;

    if (equals >= length) {
        return FALSE;
    }
    start = equals + 1;
    end = length;
    wrc_trim(text, &start, &end);
    if (start == end) {
        return FALSE;
    }
    if (wrc_match_hex_typed(text + start, end - start, &subtype_start,
                            &subtype_len, &after)) {
        return TRUE;
    }
    return wrc_match_keyword(text + start, end - start, L"hex", &after);
}

/* ------------------------------------------------------------------ */
/*  Value types and payload validation (section 7.5)                   */
/* ------------------------------------------------------------------ */

const wchar_t *wrc_type_name(DWORD type)
{
    switch (type) {
    case REG_NONE:
        return L"REG_NONE";
    case REG_SZ:
        return L"REG_SZ";
    case REG_EXPAND_SZ:
        return L"REG_EXPAND_SZ";
    case REG_BINARY:
        return L"REG_BINARY";
    case REG_DWORD:
        return L"REG_DWORD";
    case REG_MULTI_SZ:
        return L"REG_MULTI_SZ";
    case REG_QWORD:
        return L"REG_QWORD";
    }
    return L"REG_UNKNOWN";
}

static BOOL wrc_type_is_text(DWORD type)
{
    return type == REG_SZ || type == REG_EXPAND_SZ || type == REG_MULTI_SZ;
}

/* Parses the `N` of `hex(N)`; records a diagnostic and returns FALSE. */
static BOOL wrc_parse_subtype(WrcParser *parser, const wchar_t *token,
                              size_t length, unsigned int line, DWORD *type)
{
    size_t start = 0;
    size_t end = length;
    size_t index;
    size_t significant;
    unsigned long value = 0;

    wrc_trim(token, &start, &end);
    if (end - start == 1 && wrc_lower(token[start]) == L'b') {
        *type = REG_QWORD;
        return TRUE;
    }
    if (start == end) {
        wrc_error(parser, REG_ERR_VALUE_TYPE, line,
                  L"empty value type in hex()");
        return FALSE;
    }
    for (index = start; index < end; ++index) {
        if (wrc_hex_digit(token[index]) < 0) {
            wrc_error(parser, REG_ERR_VALUE_TYPE, line,
                      L"invalid value type hex(%.*s)", (int)(end - start),
                      token + start);
            return FALSE;
        }
    }
    significant = start;
    while (significant + 1 < end && token[significant] == L'0') {
        significant += 1;
    }
    if (end - significant > 8) {
        wrc_error(parser, REG_ERR_VALUE_TYPE, line,
                  L"unsupported value type hex(%.*s)", (int)(end - start),
                  token + start);
        return FALSE;
    }
    for (index = significant; index < end; ++index) {
        value = (value << 4) | (unsigned long)wrc_hex_digit(token[index]);
    }
    switch (value) {
    case 0:
        *type = REG_NONE;
        return TRUE;
    case 1:
        *type = REG_SZ;
        return TRUE;
    case 2:
        *type = REG_EXPAND_SZ;
        return TRUE;
    case 3:
        *type = REG_BINARY;
        return TRUE;
    case 4:
        *type = REG_DWORD;
        return TRUE;
    case 7:
        *type = REG_MULTI_SZ;
        return TRUE;
    case 11:
        *type = REG_QWORD;
        return TRUE;
    default:
        wrc_error(parser, REG_ERR_VALUE_TYPE, line,
                  L"unsupported value type hex(%x)", (unsigned int)value);
        return FALSE;
    }
}

/*
 * Splits decoded REG_MULTI_SZ text into items (section 7.5): exactly one
 * terminating NUL-NUL (or a single NUL) is removed, empty strings inside the
 * list are preserved.
 */
static BOOL wrc_split_multi_sz(WrcParser *parser, const wchar_t *text,
                               size_t length, unsigned int line,
                               RegValue *value)
{
    size_t effective = length;
    size_t count = 0;
    size_t index;
    size_t item = 0;
    size_t item_start = 0;

    if (effective >= 2 && text[effective - 2] == L'\0' &&
        text[effective - 1] == L'\0') {
        effective -= 2;
    } else if (effective >= 1 && text[effective - 1] == L'\0') {
        effective -= 1;
    }
    if (effective > 0) {
        count = 1;
        for (index = 0; index < effective; ++index) {
            if (text[index] == L'\0') {
                count += 1;
            }
        }
    }
    if (count == 0) {
        return TRUE;                /* empty list */
    }
    value->items = (wchar_t **)calloc(count, sizeof(wchar_t *));
    value->item_lens = (size_t *)calloc(count, sizeof(size_t));
    if (value->items == NULL || value->item_lens == NULL) {
        free(value->items);
        free(value->item_lens);
        value->items = NULL;
        value->item_lens = NULL;
        wrc_error(parser, REG_ERR_MEMORY, line,
                  L"out of memory while splitting REG_MULTI_SZ");
        return FALSE;
    }
    for (index = 0; index <= effective; ++index) {
        if (index == effective || text[index] == L'\0') {
            if (!wrc_alloc_string(text + item_start, index - item_start,
                                  &value->items[item])) {
                value->item_count = item;
                wrc_error(parser, REG_ERR_MEMORY, line,
                          L"out of memory while splitting REG_MULTI_SZ");
                return FALSE;
            }
            value->item_lens[item] = index - item_start;
            item += 1;
            item_start = index + 1;
        }
    }
    value->item_count = count;
    return TRUE;
}

/*
 * Fills `value` from a raw hex payload.  The payload buffer stays owned by the
 * caller; `value` receives its own copies.
 */
static BOOL wrc_build_value(WrcParser *parser, DWORD type,
                            const unsigned char *payload, size_t size,
                            unsigned int line, RegValue *value)
{
    memset(value, 0, sizeof(*value));
    value->type = type;

    if (type == REG_DWORD || type == REG_QWORD) {
        size_t needed = type == REG_DWORD ? 4 : 8;
        size_t index;

        if (size != needed) {
            wrc_error(parser, REG_ERR_VALUE_DATA, line,
                      L"%s payload must be exactly %llu bytes, got %llu",
                      wrc_type_name(type), (unsigned long long)needed,
                      (unsigned long long)size);
            return FALSE;
        }
        if (type == REG_DWORD) {
            DWORD number = 0;
            for (index = 0; index < 4; ++index) {
                number |= (DWORD)payload[index] << (8 * index);
            }
            value->dword_value = number;
        } else {
            unsigned long long number = 0;
            for (index = 0; index < 8; ++index) {
                number |= (unsigned long long)payload[index] << (8 * index);
            }
            value->qword_value = number;
        }
        return TRUE;
    }

    if (wrc_type_is_text(type)) {
        wchar_t *text = NULL;
        size_t length = 0;
        size_t bad = 0;

        if (size % 2 != 0) {
            wrc_error(parser, REG_ERR_VALUE_DATA, line,
                      L"%s payload must contain whole UTF-16LE code units "
                      L"(even byte count), got %llu bytes",
                      wrc_type_name(type), (unsigned long long)size);
            return FALSE;
        }
        if (!wrc_utf16le_decode(payload, size, &text, &length, &bad)) {
            wrc_error(parser, REG_ERR_VALUE_DATA, line,
                      L"%s payload is not valid UTF-16LE (bad code unit %llu)",
                      wrc_type_name(type), (unsigned long long)bad);
            return FALSE;
        }
        if (type != REG_MULTI_SZ) {
            while (length > 0 && text[length - 1] == L'\0') {
                length -= 1;
            }
            text[length] = L'\0';
            value->text = text;
            value->text_len = length;
            return TRUE;
        }
        if (!wrc_split_multi_sz(parser, text, length, line, value)) {
            free(text);
            return FALSE;
        }
        free(text);
        return TRUE;
    }

    if (size > 0) {
        value->bytes = (unsigned char *)malloc(size);
        if (value->bytes == NULL) {
            wrc_error(parser, REG_ERR_MEMORY, line,
                      L"out of memory while copying value data");
            return FALSE;
        }
        memcpy(value->bytes, payload, size);
    }
    value->bytes_size = size;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/*  Value lines (section 7.5) - parser                                 */
/* ------------------------------------------------------------------ */

/* Adds a SET_VALUE operation and takes ownership of `name` and `value`. */
static RegStatus wrc_store_value(WrcParser *parser, RegRoot root,
                                 unsigned int line, wchar_t *name,
                                 size_t name_len, RegValue *value)
{
    RegOperation *op;
    wchar_t *path_copy = NULL;

    op = wrc_plan_add(parser->plan, REG_OP_SET_VALUE, root, line, NULL);
    if (op == NULL) {
        free(name);
        wrc_value_clear(value);
        return REG_ERR_MEMORY;
    }
    if (!wrc_alloc_string(parser->section_path, parser->section_path_len,
                          &path_copy)) {
        wrc_error(parser, REG_ERR_MEMORY, line,
                  L"out of memory while adding a value");
        free(name);
        wrc_value_clear(value);
        return REG_ERR_MEMORY;
    }
    op->path = path_copy;
    op->name = name;
    op->name_len = name_len;
    op->value = *value;
    memset(value, 0, sizeof(*value));
    return REG_OK;
}

/* Lenient mode: unquoted data becomes REG_SZ with doubled backslashes folded. */
static BOOL wrc_plain_text_value(const wchar_t *text, size_t start, size_t end,
                                 RegValue *value)
{
    WrcBuf buffer;
    size_t index = start;

    if (!wrc_buf_init(&buffer, end - start + 1)) {
        return FALSE;
    }
    while (index < end) {
        if (text[index] == L'\\' && index + 1 < end &&
            text[index + 1] == L'\\') {
            if (!wrc_buf_append_char(&buffer, L'\\')) {
                wrc_buf_free(&buffer);
                return FALSE;
            }
            index += 2;
            continue;
        }
        if (!wrc_buf_append_char(&buffer, text[index])) {
            wrc_buf_free(&buffer);
            return FALSE;
        }
        index += 1;
    }
    memset(value, 0, sizeof(*value));
    value->type = REG_SZ;
    value->text_len = buffer.length;
    value->text = wrc_buf_take(&buffer, NULL);
    wrc_buf_free(&buffer);
    return value->text != NULL;
}

RegStatus reg_parse_value(WrcParser *parser, const wchar_t *text,
                          size_t length, unsigned int line)
{
    size_t equals;
    size_t name_start;
    size_t name_end;
    size_t value_start;
    size_t value_end;
    size_t after = 0;
    size_t subtype_start = 0;
    size_t subtype_len = 0;
    wchar_t *name = NULL;
    size_t name_len = 0;
    RegRoot root;
    RegValue value;
    unsigned char *payload = NULL;
    size_t payload_size = 0;
    DWORD type = 0;
    BOOL built = FALSE;
    RegStatus status;
    RegOperation *op;

    memset(&value, 0, sizeof(value));
    if (parser == NULL || parser->plan == NULL || text == NULL) {
        return REG_ERR_ARGUMENT;
    }
    if (!parser->has_section || parser->section_path == NULL) {
        wrc_error(parser, REG_ERR_PARSE, line, L"value outside of a section");
        return REG_OK;
    }
    root = parser->section_root;

    equals = wrc_find_assignment(text, length);
    if (equals >= length) {
        wrc_error(parser, REG_ERR_PARSE, line,
                  L"expected a value assignment, e.g. \"name\"=\"data\"");
        return REG_OK;
    }
    name_start = 0;
    name_end = equals;
    wrc_trim(text, &name_start, &name_end);
    value_start = equals + 1;
    value_end = length;
    wrc_trim(text, &value_start, &value_end);

    if (name_end - name_start == 1 && text[name_start] == L'@') {
        name = NULL;                /* the default value */
    } else if (name_end - name_start >= 2 && text[name_start] == L'"' &&
               text[name_end - 1] == L'"') {
        size_t index;

        status = reg_unescape(parser, text + name_start + 1,
                              name_end - name_start - 2, L"value name", line,
                              &name, &name_len);
        if (status == REG_ERR_MEMORY) {
            return status;
        }
        if (status != REG_OK) {
            return REG_OK;          /* diagnostic recorded */
        }
        for (index = 0; index < name_len; ++index) {
            if (name[index] == L'\\') {
                wrc_error(parser, REG_ERR_PARSE, line,
                          L"value name must not contain a backslash");
                free(name);
                return REG_OK;
            }
        }
    } else {
        wrc_error(parser, REG_ERR_PARSE, line,
                  L"value name must be quoted (\"name\"=) or @=");
        return REG_OK;
    }

    if (value_start == value_end) {
        wrc_error(parser, REG_ERR_PARSE, line, L"missing value data");
        free(name);
        return REG_OK;
    }

    if (value_end - value_start == 1 && text[value_start] == L'-') {
        op = wrc_plan_add(parser->plan, REG_OP_DELETE_VALUE, root, line, NULL);
        if (op == NULL) {
            free(name);
            return REG_ERR_MEMORY;
        }
        if (!wrc_alloc_string(parser->section_path, parser->section_path_len,
                              &op->path)) {
            wrc_error(parser, REG_ERR_MEMORY, line,
                      L"out of memory while adding a value");
            free(name);
            return REG_ERR_MEMORY;
        }
        op->name = name;
        op->name_len = name_len;
        return REG_OK;
    }

    if (text[value_start] == L'"') {
        wchar_t *data = NULL;
        size_t data_len = 0;

        if (value_end - value_start < 2 || text[value_end - 1] != L'"') {
            wrc_error(parser, REG_ERR_PARSE, line,
                      L"unterminated quoted string");
            free(name);
            return REG_OK;
        }
        status = reg_unescape(parser, text + value_start + 1,
                              value_end - value_start - 2, L"value data", line,
                              &data, &data_len);
        if (status == REG_ERR_MEMORY) {
            free(name);
            return status;
        }
        if (status != REG_OK) {
            free(name);
            return REG_OK;
        }
        value.type = REG_SZ;
        value.text = data;
        value.text_len = data_len;
        built = TRUE;
    } else if (wrc_match_keyword(text + value_start, value_end - value_start,
                                 L"dword", &after)) {
        size_t token_start = value_start + after;
        size_t token_end = value_end;
        size_t index;
        BOOL digits = TRUE;

        wrc_trim(text, &token_start, &token_end);
        if (token_start == token_end) {
            wrc_error(parser, REG_ERR_PARSE, line, L"dword value is empty");
        } else {
            for (index = token_start; index < token_end; ++index) {
                if (wrc_hex_digit(text[index]) < 0) {
                    digits = FALSE;
                    break;
                }
            }
            if (!digits) {
                wrc_error(parser, REG_ERR_VALUE_DATA, line,
                          L"dword value '%.*s' is not hexadecimal",
                          (int)(token_end - token_start), text + token_start);
            } else if (token_end - token_start > 8) {
                wrc_error(parser, REG_ERR_VALUE_DATA, line,
                          L"dword value %.*s exceeds 0xFFFFFFFF",
                          (int)(token_end - token_start), text + token_start);
            } else {
                DWORD number = 0;
                for (index = token_start; index < token_end; ++index) {
                    number = (number << 4) |
                             (DWORD)wrc_hex_digit(text[index]);
                }
                value.type = REG_DWORD;
                value.dword_value = number;
                built = TRUE;
            }
        }
    } else if (wrc_match_hex_typed(text + value_start, value_end - value_start,
                                   &subtype_start, &subtype_len, &after)) {
        const wchar_t *payload_text = text + value_start;
        size_t payload_len = value_end - value_start;

        if (!wrc_parse_subtype(parser, payload_text + subtype_start,
                               subtype_len, line, &type)) {
            /* diagnostic recorded; fall through to the cleanup */
        } else {
            status = reg_parse_hex(parser, payload_text + after,
                                   payload_len - after, line, &payload,
                                   &payload_size);
            if (status == REG_ERR_MEMORY) {
                free(name);
                return status;
            }
            if (status == REG_OK && wrc_build_value(parser, type, payload,
                                                    payload_size, line,
                                                    &value)) {
                built = TRUE;
            }
            free(payload);
            payload = NULL;
        }
    } else if (value_end - value_start >= 4 &&
               wrc_starts_with_nocase(text + value_start,
                                      value_end - value_start, L"hex(")) {
        wrc_error(parser, REG_ERR_PARSE, line,
                  L"malformed value type, expected hex(N):");
    } else if (wrc_match_keyword(text + value_start, value_end - value_start,
                                 L"hex", &after)) {
        const wchar_t *payload_text = text + value_start;
        size_t payload_len = value_end - value_start;

        status = reg_parse_hex(parser, payload_text + after,
                               payload_len - after, line, &payload,
                               &payload_size);
        if (status == REG_ERR_MEMORY) {
            free(name);
            return status;
        }
        if (status == REG_OK &&
            wrc_build_value(parser, REG_BINARY, payload, payload_size, line,
                            &value)) {
            built = TRUE;
        }
        free(payload);
        payload = NULL;
    } else if (parser->lenient) {
        wrc_warning(parser, line,
                    L"value data must be quoted or use dword:/hex: (wrap the "
                    L"data in double quotes); treated as REG_SZ");
        if (wrc_plain_text_value(text, value_start, value_end, &value)) {
            built = TRUE;
        } else {
            wrc_error(parser, REG_ERR_MEMORY, line,
                      L"out of memory while copying value data");
            free(name);
            return REG_ERR_MEMORY;
        }
    } else {
        wrc_error(parser, REG_ERR_PARSE, line,
                  L"value data must be quoted or use dword:/hex: (wrap the "
                  L"data in double quotes)");
    }

    if (built) {
        return wrc_store_value(parser, root, line, name, name_len, &value);
    }
    free(name);
    return REG_OK;
}

/* ------------------------------------------------------------------ */
/*  Document driver (section 7.3)                                      */
/* ------------------------------------------------------------------ */

/*
 * Joins continuation lines into `out` (section 7.3.5 - 7.3.8).  `position`
 * points at the next physical line after `first`; it is advanced for every
 * line that is consumed.
 */
static RegStatus wrc_assemble(WrcParser *parser, const wchar_t *text,
                              size_t length, size_t *position,
                              unsigned int line, const wchar_t *first,
                              size_t first_len, WrcBuf *out)
{
    if (!wrc_buf_append(out, first, first_len)) {
        return REG_ERR_MEMORY;
    }
    for (;;) {
        size_t line_start;
        size_t line_len;
        size_t start;
        size_t end;

        if (out->length == 0 || out->data[out->length - 1] != L'\\') {
            break;
        }
        if (wrc_ends_inside_string(out->data, out->length)) {
            break;                  /* an escaped quote, not a continuation */
        }
        if (!wrc_is_hex_payload_line(out->data, out->length)) {
            if (parser->lenient) {
                wrc_warning(parser, line,
                            L"unexpected line continuation (only hex data may "
                            L"be continued)");
            } else {
                wrc_error(parser, REG_ERR_PARSE, line,
                          L"unexpected line continuation (only hex data may "
                          L"be continued)");
            }
            out->length -= 1;
            while (out->length > 0 &&
                   wrc_is_space(out->data[out->length - 1])) {
                out->length -= 1;
            }
            out->data[out->length] = L'\0';
            break;
        }
        if (!wrc_next_line(text, length, position, &line_start, &line_len)) {
            wrc_error(parser, REG_ERR_PARSE, line,
                      L"unexpected end of file after a line continuation");
            out->length -= 1;
            out->data[out->length] = L'\0';
            break;
        }
        start = line_start;
        end = line_start + line_len;
        wrc_trim(text, &start, &end);
        if (start == end) {
            wrc_error(parser, REG_ERR_PARSE, line,
                      L"unexpected end of file after a line continuation");
            out->length -= 1;
            out->data[out->length] = L'\0';
            break;
        }
        out->length -= 1;           /* drop the backslash */
        out->data[out->length] = L'\0';
        if (!wrc_buf_append(out, text + start, end - start)) {
            return REG_ERR_MEMORY;
        }
    }
    return REG_OK;
}

RegStatus reg_parse_document(RegPlan *plan, const wchar_t *text, size_t length,
                             const RegOptions *options)
{
    WrcParser parser;
    size_t position = 0;
    size_t line_start = 0;
    size_t line_len = 0;
    unsigned int line_number = 0;
    RegStatus status = REG_OK;

    if (plan == NULL || (text == NULL && length > 0)) {
        return REG_ERR_ARGUMENT;
    }
    memset(&parser, 0, sizeof(parser));
    parser.plan = plan;
    parser.options = options;
    parser.lenient = options != NULL && options->lenient;

    while (wrc_next_line(text, length, &position, &line_start, &line_len)) {
        size_t start = line_start;
        size_t end = line_start + line_len;

        line_number += 1;
        wrc_trim(text, &start, &end);
        if (start == end) {
            continue;               /* empty line */
        }
        if (text[start] == L';') {
            continue;               /* comment, never continued */
        }
        if (wrc_is_header(text + start, end - start)) {
            if (parser.seen_section) {
                wrc_warning(&parser, line_number,
                            L"registry header after the first section is "
                            L"ignored");
            }
            continue;
        }
        if (text[start] == L'[') {
            status = reg_parse_section(&parser, text + start, end - start,
                                       line_number);
            if (status == REG_ERR_MEMORY) {
                break;
            }
            continue;
        }

        {
            WrcBuf assembled;

            if (!wrc_buf_init(&assembled, end - start + 1)) {
                status = REG_ERR_MEMORY;
                break;
            }
            status = wrc_assemble(&parser, text, length, &position, line_number,
                                  text + start, end - start, &assembled);
            if (status == REG_OK) {
                if (!parser.has_section) {
                    wrc_error(&parser, REG_ERR_PARSE, line_number,
                              L"value outside of a section");
                } else {
                    status = reg_parse_value(&parser, assembled.data,
                                             assembled.length, line_number);
                }
            }
            wrc_buf_free(&assembled);
            if (status == REG_ERR_MEMORY) {
                break;
            }
        }
    }
    free(parser.section_path);
    parser.section_path = NULL;
    if (status != REG_OK) {
        return status;              /* the caller frees the partial plan */
    }
    wrc_plan_finish(plan, NULL);
    return REG_OK;
}

/* ------------------------------------------------------------------ */
/*  File helper and the public planning entry point                    */
/* ------------------------------------------------------------------ */

BOOL wrc_read_file(const wchar_t *path, unsigned char **data, size_t *size,
                   RegResult *result)
{
    HANDLE file;
    LARGE_INTEGER length;
    unsigned char *buffer = NULL;
    size_t total;
    size_t filled = 0;
    DWORD error;
    wchar_t message[512];

    if (path == NULL || data == NULL || size == NULL) {
        (void)wrc_fail(result, REG_ERR_ARGUMENT, 0,
                       L"wrc_read_file: invalid argument");
        return FALSE;
    }
    *data = NULL;
    *size = 0;
    file = CreateFileW(path, GENERIC_READ,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        (void)StringCchPrintfW(message, ARRAYSIZE(message),
                               L"cannot open '%s' (Windows error %lu)", path,
                               (unsigned long)error);
        (void)wrc_fail(result,
                       error == ERROR_ACCESS_DENIED ? REG_ERR_ACCESS
                                                    : REG_ERR_IO,
                       0, message);
        if (result != NULL) {
            result->win32_error = error;
        }
        return FALSE;
    }
    if (!GetFileSizeEx(file, &length) || length.QuadPart < 0) {
        error = GetLastError();
        CloseHandle(file);
        (void)StringCchPrintfW(message, ARRAYSIZE(message),
                               L"cannot determine the size of '%s' (Windows "
                               L"error %lu)",
                               path, (unsigned long)error);
        (void)wrc_fail(result, REG_ERR_IO, 0, message);
        if (result != NULL) {
            result->win32_error = error;
        }
        return FALSE;
    }
    if (length.QuadPart > (LONGLONG)0x40000000) {
        CloseHandle(file);
        (void)wrc_fail(result, REG_ERR_IO, 0,
                       L"the input file is larger than 1 GiB");
        return FALSE;
    }
    total = (size_t)length.QuadPart;
    if (total > 0) {
        buffer = (unsigned char *)malloc(total);
        if (buffer == NULL) {
            CloseHandle(file);
            (void)wrc_fail(result, REG_ERR_MEMORY, 0,
                           L"out of memory while reading the input file");
            return FALSE;
        }
        while (filled < total) {
            DWORD chunk = 0;
            DWORD want = (DWORD)(total - filled);
            if (!ReadFile(file, buffer + filled, want, &chunk, NULL)) {
                error = GetLastError();
                free(buffer);
                CloseHandle(file);
                (void)StringCchPrintfW(message, ARRAYSIZE(message),
                                       L"cannot read '%s' (Windows error %lu)",
                                       path, (unsigned long)error);
                (void)wrc_fail(result, REG_ERR_IO, 0, message);
                if (result != NULL) {
                    result->win32_error = error;
                }
                return FALSE;
            }
            if (chunk == 0) {
                break;
            }
            filled += chunk;
        }
        if (filled != total) {
            free(buffer);
            CloseHandle(file);
            (void)wrc_fail(result, REG_ERR_IO, 0,
                           L"the file changed while it was being read");
            return FALSE;
        }
    }
    CloseHandle(file);
    *data = buffer;
    *size = total;
    return TRUE;
}

RegStatus reg_plan_parse(const void *data, size_t size,
                         const RegOptions *options, RegPlan **plan,
                         RegResult *result)
{
    RegPlan *created = NULL;
    wchar_t *text = NULL;
    size_t text_len = 0;
    RegStatus status;

    if (plan == NULL) {
        return wrc_fail(result, REG_ERR_ARGUMENT, 0,
                        L"reg_plan_parse: plan must not be NULL");
    }
    *plan = NULL;
    if (data == NULL && size > 0) {
        return wrc_fail(result, REG_ERR_ARGUMENT, 0,
                        L"reg_plan_parse: data must not be NULL");
    }
    if (!wrc_options_validate(options, result)) {
        return REG_ERR_ARGUMENT;
    }
    status = wrc_plan_new(&created, result);
    if (status != REG_OK) {
        return status;
    }
    status = wrc_decode_ex(data, size, options, &text, &text_len, result);
    if (status == REG_OK) {
        status = reg_parse_document(created, text, text_len, options);
    }
    reg_text_free(text);
    if (status != REG_OK) {
        wrc_plan_free(created);
        return status;
    }
    wrc_plan_finish(created, result);
    if (created->error_count > 0) {
        status = created->first_error_status;
        wrc_plan_free(created);
        return status;
    }
    *plan = created;
    return REG_OK;
}

BOOL reg_plan_needs_admin(const RegPlan *plan)
{
    return plan != NULL && plan->needs_admin;
}

unsigned char reg_plan_mode(const RegPlan *plan)
{
    return plan == NULL ? 0 : plan->mode;
}

unsigned int reg_plan_operation_count(const RegPlan *plan)
{
    return plan == NULL ? 0 : (unsigned int)plan->op_count;
}

void reg_plan_free(RegPlan *plan)
{
    wrc_plan_free(plan);
}
