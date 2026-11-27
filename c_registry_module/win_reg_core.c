/*
 * win_reg_core.c - lifecycle helpers, status mapping and the applier.
 *
 * Implements PROJECT_CONTEXT.md section 7.10: values are expanded according to
 * their type, the minimum access right is requested for every action, every
 * handle is closed on every path, a failing operation is recorded and the run
 * continues, and a missing key or value during deletion is a success.
 *
 * Nothing here writes to a console: diagnostics go to RegResult and to the
 * optional RegLogFn callback.
 */

#include "win_reg_core.h"
#include "win_reg_parse.h"

#include <stdlib.h>
#include <string.h>
#include <strsafe.h>

/* ------------------------------------------------------------------ */
/*  Lifecycle helpers                                                  */
/* ------------------------------------------------------------------ */

void reg_options_init(RegOptions *options)
{
    if (options == NULL) {
        return;
    }
    memset(options, 0, sizeof(*options));
    options->struct_size = sizeof(RegOptions);
    options->expand_env = TRUE;
}

void reg_result_init(RegResult *result)
{
    if (result == NULL) {
        return;
    }
    memset(result, 0, sizeof(*result));
    result->status = REG_OK;
}

const wchar_t *reg_status_name(RegStatus status)
{
    switch (status) {
    case REG_OK:
        return L"REG_OK";
    case REG_ERR_ARGUMENT:
        return L"REG_ERR_ARGUMENT";
    case REG_ERR_MEMORY:
        return L"REG_ERR_MEMORY";
    case REG_ERR_IO:
        return L"REG_ERR_IO";
    case REG_ERR_ENCODING:
        return L"REG_ERR_ENCODING";
    case REG_ERR_PARSE:
        return L"REG_ERR_PARSE";
    case REG_ERR_ROOT:
        return L"REG_ERR_ROOT";
    case REG_ERR_VALUE_TYPE:
        return L"REG_ERR_VALUE_TYPE";
    case REG_ERR_VALUE_DATA:
        return L"REG_ERR_VALUE_DATA";
    case REG_ERR_ACCESS:
        return L"REG_ERR_ACCESS";
    case REG_ERR_WIN32:
        return L"REG_ERR_WIN32";
    case REG_ERR_OVERLAY:
        return L"REG_ERR_OVERLAY";
    case REG_ERR_ELEVATION:
        return L"REG_ERR_ELEVATION";
    }
    return L"REG_ERR_UNKNOWN";
}

static RegStatus wrc_core_fail(RegResult *result, RegStatus status,
                               unsigned int line, const wchar_t *message)
{
    if (result != NULL) {
        result->status = status;
        result->line_number = line;
        wrc_copy_message(result->message, ARRAYSIZE(result->message), message);
    }
    return status;
}

/* The caller must initialise RegOptions with reg_options_init(). */
BOOL wrc_options_validate(const RegOptions *options, RegResult *result)
{
    if (options == NULL) {
        return TRUE;
    }
    if (options->struct_size != sizeof(RegOptions)) {
        (void)wrc_core_fail(result, REG_ERR_ARGUMENT, 0,
                            L"RegOptions.struct_size does not match this "
                            L"build; call reg_options_init()");
        return FALSE;
    }
    if (options->wow64_view != 0 && options->wow64_view != KEY_WOW64_32KEY &&
        options->wow64_view != KEY_WOW64_64KEY) {
        (void)wrc_core_fail(result, REG_ERR_ARGUMENT, 0,
                            L"RegOptions.wow64_view must be 0, "
                            L"KEY_WOW64_32KEY or KEY_WOW64_64KEY");
        return FALSE;
    }
    return TRUE;
}

/* ------------------------------------------------------------------ */
/*  Win32 status mapping (section 9.5)                                 */
/* ------------------------------------------------------------------ */

