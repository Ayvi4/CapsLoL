/*
 * CapsLoL — утилита перехвата CapsLock с заменой на Win+Space.
 *
 * Компиляция: gcc capslol.c -luser32 -mwindows -municode -o CapsLoL.exe
 *
 * Логика:  WH_KEYBOARD_LL перехватывает CapsLock, эмулирует Win+Space
 *          (смена раскладки в Windows). Ctrl+CapsLock — тумблер вкл/выкл.
 *          Иконка в системном трее, контекстное меню.
 */

/* ================================================================== */
/*  Unicode                                                           */
/* ================================================================== */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <wchar.h>

/* ================================================================== */
/*  Константы                                                         */
/* ================================================================== */
#define WM_TRAYICON      (WM_USER + 1)
#define ID_TRAY_EXIT     1001
#define ID_TRAY_AUTORUN  1002
#define TRAY_ICON_ID     1

#define REG_RUN_KEY      L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define APP_NAME_W       L"CapsLoL"

/* Уникальные системные имена (предотвращают конфликты между версиями) */
#define MUTEX_NAME       L"CapsLoL_Single_Instance_Mutex"
#define WND_CLASS_NAME   L"CapsLoL_Hidden_WndClass"

/* ================================================================== */
/*  Контекст приложения (всё глобальное состояние в одной структуре)  */
/* ================================================================== */
static struct AppContext {
    HHOOK           hook;           /* дескриптор низкоуровневого хука */
    HWND            hwnd;           /* скрытое message-only окно       */
    NOTIFYICONDATAW nid;            /* структура иконки трея           */
    HANDLE          hMutex;         /* mutex для single-instance       */

    BOOL enabled;                   /* CapsLoL вкл/выкл                */
    BOOL caps_is_held;              /* предохранитель автоповтора      */
} g_ctx = {
    /*
     * Явная инициализация: enabled = TRUE (программа запускается
     * включённой), все остальные поля обнуляются (NULL / FALSE).
     */
    .hook         = NULL,
    .hwnd         = NULL,
    .hMutex       = NULL,
    .enabled      = TRUE,
    .caps_is_held = FALSE
};

/* ================================================================== */
/*  Вспомогательная утилита: путь к .exe в кавычках для реестра       */
/* ================================================================== */
/* Возвращает длину строки (без учета \0) или 0 в случае ошибки */
static DWORD GetQuotedAppPathW(WCHAR* buffer, DWORD bufferSize)
{
    WCHAR exePath[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);

    if (len == 0 || len >= MAX_PATH)
        return 0;

    /* Нужно: " + path + " + \0 = len + 3 символа */
    if (bufferSize < len + 3)
        return 0;

    buffer[0] = L'"';
    for (DWORD i = 0; i < len; ++i)
        buffer[1 + i] = exePath[i];
    buffer[len + 1] = L'"';
    buffer[len + 2] = L'\0';

    return len + 2; 
}

/* ================================================================== */
/*  Работа с реестром (автозагрузка)                                  */
/* ================================================================== */

/*
 * Проверка: стоит ли программа в автозагрузке.
 * Сравнение путей — регистронезависимое (_wcsicmp), т.к. Windows
 * может вернуть путь в любом регистре.
 */
static BOOL IsAutorunEnabled(void)
{
    HKEY  hKey;
    BOOL  enabled = FALSE;
    LONG  result;

    result = RegOpenKeyExW(HKEY_CURRENT_USER, REG_RUN_KEY, 0,
                           KEY_READ, &hKey);
    if (result != ERROR_SUCCESS)
        return FALSE;

    {
        WCHAR regValue[MAX_PATH + 3];
        DWORD size  = sizeof(regValue);
        DWORD type  = REG_NONE;

        result = RegQueryValueExW(hKey, APP_NAME_W, NULL, &type,
                                  (LPBYTE)regValue, &size);
        if (result == ERROR_SUCCESS && type == REG_SZ) {
            WCHAR quoted[MAX_PATH + 3];
            if (GetQuotedAppPathW(quoted, MAX_PATH + 3) &&
                _wcsicmp(regValue, quoted) == 0)
            {
                enabled = TRUE;
            }
        }
    }

    RegCloseKey(hKey);
    return enabled;
}

