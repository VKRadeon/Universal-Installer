/*
 * i18n.c - RU/EN string tables and language selection.
 *
 * Every visible string of the wizard is stored here once, in both languages;
 * the UI code only asks for string ids (see i18n.h).  Adding a language means
 * adding a column to I18nEntry and extending i18n_text().
 */

#include "i18n.h"

#include <windows.h>

typedef struct I18nEntry {
    const wchar_t *ru;
    const wchar_t *en;
} I18nEntry;

static const I18nEntry g_texts[I18N_TEXT_COUNT] = {
    [I18N_CAPTION] = { L"Установка", L"Setup" },
    [I18N_WINDOW_CAPTION] = { L"Установка — %ls", L"Setup — %ls" },
    [I18N_HEADER_SUBTITLE] = { L"Мастер установки — версия %ls",
                               L"Setup wizard — version %ls" },
    [I18N_LEFT_VERSION] = { L"Версия %ls", L"Version %ls" },

    [I18N_BUTTON_BACK] = { L"< Назад", L"< Back" },
    [I18N_BUTTON_NEXT] = { L"Далее >", L"Next >" },
    [I18N_BUTTON_INSTALL] = { L"Установить", L"Install" },
    [I18N_BUTTON_FINISH] = { L"Готово", L"Finish" },
    [I18N_BUTTON_CANCEL] = { L"Отмена", L"Cancel" },
    [I18N_BUTTON_BROWSE] = { L"Обзор…", L"Browse…" },

    [I18N_WELCOME_HEADING] = { L"Добро пожаловать!", L"Welcome!" },
    [I18N_WELCOME_BODY] = {
        L"Мастер установки установит %ls версии %ls.\r\n\r\n"
        L"Для продолжения нажмите «Далее».",
        L"The setup wizard will install %ls version %ls.\r\n\r\n"
        L"Click «Next» to continue."
    },

    [I18N_README_HEADING] = { L"Важная информация", L"Important information" },
    [I18N_README_FALLBACK] = {
        L"Мастер установки\r\n"
        L"\r\n"
        L"Файл с текстом соглашения не найден, поэтому показан этот текст по "
        L"умолчанию.\r\n"
        L"\r\n"
        L"Установщик распаковывает архивы выбранных компонентов в папку "
        L"установки.  Системный реестр не изменяется, ярлыки не создаются, "
        L"поэтому установку можно смело прервать кнопкой «Отмена»: созданные "
        L"файлы будут удалены.\r\n",
        L"Setup wizard\r\n"
        L"\r\n"
        L"The agreement file could not be found, so this default text is "
        L"shown instead.\r\n"
        L"\r\n"
        L"The installer unpacks the archives of the selected components into "
        L"the installation folder.  The registry is not modified and no "
        L"shortcuts are created, so the installation can safely be aborted "
        L"with «Cancel»: the files created so far are deleted again.\r\n"
    },

    [I18N_DEST_HEADING] = { L"Папка установки", L"Destination folder" },
    [I18N_DEST_BODY] = {
        L"Программа будет установлена в следующую папку. "
        L"Чтобы выбрать другую папку, нажмите «Обзор».",
        L"The program will be installed in the following folder. "
        L"Click «Browse» to select a different folder."
    },
    [I18N_DEST_SPACE] = {
        L"Свободно на диске %c: %.2f ГБ\r\n"
        L"Требуется места: %lu МБ",
        L"Free disk space on drive %c: %.2f GB\r\n"
        L"Required space: %lu MB"
    },
    [I18N_DEST_EMPTY_WARNING] = { L"Укажите папку установки.",
                                  L"Please specify the installation folder." },
    [I18N_DEST_NO_SPACE] = {
        L"На диске %ls недостаточно свободного места: требуется %lu МБ, "
        L"свободно %lu МБ.\r\n\r\n"
        L"Освободите место на диске или выберите другую папку установки.",
        L"Not enough free space on drive %ls: %lu MB required, %lu MB free."
        L"\r\n\r\n"
        L"Free some space on the disk or select a different installation "
        L"folder."
    },
    [I18N_DEST_DIALOG_TITLE] = { L"Выбор папки установки",
                                 L"Select the installation folder" },
    [I18N_DEST_DIALOG_ERROR] = {
        L"Не удалось открыть диалог выбора папки.",
        L"The folder selection dialog could not be opened."
    },

    [I18N_COMPONENTS_HEADING] = { L"Выбор компонентов", L"Select components" },
    [I18N_COMPONENTS_BODY] = {
        L"Отметьте компоненты, которые нужно установить. "
        L"Обязательные компоненты отмечены заранее.",
        L"Check the components to install. "
        L"Required components are already selected."
    },
    [I18N_COMPONENTS_COLUMN_NAME] = { L"Компонент", L"Component" },
    [I18N_COMPONENTS_COLUMN_ARCHIVE] = { L"Архив", L"Archive" },
    [I18N_COMPONENTS_REQUIRED] = { L"%ls (обязательно)", L"%ls (required)" },
    [I18N_COMPONENTS_SPACE] = { L"Требуется места: %lu МБ",
                                L"Space required: %lu MB" },
    [I18N_COMPONENTS_EMPTY_WARNING] = {
        L"Выберите хотя бы один компонент для установки.",
        L"Select at least one component to install."
    },

    [I18N_INSTALL_HEADING] = { L"Установка", L"Installing" },
    [I18N_INSTALL_BODY] = {
        L"Подождите, выполняется установка %ls.\r\n"
        L"Это может занять несколько минут.",
        L"Please wait while %ls is being installed.\r\n"
        L"This may take a few minutes."
    },
    [I18N_INSTALL_PREPARING] = { L"Подготовка к установке...",
                                 L"Preparing the installation..." },
    [I18N_INSTALL_PACKAGE] = {
        L"Установка компонента «%ls»...",
        L"Installing component «%ls»..."
    },
    [I18N_INSTALL_CURRENT_FILE] = { L"Текущий файл: %ls", L"Current file: %ls" },
    [I18N_INSTALL_DONE] = { L"Установка завершена.", L"Installation complete." },
    [I18N_INSTALL_CANCELLING] = { L"Отмена установки...",
                                  L"Cancelling the installation..." },
    [I18N_INSTALL_ABORTED] = {
        L"Установка прервана. Созданные файлы удалены.",
        L"The installation was interrupted. The files created so far were deleted."
    },
    [I18N_INSTALL_FAILED] = {
        L"Не удалось установить компонент «%ls».\r\n\r\n%ls\r\n\r\n"
        L"Созданные файлы удалены.",
        L"Could not install component «%ls».\r\n\r\n%ls\r\n\r\n"
        L"The files created so far were deleted."
    },

    [I18N_INSTALL_WARNINGS] = {
        L"Установка завершена, но не все действия выполнены.\r\n\r\n%ls",
        L"The installation finished, but some steps could not be completed."
        L"\r\n\r\n%ls"
    },
    [I18N_ARCHIVE_NOT_FOUND] = {
        L"Архив «%ls» не найден ни в активной папке, ни рядом с setup.exe, "
        L"ни на одном из дисков.",
        L"The archive «%ls» was not found in the active folder, next to "
        L"setup.exe or on any drive."
    },

    [I18N_VOLUME_HEADING] = { L"Требуется следующий диск",
                              L"Next disk required" },
    [I18N_VOLUME_PROMPT] = {
        L"Вставьте диск со следующим томом архива: %ls и нажмите «ОК», "
        L"либо укажите расположение файла через «Обзор».",
        L"Insert the disk containing the next archive volume: %ls and click "
        L"\"OK\", or locate the file via \"Browse\"."
    },
    [I18N_VOLUME_RETRY] = { L"ОК", L"OK" },
    [I18N_VOLUME_DIALOG_TITLE] = { L"Выбор папки с томом архива",
                                   L"Select the folder with the archive volume" },
    [I18N_VOLUME_NOT_FOUND] = {
        L"В выбранной папке нет нужного файла. Выберите другую папку.",
        L"The selected folder does not contain the file. Choose another folder."
    },
    [I18N_VOLUME_COPY_FAILED] = {
        L"Не удалось скопировать файл в папку:\r\n%ls\r\n\r\n"
        L"Скопируйте его вручную и нажмите «ОК».",
        L"Could not copy the file to:\r\n%ls\r\n\r\n"
        L"Copy it manually and click \"OK\"."
    },

    [I18N_FINISH_HEADING] = { L"Завершение работы мастера",
                              L"Completing the setup wizard" },
    [I18N_FINISH_BODY] = {
        L"%ls установлена на этот компьютер.\r\n\r\n"
        L"Нажмите «Готово», чтобы закрыть мастер.",
        L"%ls has been installed on this computer.\r\n\r\n"
        L"Click «Finish» to close the wizard."
    },
    [I18N_RUN_APP] = { L"Запустить %ls после закрытия мастера",
                       L"Launch %ls after closing the wizard" },

    [I18N_CONFIRM_ABORT_INSTALL] = { L"Прервать установку?",
                                     L"Abort the installation?" },
    [I18N_CONFIRM_EXIT] = {
        L"Вы действительно хотите выйти из мастера установки?",
        L"Do you really want to exit the setup wizard?"
    },
    [I18N_LOAD_FAILED] = { L"Не удалось загрузить %ls", L"Could not load %ls" }
};

static LangId g_language = LANG_ID_EN;

LangId i18n_system_language(void)
{
    LANGID id = GetUserDefaultUILanguage();

    return (PRIMARYLANGID(id) == LANG_RUSSIAN) ? LANG_ID_RU : LANG_ID_EN;
}

LangId i18n_select(CfgLanguage requested)
{
    if (requested == CFG_LANG_RU) {
        g_language = LANG_ID_RU;
    } else if (requested == CFG_LANG_EN) {
        g_language = LANG_ID_EN;
    } else {
        g_language = i18n_system_language();
    }
    return g_language;
}

LangId i18n_current(void)
{
    return g_language;
}

const wchar_t *i18n_text(I18nText id)
{
    unsigned int index = (unsigned int)id;
    const I18nEntry *entry;
    const wchar_t *text;

    if (index >= (unsigned int)I18N_TEXT_COUNT) {
        return L"";
    }
    entry = &g_texts[index];
    text = (g_language == LANG_ID_RU) ? entry->ru : entry->en;
    if (text == NULL) {
        text = (g_language == LANG_ID_RU) ? entry->en : entry->ru;
    }
    return (text != NULL) ? text : L"";
}
