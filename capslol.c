/*
 * CapsLoL Core — утилита перехвата CapsLock с заменой на Win+Space.
 * Версия без иконки в трее (скрытый фоновый процесс).
 *
 * Запуск: Включает перехват и прописывает себя в автозагрузку.
 * Повторный запуск: Закрывает работающую копию и удаляет из автозагрузки.
 *
 * Компиляция: gcc capslol_non-tray.c -luser32 -mwindows -municode -o CapsLoL.exe
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>

/* ================================================================== */
/* Константы                                                         */
/* ================================================================== */
#define REG_RUN_KEY      L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define APP_NAME_W       L"CapsLoL"

/* Уникальные системные имена (предотвращают конфликты) */
#define MUTEX_NAME       L"CapsLoL_Single_Instance_Mutex"
#define WND_CLASS_NAME   L"CapsLoL_Hidden_WndClass"
#define SHUTDOWN_TIMEOUT_MS  1500

/* ================================================================== */
/* Контекст приложения                                               */
/* ================================================================== */
static struct AppContext {
    HHOOK           hook;
    HANDLE          hMutex;
    BOOL            enabled;
    BOOL            caps_is_held;
} g_ctx = {
    .hook         = NULL,
    .hMutex       = NULL,
    .enabled      = TRUE,
    .caps_is_held = FALSE
};

/* ================================================================== */
/* Вспомогательная утилита: путь к .exe в кавычках для реестра       */
/* ================================================================== */
static DWORD GetQuotedAppPathW(WCHAR* buffer, DWORD bufferSize)
{
    WCHAR exePath[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);

    if (len == 0 || len >= MAX_PATH)
        return 0;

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
/* Работа с реестром (автозагрузка)                                  */
/* ================================================================== */
static void SetAutorun(BOOL enable)
{
    HKEY hKey;
    LONG result = RegOpenKeyExW(HKEY_CURRENT_USER, REG_RUN_KEY, 0,
                                KEY_SET_VALUE, &hKey);
    if (result != ERROR_SUCCESS) return;

    if (enable) {
        WCHAR quoted[MAX_PATH + 3];
        DWORD quotedLen = GetQuotedAppPathW(quoted, MAX_PATH + 3);

        if (quotedLen > 0) {
            RegSetValueExW(hKey, APP_NAME_W, 0, REG_SZ,
                           (const BYTE*)quoted,
                           (quotedLen + 1) * sizeof(WCHAR));
        }
    } else {
        RegDeleteValueW(hKey, APP_NAME_W);
    }

    RegCloseKey(hKey);
}

/* ================================================================== */
/* Низкоуровневый хук клавиатуры (WH_KEYBOARD_LL)                    */
/* ================================================================== */
static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam)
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
            if (isUp && g_ctx.caps_is_held) {
                g_ctx.caps_is_held = FALSE;
                return 1;
            }

            if (isDown) {
                if (g_ctx.caps_is_held) return 1;

                if (ctrlDown) {
                    g_ctx.enabled = !g_ctx.enabled;
                    g_ctx.caps_is_held = TRUE;
                    return 1;
                }

                if (!g_ctx.enabled) {
                    return CallNextHookEx(g_ctx.hook, nCode, wParam, lParam);
                }

                if (!altDown && !shiftDown) {
                    g_ctx.caps_is_held = TRUE;

                    INPUT inputs[4] = {0};

                    inputs[0].type = INPUT_KEYBOARD;
                    inputs[0].ki.wVk = VK_LWIN;

                    inputs[1].type = INPUT_KEYBOARD;
                    inputs[1].ki.wVk = VK_SPACE;

                    inputs[2].type = INPUT_KEYBOARD;
                    inputs[2].ki.wVk = VK_SPACE;
                    inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;

                    inputs[3].type = INPUT_KEYBOARD;
                    inputs[3].ki.wVk = VK_LWIN;
                    inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;

                    SendInput(4, inputs, sizeof(INPUT));

                    return 1;
                }
            }
        }
    }

    return CallNextHookEx(g_ctx.hook, nCode, wParam, lParam);
}

/* ================================================================== */
/* Оконная процедура (message-only window)                           */
/* ================================================================== */
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
        case WM_CREATE:
            SetAutorun(TRUE);
            return 0;

        case WM_CLOSE:
            SetAutorun(FALSE);
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ================================================================== */
/* Точка входа (Unicode)                                             */
/* ================================================================== */
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrevInst, LPWSTR lpCmdLine, int nShow)
{
    MSG       msg;
    WNDCLASSW wc;

    (void)hPrevInst;
    (void)lpCmdLine;
    (void)nShow;

    /* --------------------------------------------------------------- */
    /* Single-instance guard & Close Signal                           */
    /* --------------------------------------------------------------- */
    g_ctx.hMutex = CreateMutexW(NULL, TRUE, MUTEX_NAME);
    if (g_ctx.hMutex == NULL) return 1;

    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND hFirstWnd = FindWindowW(WND_CLASS_NAME, NULL);
        if (hFirstWnd) {
            DWORD pid = 0;
            GetWindowThreadProcessId(hFirstWnd, &pid);

            BOOL success = SendMessageTimeoutW(hFirstWnd, WM_CLOSE, 0, 0,
                                               SMTO_ABORTIFHUNG | SMTO_BLOCK,
                                               SHUTDOWN_TIMEOUT_MS, NULL);

            if (!success && pid != 0) {
                HANDLE hProc = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
                if (hProc) {
                    TerminateProcess(hProc, 0);
                    CloseHandle(hProc);
                    SetAutorun(FALSE);
                }
            }
        }
        CloseHandle(g_ctx.hMutex);
        return 0;
    }

    /* --------------------------------------------------------------- */
    /* Регистрация класса окна                                        */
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
    /* Создание message-only окна                                     */
    /* --------------------------------------------------------------- */
    HWND hwnd = CreateWindowExW(0, WND_CLASS_NAME, L"",
                                0, 0, 0, 0, 0,
                                HWND_MESSAGE, NULL, hInst, NULL);
    if (!hwnd) {
        CloseHandle(g_ctx.hMutex);
        return 1;
    }

    /* --------------------------------------------------------------- */
    /* Установка хука                                                 */
    /* --------------------------------------------------------------- */
    g_ctx.hook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, hInst, 0);
    if (!g_ctx.hook) {
        DestroyWindow(hwnd);
        CloseHandle(g_ctx.hMutex);
        return 1;
    }

    /* --------------------------------------------------------------- */
    /* Цикл сообщений                                                 */
    /* --------------------------------------------------------------- */
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    /* --------------------------------------------------------------- */
    /* Штатное завершение                                             */
    /* --------------------------------------------------------------- */
    UnhookWindowsHookEx(g_ctx.hook);
    ReleaseMutex(g_ctx.hMutex);
    CloseHandle(g_ctx.hMutex);

    return 0;
}