/* Вкл/выкл автозагрузки */
static void SetAutorun(BOOL enable)
{
    HKEY hKey;
    LONG result;

    if (enable) {
        result = RegOpenKeyExW(HKEY_CURRENT_USER, REG_RUN_KEY, 0,
                               KEY_SET_VALUE, &hKey);
        if (result != ERROR_SUCCESS) return;

        {
            WCHAR quoted[MAX_PATH + 3];
            DWORD quotedLen = GetQuotedAppPathW(quoted, MAX_PATH + 3);
            
            if (quotedLen > 0) {
                RegSetValueExW(hKey, APP_NAME_W, 0, REG_SZ,
                               (const BYTE*)quoted,
                               (quotedLen + 1) * sizeof(WCHAR));
            }
        }
        RegCloseKey(hKey);
    } else {
        result = RegOpenKeyExW(HKEY_CURRENT_USER, REG_RUN_KEY, 0,
                               KEY_SET_VALUE, &hKey);
        if (result != ERROR_SUCCESS) return;

        RegDeleteValueW(hKey, APP_NAME_W);
        RegCloseKey(hKey);
    }
}

/*
 * При старте — синхронизировать запись в реестре (создать или
 * обновить, если путь изменился).
 */
/* Обновляет путь в автозагрузке, только если запись уже существует */
static void SyncExistingAutorunPath(void)
{
    HKEY  hKey;
    LONG  result;
    BOOL  needsUpdate = FALSE;
    
    WCHAR quoted[MAX_PATH + 3];
    DWORD quotedLen = GetQuotedAppPathW(quoted, MAX_PATH + 3);
    
    if (quotedLen == 0) return;

    result = RegOpenKeyExW(HKEY_CURRENT_USER, REG_RUN_KEY, 0,
                           KEY_READ | KEY_SET_VALUE, &hKey);
    if (result != ERROR_SUCCESS) return;

    {
        WCHAR regValue[MAX_PATH + 3];
        DWORD size  = sizeof(regValue);
        DWORD type  = REG_NONE;

        result = RegQueryValueExW(hKey, APP_NAME_W, NULL, &type,
                                  (LPBYTE)regValue, &size);
                                  
        if (result == ERROR_SUCCESS && type == REG_SZ) {
            if (_wcsicmp(regValue, quoted) != 0) {
                needsUpdate = TRUE;
            }
        }
    }

    if (needsUpdate) {
        RegSetValueExW(hKey, APP_NAME_W, 0, REG_SZ,
                       (const BYTE*)quoted,
                       (quotedLen + 1) * sizeof(WCHAR));
    }

    RegCloseKey(hKey);
}

/* ================================================================== */
/*  Контекстное меню системного трея                                  */
/* ================================================================== */
static void ShowTrayMenu(void)
{
    POINT pt;
    HMENU hMenu;

    GetCursorPos(&pt);

    hMenu = CreatePopupMenu();
    if (!hMenu) return;

    {
        UINT checked = IsAutorunEnabled() ? MF_CHECKED : MF_UNCHECKED;
        AppendMenuW(hMenu, MF_STRING | checked, ID_TRAY_AUTORUN,
                    L"Run at startup");
    }

    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"Exit");

    SetForegroundWindow(g_ctx.hwnd);
    TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
                   pt.x, pt.y, 0, g_ctx.hwnd, NULL);

    /*
     * Костыль против «залипания» меню: PostMessage(WM_NULL) принудительно
     * выталкивает очередь и заставляет систему закрыть меню при клике
     * мимо него.
     */
    PostMessage(g_ctx.hwnd, WM_NULL, 0, 0);

    DestroyMenu(hMenu);
}