static RegStatus wrc_status_from_win32(LSTATUS code)
{
    switch (code) {
    case ERROR_SUCCESS:
        return REG_OK;
    case ERROR_ACCESS_DENIED:
    case ERROR_PRIVILEGE_NOT_HELD:
    case ERROR_INVALID_SECURITY_DESCR:
        return REG_ERR_ACCESS;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return REG_ERR_MEMORY;
    }
    return REG_ERR_WIN32;
}

/* A missing key during deletion is not an error (section 7.10). */
static BOOL wrc_is_missing(LSTATUS code)
{
    return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
}

/* ------------------------------------------------------------------ */
/*  Applier state and helpers                                          */
/* ------------------------------------------------------------------ */

typedef struct WrcApplier {
    const RegOptions *options;
    RegResult *result;
    DWORD view;
    BOOL dry_run;
    BOOL failed;
    RegStatus failure_status;
    unsigned int failure_line;
    DWORD failure_win32;
    wchar_t failure_message[512];
} WrcApplier;

static void wrc_log(const RegOptions *options, RegLogLevel level,
                    const wchar_t *message)
{
    if (options != NULL && options->log_fn != NULL) {
        options->log_fn(level, message, options->log_user);
    }
}

/* Renders one operation as "create HKEY_CURRENT_USER\Path". */
static void wrc_describe(const RegOperation *op, wchar_t *buffer,
                         size_t capacity)
{
    const wchar_t *root = wrc_root_name(op->root);
    const wchar_t *name = op->name != NULL ? op->name : L"<default>";

    switch (op->kind) {
    case REG_OP_CREATE_KEY:
        (void)StringCchPrintfW(buffer, capacity, L"create %s\\%s", root,
                               op->path);
        return;
    case REG_OP_DELETE_KEY:
        (void)StringCchPrintfW(buffer, capacity, L"delete %s\\%s", root,
                               op->path);
        return;
    case REG_OP_DELETE_VALUE:
        (void)StringCchPrintfW(buffer, capacity,
                               L"delete value %s\\%s :: \"%s\"", root, op->path,
                               name);
        return;
    case REG_OP_SET_VALUE:
        (void)StringCchPrintfW(buffer, capacity, L"set %s\\%s :: \"%s\" (%s)",
                               root, op->path, name,
                               wrc_type_name(op->value.type));
        return;
    }
    (void)StringCchCopyW(buffer, capacity, L"<unknown operation>");
}

static void wrc_record_failure(WrcApplier *applier, const RegOperation *op,
                               LSTATUS code, const wchar_t *detail)
{
    wchar_t description[512];
    wchar_t message[512];
    RegStatus status;

    wrc_describe(op, description, ARRAYSIZE(description));
    status = code == ERROR_SUCCESS ? REG_ERR_WIN32
                                   : wrc_status_from_win32(code);
    if (code != ERROR_SUCCESS) {
        (void)StringCchPrintfW(message, ARRAYSIZE(message),
                               L"%s: %s (Windows error %lu)", description,
                               detail, (unsigned long)code);
    } else {
        (void)StringCchPrintfW(message, ARRAYSIZE(message), L"%s: %s",
                               description, detail);
    }
    wrc_log(applier->options, REG_LOG_ERROR, message);
    if (applier->result != NULL) {
        applier->result->diagnostics += 1;
    }
    if (!applier->failed) {
        applier->failed = TRUE;
        applier->failure_status = status;
        applier->failure_line = op->line;
        applier->failure_win32 = (DWORD)code;
        wrc_copy_message(applier->failure_message,
                         ARRAYSIZE(applier->failure_message), message);
    }
}

/*
 * Applies the expansion rules of section 7.9.  Returns FALSE only on an
 * allocation failure; *out stays NULL when the text is unchanged.
 */
