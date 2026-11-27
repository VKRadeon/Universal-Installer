/*
 * win_reg_parse.h - internal interfaces of the C11 registry engine.
 *
 * Only the library translation units include this header; consumers include
 * win_reg_core.h.  Everything here is length-aware and allocation-aware:
 * the caller owns what it receives unless the comment says otherwise.
 */

#ifndef WIN_REG_PARSE_H
#define WIN_REG_PARSE_H

#include "win_reg_core.h"

/* Registry roots, in the order used by the operation plan. */
typedef enum RegRoot {
    REG_ROOT_HKCR = 0,
    REG_ROOT_HKCU,
    REG_ROOT_HKLM,
    REG_ROOT_HKU,
    REG_ROOT_HKCC
} RegRoot;

typedef enum RegOpKind {
    REG_OP_CREATE_KEY = 0,
    REG_OP_SET_VALUE,
    REG_OP_DELETE_VALUE,
    REG_OP_DELETE_KEY
} RegOpKind;

/*
 * Value payload.  Exactly one group of fields is meaningful, selected by
 * `type`; every pointer is owned by the plan.
 */
typedef struct RegValue {
    DWORD type;            /* REG_SZ, REG_EXPAND_SZ, ...                     */
    wchar_t *text;         /* REG_SZ / REG_EXPAND_SZ, may contain NULs       */
    size_t text_len;       /* length in characters, excluding the terminator */
    wchar_t **items;       /* REG_MULTI_SZ items                             */
    size_t *item_lens;     /* length of every item, in characters            */
    size_t item_count;
    unsigned char *bytes;  /* REG_BINARY / REG_NONE                          */
    size_t bytes_size;
    DWORD dword_value;     /* REG_DWORD                                      */
    unsigned long long qword_value;  /* REG_QWORD                             */
} RegValue;

/* One registry operation, in file order. */
typedef struct RegOperation {
    RegOpKind kind;
    RegRoot root;
    wchar_t *path;         /* owned, never empty                             */
    wchar_t *name;         /* owned, NULL for the default value (@)          */
    size_t name_len;
    RegValue value;
    unsigned int line;     /* 1-based physical line of the document          */
} RegOperation;

/* A located diagnostic.  `status` is REG_OK for warnings. */
typedef struct RegDiagnostic {
    RegStatus status;
    unsigned int line;
    BOOL is_error;
    wchar_t message[512];
} RegDiagnostic;

/*
 * The parsed document.  Read-only once reg_plan_parse() has returned.
 * `ops` and `diags` are owned; every string inside an operation is owned.
 */
struct RegPlan {
    RegOperation *ops;
    size_t op_count;
    size_t op_capacity;
    RegDiagnostic *diags;
    size_t diag_count;
    size_t diag_capacity;
    unsigned int error_count;
    RegStatus first_error_status;
    unsigned int first_error_line;
    wchar_t first_error_message[512];
    unsigned char mode;        /* 0, REG_MODE_*                            */
    BOOL needs_admin;
};

#define REG_MODE_HKLM 0x01
#define REG_MODE_HKCU 0x02
#define REG_MODE_MIXED 0x03

/* Growable wide-string builder used by the lexer and the expander. */
typedef struct WrcBuf {
    wchar_t *data;
    size_t length;
    size_t capacity;
} WrcBuf;

BOOL wrc_buf_init(WrcBuf *buffer, size_t initial_capacity);
BOOL wrc_buf_append(WrcBuf *buffer, const wchar_t *text, size_t length);
BOOL wrc_buf_append_char(WrcBuf *buffer, wchar_t character);
/* Returns the NUL-terminated buffer and resets the builder; NULL on OOM. */
wchar_t *wrc_buf_take(WrcBuf *buffer, size_t *length);
void wrc_buf_free(WrcBuf *buffer);

/* Roots. */
BOOL wrc_root_from_token(const wchar_t *token, size_t length, RegRoot *root);
BOOL wrc_root_needs_admin(RegRoot root);
const wchar_t *wrc_root_name(RegRoot root);
HKEY wrc_root_handle(RegRoot root);

/* Plan lifetime and bookkeeping. */
RegStatus wrc_plan_new(RegPlan **plan, RegResult *result);
void wrc_plan_free(RegPlan *plan);
RegOperation *wrc_plan_add(RegPlan *plan, RegOpKind kind, RegRoot root,
                           unsigned int line, RegResult *result);
void wrc_plan_emit(RegPlan *plan, const RegOptions *options, BOOL is_error,
                   RegStatus status, unsigned int line,
                   const wchar_t *message);
void wrc_plan_finish(RegPlan *plan, RegResult *result);

/* ------------------------------------------------------------------ */
/*  Parser entry points (parity names from PROJECT_CONTEXT.md 9.7)      */
/* ------------------------------------------------------------------ */

/*
 * Parser state for one document.  `section_path` is owned by the parser and
 * replaced whenever a new section header is seen.
 */
typedef struct WrcParser {
    RegPlan *plan;
    const RegOptions *options;
    BOOL lenient;
    BOOL has_section;        /* a value line may be parsed                  */
    BOOL seen_section;       /* a header after this point is a warning      */
    RegRoot section_root;
    wchar_t *section_path;   /* owned                                       */
    size_t section_path_len;
} WrcParser;

/*
 * All reg_parse_* functions return REG_OK when the construct was consumed,
 * even if a diagnostic was recorded: parsing continues after an error so that
 * the caller sees every problem at once, exactly like the Python core.  Only
 * allocation failures return REG_ERR_MEMORY.
 */
RegStatus reg_parse_document(RegPlan *plan, const wchar_t *text, size_t length,
                             const RegOptions *options);
RegStatus reg_parse_section(WrcParser *parser, const wchar_t *text,
                            size_t length, unsigned int line);
RegStatus reg_parse_value(WrcParser *parser, const wchar_t *text,
                          size_t length, unsigned int line);
RegStatus reg_parse_hex(WrcParser *parser, const wchar_t *payload,
                        size_t length, unsigned int line,
                        unsigned char **out, size_t *out_size);
RegStatus reg_unescape(WrcParser *parser, const wchar_t *text, size_t length,
                       const wchar_t *what, unsigned int line,
                       wchar_t **out, size_t *out_len);

/*
 * Expansion of string data (section 7.9).  `use_env` selects %VAR% lookup;
 * markers and %CD% always resolve from options->base_dir.  Returns the
 * expanded text (allocated) or NULL when nothing changed (caller then uses the
 * original pointer).
 */
RegStatus reg_expand_value(const RegOptions *options, BOOL use_env,
                           const wchar_t *text, size_t length, wchar_t **out,
                           size_t *out_len);

/* Shared file helper: reads a whole file into a malloc'ed buffer. */
BOOL wrc_read_file(const wchar_t *path, unsigned char **data, size_t *size,
                   RegResult *result);

/* Textual name of a registry value type ("REG_SZ", "REG_DWORD", ...). */
const wchar_t *wrc_type_name(DWORD type);

/*
 * Validates RegOptions (struct_size, wow64_view) before anything else
 * (PROJECT_CONTEXT.md 9.4).  Returns FALSE and fills `result` on a mismatch.
 */
BOOL wrc_options_validate(const RegOptions *options, RegResult *result);

/* Copies a message into a fixed-size buffer, always NUL-terminating. */
void wrc_copy_message(wchar_t *destination, size_t capacity,
                      const wchar_t *source);


#endif /* WIN_REG_PARSE_H */