/* ================================================================== */
/*  Низкоуровневый хук клавиатуры (WH_KEYBOARD_LL)                    */
/* ================================================================== */
static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam,
                                              LPARAM lParam)
{
    if (nCode == HC_ACTION) {
        const KBDLLHOOKSTRUCT* k = (const KBDLLHOOKSTRUCT*)lParam;
        BOOL isDown   = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        BOOL isUp     = (wParam == WM_KEYUP   || wParam == WM_SYSKEYUP);
        BOOL isCaps   = (k->vkCode == VK_CAPITAL);

        BOOL ctrlDown   = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        BOOL altDown    = (GetAsyncKeyState(VK_MENU)    & 0x8000) != 0;
        BOOL shiftDown  = (GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0;

        if (isCaps) {
            /*
             * -------------------------------------------------------
             *  1. KEYUP — отлов «сиротского» отпускания.
             *     Если мы ранее заблокировали KEYDOWN, то обязаны
             *     заблокировать и соответствующий KEYUP.  Этот блок
             *     должен быть самым первым, чтобы перехват был
             *     безусловным (даже если изменились модификаторы).
             * -------------------------------------------------------
             */
            if (isUp && g_ctx.caps_is_held) {
                g_ctx.caps_is_held = FALSE;
                return 1;
            }

            /* ------------------------------------------------------- */
            /*  2. KEYDOWN                                             */
            /* ------------------------------------------------------- */
            if (isDown) {

                /* ---- 2а. Предохранитель автоповтора --------------- */
                /* Стоит на самом верху блока isDown, чтобы повторные  */
                /* события зажатой клавиши глушились до её отпускания. */
                if (g_ctx.caps_is_held) {
                    return 1;
                }

                /* ---- 2б. Ctrl + CapsLock — тумблер вкл/выкл ------- */
                if (ctrlDown) {
                    g_ctx.enabled = !g_ctx.enabled;
                    /*
                     * Выставляем caps_is_held = TRUE сразу после
                     * переключения.  Это не даёт автоповтору снова
                     * войти в этот блок и циклически переключать
                     * режим десятки раз в секунду, пока зажаты
                     * клавиши.
                     */
                    g_ctx.caps_is_held = TRUE;
                    return 1;
                }

                /* ---- 2в. Если CapsLoL выключен — пропускаем ------- */
                if (!g_ctx.enabled) {
                    return CallNextHookEx(g_ctx.hook, nCode, wParam, lParam);
                }

                /* ---- 2г. Штатное преобразование CapsLock → Win+Space */
                if (!altDown && !shiftDown) {
                    g_ctx.caps_is_held = TRUE;   /* взводим предохранитель */

                    INPUT inputs[4] = {0};

                    /* Win down */
                    inputs[0].type = INPUT_KEYBOARD;
                    inputs[0].ki.wVk = VK_LWIN;

                    /* Space down */
                    inputs[1].type = INPUT_KEYBOARD;
                    inputs[1].ki.wVk = VK_SPACE;

                    /* Space up */
                    inputs[2].type = INPUT_KEYBOARD;
                    inputs[2].ki.wVk = VK_SPACE;
                    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;

                    /* Win up */
                    inputs[3].type = INPUT_KEYBOARD;
                    inputs[3].ki.wVk = VK_LWIN;
                    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;

                    SendInput(4, inputs, sizeof(INPUT));

                    return 1;
                }
                /*
                 * CapsLock с модификаторами (Alt / Shift) —
                 * пускаем событие в систему.
                 */
            }
        }
    }

    return CallNextHookEx(g_ctx.hook, nCode, wParam, lParam);
}

/* ================================================================== */
/*  Оконная процедура (message-only window + трей)                    */
/* ================================================================== */
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg,
                                WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
        case WM_CREATE:
            g_ctx.hwnd = hwnd;

            g_ctx.nid.cbSize           = sizeof(NOTIFYICONDATAW);
            g_ctx.nid.hWnd             = hwnd;
            g_ctx.nid.uID              = TRAY_ICON_ID;
            g_ctx.nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
            g_ctx.nid.uCallbackMessage = WM_TRAYICON;
            g_ctx.nid.hIcon            = LoadIconW(NULL, IDI_APPLICATION);

            wcsncpy(g_ctx.nid.szTip, L"CapsLoL",
                    (sizeof(g_ctx.nid.szTip) / sizeof(g_ctx.nid.szTip[0])) - 1);
            g_ctx.nid.szTip[(sizeof(g_ctx.nid.szTip) / sizeof(g_ctx.nid.szTip[0])) - 1] = L'\0';

            Shell_NotifyIconW(NIM_ADD, &g_ctx.nid);

            SyncExistingAutorunPath();
            return 0;

        case WM_DESTROY:
            Shell_NotifyIconW(NIM_DELETE, &g_ctx.nid);
            PostQuitMessage(0);
            return 0;

        case WM_TRAYICON:
            switch (lParam) {
                case WM_RBUTTONUP:
                case WM_CONTEXTMENU:
                    ShowTrayMenu();
                    break;
            }
            return 0;

        case WM_COMMAND:
            switch (LOWORD(wParam)) {
                case ID_TRAY_EXIT:
                    DestroyWindow(hwnd);
                    break;

                case ID_TRAY_AUTORUN:
                    SetAutorun(!IsAutorunEnabled());
                    break;
            }
            return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ================================================================== */
/*  Точка входа (Unicode)                                             */
/* ================================================================== */
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrevInst,
                    LPWSTR lpCmdLine, int nShow)
{
    MSG       msg;
    WNDCLASSW wc;

    (void)hPrevInst;
    (void)lpCmdLine;
    (void)nShow;

    /* --------------------------------------------------------------- */
    /*  Single-instance guard                                          */
    /* --------------------------------------------------------------- */
    g_ctx.hMutex = CreateMutexW(NULL, TRUE, MUTEX_NAME);
    if (g_ctx.hMutex == NULL ||
        GetLastError() == ERROR_ALREADY_EXISTS)
    {
        if (g_ctx.hMutex) CloseHandle(g_ctx.hMutex);
        return 0;
    }

    /* --------------------------------------------------------------- */
    /*  Регистрация класса окна                                        */
    /* --------------------------------------------------------------- */
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.lpszClassName = WND_CLASS_NAME;

    if (!RegisterClassW(&wc)) {
        CloseHandle(g_ctx.hMutex);
        return 1;
    }

    /* --------------------------------------------------------------- */
    /*  Создание message-only окна                                     */
    /* --------------------------------------------------------------- */
    g_ctx.hwnd = CreateWindowExW(0, WND_CLASS_NAME, L"",
                                 0, 0, 0, 0, 0,
                                 HWND_MESSAGE, NULL, hInst, NULL);
    if (!g_ctx.hwnd) {
        CloseHandle(g_ctx.hMutex);
        return 1;
    }

    /* --------------------------------------------------------------- */
    /*  Установка хука                                                 */
    /* --------------------------------------------------------------- */
    g_ctx.hook = SetWindowsHookExW(WH_KEYBOARD_LL,
                                   LowLevelKeyboardProc,
                                   hInst, 0);
    if (!g_ctx.hook) {
        DestroyWindow(g_ctx.hwnd);   /* триггерит WM_DESTROY → удаление трея */
        CloseHandle(g_ctx.hMutex);
        return 1;
    }

    /* --------------------------------------------------------------- */
    /*  Цикл сообщений                                                 */
    /* --------------------------------------------------------------- */
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    /* --------------------------------------------------------------- */
    /*  Штатное завершение                                             */
    /* --------------------------------------------------------------- */
    UnhookWindowsHookEx(g_ctx.hook);
    ReleaseMutex(g_ctx.hMutex);
    CloseHandle(g_ctx.hMutex);

    return 0;
}