static BOOL wrc_expand_text(const RegOptions *options, BOOL use_env,
                            const wchar_t *text, size_t length, wchar_t **out,
                            size_t *out_len)
{
    wchar_t *expanded = NULL;
    size_t expanded_len = 0;

    if (reg_expand_value(options, use_env, text, length, &expanded,
                         &expanded_len) != REG_OK) {
        return FALSE;
    }
    *out = expanded;
    *out_len = expanded != NULL ? expanded_len : length;
    return TRUE;
}

/*
 * Builds the byte image that RegSetValueExW stores for one SET_VALUE
 * operation, applying the expansion rules first (section 7.9).  The caller
 * frees the buffer with free().  Returns FALSE on allocation failure.
 */
static BOOL wrc_prepare_data(const RegOperation *op, const RegOptions *options,
                             unsigned char **out, DWORD *out_size)
{
    const RegValue *value = &op->value;
    BOOL expand_env = options == NULL ? TRUE : options->expand_env;
    unsigned char *data = NULL;
    size_t total;
    size_t index;

    *out = NULL;
    *out_size = 0;

    if (value->type == REG_DWORD) {
        data = (unsigned char *)malloc(4);
        if (data == NULL) {
            return FALSE;
        }
        for (index = 0; index < 4; ++index) {
            data[index] = (unsigned char)((value->dword_value >> (8 * index)) &
                                          0xFF);
        }
        *out = data;
        *out_size = 4;
        return TRUE;
    }
    if (value->type == REG_QWORD) {
        data = (unsigned char *)malloc(8);
        if (data == NULL) {
            return FALSE;
        }
        for (index = 0; index < 8; ++index) {
            data[index] = (unsigned char)((value->qword_value >> (8 * index)) &
                                          0xFF);
        }
        *out = data;
        *out_size = 8;
        return TRUE;
    }
    if (value->type == REG_SZ || value->type == REG_EXPAND_SZ) {
        wchar_t *expanded = NULL;
        size_t expanded_len = 0;
        const wchar_t *text = value->text != NULL ? value->text : L"";
        size_t text_len = value->text_len;
        BOOL use_env = value->type == REG_SZ ? expand_env : FALSE;

        if (!wrc_expand_text(options, use_env, text, text_len, &expanded,
                             &expanded_len)) {
            return FALSE;
        }
        if (expanded != NULL) {
            text = expanded;
            text_len = expanded_len;
        }
        total = (text_len + 1) * sizeof(wchar_t);
        data = (unsigned char *)calloc(total, 1);
        if (data == NULL) {
            free(expanded);
            return FALSE;
        }
        if (text_len > 0) {
            memcpy(data, text, text_len * sizeof(wchar_t));
        }
        free(expanded);
        *out = data;
        *out_size = (DWORD)total;
        return TRUE;
    }
    if (value->type == REG_MULTI_SZ) {
        wchar_t **items = NULL;
        size_t *lens = NULL;
        size_t count = value->item_count;
        size_t offset = 0;
        BOOL ok = TRUE;

        if (count > 0) {
            items = (wchar_t **)calloc(count, sizeof(wchar_t *));
            lens = (size_t *)calloc(count, sizeof(size_t));
            if (items == NULL || lens == NULL) {
                free(items);
                free(lens);
                return FALSE;
            }
        }
        total = 1;                  /* the final NUL of the double NUL */
        for (index = 0; index < count && ok; ++index) {
            if (!wrc_expand_text(options, expand_env, value->items[index],
                                 value->item_lens[index], &items[index],
                                 &lens[index])) {
                ok = FALSE;
                break;
            }
            total += lens[index] + 1;
        }
        if (ok) {
            data = (unsigned char *)calloc(total, sizeof(wchar_t));
            ok = data != NULL;
        }
        if (ok) {
            for (index = 0; index < count; ++index) {
                const wchar_t *text = items[index] != NULL
                                          ? items[index]
                                          : value->items[index];
                if (lens[index] > 0) {
                    memcpy(data + offset, text,
                           lens[index] * sizeof(wchar_t));
                }
                offset += (lens[index] + 1) * sizeof(wchar_t);
            }
            *out = data;
            *out_size = (DWORD)(total * sizeof(wchar_t));
        }
        for (index = 0; index < count; ++index) {
            free(items[index]);
        }
        free(items);
        free(lens);
        return ok;
    }

    /* REG_BINARY and REG_NONE: the payload is stored verbatim. */
    if (value->bytes_size > 0) {
        data = (unsigned char *)malloc(value->bytes_size);
        if (data == NULL) {
            return FALSE;
        }
        memcpy(data, value->bytes, value->bytes_size);
    }
    *out = data;
    *out_size = (DWORD)value->bytes_size;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/*  Individual operations (section 7.10)                               */
/* ------------------------------------------------------------------ */

static void wrc_create_key(WrcApplier *applier, const RegOperation *op)
{
    HKEY key = NULL;
    LSTATUS code = RegCreateKeyExW(wrc_root_handle(op->root), op->path, 0,
                                   NULL, 0, KEY_WRITE | applier->view, NULL,
                                   &key, NULL);

    if (code != ERROR_SUCCESS) {
        wrc_record_failure(applier, op, code, L"cannot create the key");
        return;
    }
    if (key != NULL) {
        RegCloseKey(key);
    }
    if (applier->result != NULL) {
        applier->result->keys_created += 1;
    }
}

static void wrc_set_value(WrcApplier *applier, const RegOperation *op)
{
    HKEY key = NULL;
    unsigned char *data = NULL;
    DWORD size = 0;
    LSTATUS code;

    if (!wrc_prepare_data(op, applier->options, &data, &size)) {
        wrc_record_failure(applier, op, ERROR_NOT_ENOUGH_MEMORY,
                           L"cannot build the value data");
        return;
    }
    code = RegCreateKeyExW(wrc_root_handle(op->root), op->path, 0, NULL, 0,
                           KEY_WRITE | applier->view, NULL, &key, NULL);
    if (code != ERROR_SUCCESS) {
        free(data);
        wrc_record_failure(applier, op, code, L"cannot open the key for writing");
        return;
    }
    code = RegSetValueExW(key, op->name, 0, op->value.type, data, size);
    if (key != NULL) {
        RegCloseKey(key);
    }
    free(data);
    if (code != ERROR_SUCCESS) {
        wrc_record_failure(applier, op, code, L"cannot set the value");
        return;
    }
    if (applier->result != NULL) {
        applier->result->values_written += 1;
    }
}

static void wrc_delete_value(WrcApplier *applier, const RegOperation *op)
{
    HKEY key = NULL;
    LSTATUS code = RegOpenKeyExW(wrc_root_handle(op->root), op->path, 0,
                                 KEY_SET_VALUE | applier->view, &key);

    if (wrc_is_missing(code)) {
        return;                     /* idempotent success */
    }
    if (code != ERROR_SUCCESS) {
        wrc_record_failure(applier, op, code, L"cannot open the key");
        return;
    }
    code = RegDeleteValueW(key, op->name);
    if (key != NULL) {
        RegCloseKey(key);
    }
    if (wrc_is_missing(code)) {
        return;                     /* the value was already absent */
    }
    if (code != ERROR_SUCCESS) {
        wrc_record_failure(applier, op, code, L"cannot delete the value");
        return;
    }
    if (applier->result != NULL) {
        applier->result->values_deleted += 1;
    }
}

/* Deletes every child of an already opened key (post-order recursion). */
static LSTATUS wrc_delete_children(HKEY key, DWORD view, unsigned int depth)
{
    wchar_t name[512];

    if (depth > 512) {
        return ERROR_INVALID_PARAMETER;
    }
    for (;;) {
        DWORD length = (DWORD)ARRAYSIZE(name);
        HKEY child = NULL;
        LSTATUS code = RegEnumKeyExW(key, 0, name, &length, NULL, NULL, NULL,
                                     NULL);

        if (code == ERROR_NO_MORE_ITEMS) {
            return ERROR_SUCCESS;
        }
        if (code != ERROR_SUCCESS) {
            return code;
        }
        code = RegOpenKeyExW(key, name, 0, KEY_READ | KEY_WRITE | view, &child);
        if (wrc_is_missing(code)) {
            continue;               /* vanished meanwhile */
        }
        if (code != ERROR_SUCCESS) {
            return code;
        }
        code = wrc_delete_children(child, view, depth + 1);
        if (child != NULL) {
            RegCloseKey(child);
        }
        if (code != ERROR_SUCCESS) {
            return code;
        }
        code = RegDeleteKeyW(key, name);
        if (wrc_is_missing(code)) {
            continue;
        }
        if (code != ERROR_SUCCESS) {
            return code;
        }
    }
}

static void wrc_delete_key(WrcApplier *applier, const RegOperation *op)
{
    HKEY key = NULL;
    LSTATUS code = RegOpenKeyExW(wrc_root_handle(op->root), op->path, 0,
                                 KEY_READ | KEY_WRITE | applier->view, &key);

    if (wrc_is_missing(code)) {
        return;                     /* idempotent success */
    }
    if (code != ERROR_SUCCESS) {
        wrc_record_failure(applier, op, code, L"cannot open the key");
        return;
    }
    code = wrc_delete_children(key, applier->view, 0);
    if (key != NULL) {
        RegCloseKey(key);
    }
    if (code == ERROR_SUCCESS) {
        code = RegDeleteKeyW(wrc_root_handle(op->root), op->path);
        if (wrc_is_missing(code)) {
            code = ERROR_SUCCESS;
        }
    }
    if (code != ERROR_SUCCESS) {
        wrc_record_failure(applier, op, code, L"cannot delete the key");
        return;
    }
    if (applier->result != NULL) {
        applier->result->keys_deleted += 1;
    }
}

/* ------------------------------------------------------------------ */
/*  Apply loop                                                         */
/* ------------------------------------------------------------------ */

static void wrc_apply_operation(WrcApplier *applier, const RegOperation *op)
{
    switch (op->kind) {
    case REG_OP_CREATE_KEY:
        wrc_create_key(applier, op);
        return;
    case REG_OP_SET_VALUE:
        wrc_set_value(applier, op);
        return;
    case REG_OP_DELETE_VALUE:
        wrc_delete_value(applier, op);
        return;
    case REG_OP_DELETE_KEY:
        wrc_delete_key(applier, op);
        return;
    }
}

/* Dry run: the counters show what would have run. */
static void wrc_count_dry_run(RegResult *result, const RegOperation *op)
{
    if (result == NULL) {
        return;
    }
    switch (op->kind) {
    case REG_OP_CREATE_KEY:
        result->keys_created += 1;
        return;
    case REG_OP_SET_VALUE:
        result->values_written += 1;
        return;
    case REG_OP_DELETE_VALUE:
        result->values_deleted += 1;
        return;
    case REG_OP_DELETE_KEY:
        result->keys_deleted += 1;
        return;
    }
}

RegStatus reg_plan_apply_part(const RegPlan *plan, RegPart part,
                              const RegOptions *options, RegResult *result)
{
    WrcApplier applier;
    size_t index;
    wchar_t summary[512];

    if (plan == NULL) {
        return wrc_core_fail(result, REG_ERR_ARGUMENT, 0,
                             L"reg_plan_apply: plan must not be NULL");
    }
    if (part != REG_PART_ALL && part != REG_PART_USER &&
        part != REG_PART_ADMIN) {
        return wrc_core_fail(result, REG_ERR_ARGUMENT, 0,
                             L"reg_plan_apply: invalid RegPart");
    }
    if (!wrc_options_validate(options, result)) {
        return REG_ERR_ARGUMENT;
    }

    memset(&applier, 0, sizeof(applier));
    applier.options = options;
    applier.result = result;
    applier.view = options != NULL ? options->wow64_view : 0;
    applier.dry_run = options != NULL ? options->dry_run : FALSE;

    if (result != NULL) {
        result->keys_created = 0;
        result->keys_deleted = 0;
        result->values_written = 0;
        result->values_deleted = 0;
        result->ops_skipped = 0;
        result->diagnostics = 0;
        result->win32_error = 0;
        result->line_number = 0;
        result->message[0] = L'\0';
    }

    for (index = 0; index < plan->op_count; ++index) {
        const RegOperation *op = &plan->ops[index];
        BOOL admin = wrc_root_needs_admin(op->root);
        wchar_t description[512];

        if ((part == REG_PART_USER && admin) ||
            (part == REG_PART_ADMIN && !admin)) {
            if (result != NULL) {
                result->ops_skipped += 1;
            }
            continue;
        }
        wrc_describe(op, description, ARRAYSIZE(description));
        wrc_log(options, applier.dry_run ? REG_LOG_INFO : REG_LOG_DEBUG,
                description);
        if (applier.dry_run) {
            wrc_count_dry_run(result, op);
            continue;
        }
        wrc_apply_operation(&applier, op);
    }

    if (result != NULL) {
        (void)StringCchPrintfW(
            summary, ARRAYSIZE(summary),
            L"%u key(s) created, %u deleted, %u value(s) written, %u "
            L"deleted, %u skipped",
            result->keys_created, result->keys_deleted, result->values_written,
            result->values_deleted, result->ops_skipped);
        wrc_log(options, REG_LOG_INFO, summary);
        if (applier.failed) {
            result->status = applier.failure_status;
            result->line_number = applier.failure_line;
            result->win32_error = applier.failure_win32;
            wrc_copy_message(result->message, ARRAYSIZE(result->message),
                             applier.failure_message);
        } else {
            result->status = REG_OK;
            result->line_number = 0;
            result->win32_error = 0;
            result->message[0] = L'\0';
        }
    }
    return applier.failed ? applier.failure_status : REG_OK;
}

RegStatus reg_plan_apply(const RegPlan *plan, BOOL admin_only,
                         const RegOptions *options, RegResult *result)
{
    return reg_plan_apply_part(plan, admin_only ? REG_PART_ADMIN : REG_PART_ALL,
                               options, result);
}

/* ------------------------------------------------------------------ */
/*  Convenience entry points                                           */
/* ------------------------------------------------------------------ */

RegStatus reg_apply_memory(const void *data, size_t size, BOOL admin_only,
                           const RegOptions *options, RegResult *result)
{
    RegPlan *plan = NULL;
    RegStatus status;

    status = reg_plan_parse(data, size, options, &plan, result);
    if (status != REG_OK) {
        return status;
    }
    status = reg_plan_apply(plan, admin_only, options, result);
    reg_plan_free(plan);
    return status;
}

RegStatus reg_apply_buffer(const void *data, size_t size, BOOL admin_only,
                           const RegOptions *options, RegResult *result)
{
    return reg_apply_memory(data, size, admin_only, options, result);
}

RegStatus reg_apply_file(const wchar_t *path, BOOL admin_only,
                         const RegOptions *options, RegResult *result)
{
    unsigned char *data = NULL;
    size_t size = 0;
    RegStatus status;

    if (path == NULL) {
        return wrc_core_fail(result, REG_ERR_ARGUMENT, 0,
                             L"reg_apply_file: path must not be NULL");
    }
    if (!wrc_options_validate(options, result)) {
        return REG_ERR_ARGUMENT;
    }
    if (!wrc_read_file(path, &data, &size, result)) {
        return result != NULL ? result->status : REG_ERR_IO;
    }
    status = reg_apply_memory(data, size, admin_only, options, result);
    free(data);
    return status;
}
