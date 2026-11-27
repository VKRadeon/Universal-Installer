/*
 * i18n.h - RU/EN user interface language for the installer wizard.
 *
 * The language is resolved once, at start-up:
 *   - [General] Language=ru  or =en  forces the language;
 *   - Language=auto (the default) follows the Windows UI language:
 *     PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN -> RU,
 *     every other language -> EN.
 *
 * All strings shown by the wizard live in the tables inside i18n.c and are
 * retrieved through i18n_text(), so translating the installer means editing
 * one file only.  Diagnostics produced by config_manifest/ are not translated.
 */

#ifndef I18N_H
#define I18N_H

#include <windows.h>

#include "config.h"

/* Concrete UI languages.  The values match CfgLanguage so that the result of
 * i18n_select() can be handed straight to cfg_manifest_localize(). */
typedef enum LangId {
    LANG_ID_RU = CFG_LANG_RU,   /* 1 */
    LANG_ID_EN = CFG_LANG_EN    /* 2 */
} LangId;

/* Indices into the string tables; one entry per visible string. */
typedef enum I18nText {
    I18N_CAPTION,                 /* message box caption                   */
    I18N_WINDOW_CAPTION,          /* title bar, %ls = application name     */
    I18N_HEADER_SUBTITLE,         /* header band, %ls = version            */
    I18N_LEFT_VERSION,            /* left panel, %ls = version             */
    I18N_BUTTON_BACK,
    I18N_BUTTON_NEXT,
    I18N_BUTTON_INSTALL,
    I18N_BUTTON_FINISH,
    I18N_BUTTON_CANCEL,
    I18N_BUTTON_BROWSE,
    I18N_WELCOME_HEADING,
    I18N_WELCOME_BODY,            /* %ls = app name, %ls = version         */
    I18N_README_HEADING,
    I18N_README_FALLBACK,         /* shown when the readme file is absent   */
    I18N_DEST_HEADING,
    I18N_DEST_BODY,
    I18N_DEST_SPACE,              /* %c drive letter, %.2f GB free, %lu MB */
    I18N_DEST_EMPTY_WARNING,
    I18N_DEST_NO_SPACE,           /* %ls drive, %lu MB needed, %lu MB free */
    I18N_DEST_DIALOG_TITLE,
    I18N_DEST_DIALOG_ERROR,
    I18N_COMPONENTS_HEADING,
    I18N_COMPONENTS_BODY,
    I18N_COMPONENTS_COLUMN_NAME,
    I18N_COMPONENTS_COLUMN_ARCHIVE,
    I18N_COMPONENTS_REQUIRED,     /* %ls = package name                    */
    I18N_COMPONENTS_SPACE,        /* %lu MB for the checked components     */
    I18N_COMPONENTS_EMPTY_WARNING,
    I18N_INSTALL_HEADING,
    I18N_INSTALL_BODY,            /* %ls = application name                */
    I18N_INSTALL_PREPARING,
    I18N_INSTALL_PACKAGE,         /* %ls = package name                    */
    I18N_INSTALL_CURRENT_FILE,    /* %ls = file being unpacked right now   */
    I18N_INSTALL_DONE,
    I18N_INSTALL_CANCELLING,
    I18N_INSTALL_ABORTED,
    I18N_INSTALL_FAILED,          /* %ls = package name, %ls = diagnostic  */
    I18N_INSTALL_WARNINGS,        /* %ls = first post-install problem      */
    /* The first archive of a package is not on the disk at all (not even after
     * the drive search), so there is nothing to unpack. */
    I18N_ARCHIVE_NOT_FOUND,       /* %ls = archive name                    */
    /* Multi-volume archives: the next .partN.rar / .rNN is not in the folder of
     * the first volume, so the user has to supply the disk that holds it. */
    I18N_VOLUME_HEADING,
    I18N_VOLUME_PROMPT,           /* %ls = file name of the volume         */
    I18N_VOLUME_RETRY,            /* label of the confirm button: "OK"     */
    I18N_VOLUME_DIALOG_TITLE,
    I18N_VOLUME_NOT_FOUND,
    I18N_VOLUME_COPY_FAILED,      /* %ls = folder the engine expects       */
    I18N_FINISH_HEADING,
    I18N_FINISH_BODY,             /* %ls = application name                */
    I18N_RUN_APP,                 /* %ls = application name                */
    I18N_CONFIRM_ABORT_INSTALL,
    I18N_CONFIRM_EXIT,
    I18N_LOAD_FAILED,             /* %ls = path of installer.ini           */
    I18N_TEXT_COUNT
} I18nText;

/*
 * Resolve `requested` (CFG_LANG_AUTO = follow the system), remember it as the
 * active language and return it.  Call once during start-up.
 */
LangId i18n_select(CfgLanguage requested);

/* Active language; LANG_ID_EN until i18n_select() has been called. */
LangId i18n_current(void);

/* Language of the Windows UI: RU for a Russian UI, EN otherwise. */
LangId i18n_system_language(void);

/*
 * String for `id` in the active language.  Never returns NULL; an unknown id
 * yields an empty string, and a missing translation falls back to the other
 * language.
 */
const wchar_t *i18n_text(I18nText id);

#endif /* I18N_H */
