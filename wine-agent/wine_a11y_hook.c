/*
 * wine_a11y_hook.c — In-process WH_CALLWNDPROC hook DLL for Wine menus.
 *
 * Captures WM_MENUSELECT inside target Wine processes (where HMENU handles
 * are valid) and forwards the highlighted menu item text (or menu close)
 * via WM_COPYDATA to wine-a11y-bridge.exe.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wchar.h>

#define BRIDGE_WND_CLASS L"WineA11yBridgeMsgWnd"
#define MENU_COPYDATA_ID 0x4D454E55  /* 'MENU' */
#define CHAR_COPYDATA_ID 0x43484152  /* 'CHAR' */

typedef struct {
    DWORD pid;
    UINT item;
    UINT flags;
    BOOL closed;
    wchar_t text[256];
} MenuSelectMsg;

typedef struct {
    DWORD pid;
    wchar_t ch;
} TypedCharMsg;

static void clean_menu_text(const wchar_t *src, wchar_t *dst, size_t dst_sz) {
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_sz; i++) {
        if (src[i] == L'&') {
            if (src[i + 1] == L'&') {
                dst[j++] = L'&';
                i++;
            }
            continue;
        }
        if (src[i] == L'\t') {
            dst[j++] = L' ';
            continue;
        }
        dst[j++] = src[i];
    }
    dst[j] = L'\0';
}

__declspec(dllexport) LRESULT CALLBACK wine_getmsg_hook_proc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && wParam == PM_REMOVE && lParam) {
        MSG *m = (MSG *)lParam;
        if (m->message == WM_CHAR) {
            wchar_t ch = (wchar_t)m->wParam;
            if (ch >= 0x20 || ch == L'\b' || ch == L'\r' || ch == L'\t') {
                HWND bridge = FindWindowW(BRIDGE_WND_CLASS, NULL);
                if (bridge) {
                    TypedCharMsg cmsg;
                    cmsg.pid = GetCurrentProcessId();
                    cmsg.ch = ch;
                    COPYDATASTRUCT cds;
                    cds.dwData = CHAR_COPYDATA_ID;
                    cds.cbData = sizeof(cmsg);
                    cds.lpData = &cmsg;
                    DWORD_PTR res = 0;
                    SendMessageTimeoutW(bridge, WM_COPYDATA, (WPARAM)m->hwnd, (LPARAM)&cds,
                                        SMTO_ABORTIFHUNG, 50, &res);
                }
            }
        }
    }
    return CallNextHookEx(NULL, code, wParam, lParam);
}

__declspec(dllexport) LRESULT CALLBACK wine_menu_hook_proc(int code, WPARAM wParam, LPARAM lParam) {
    if (code >= 0 && lParam) {
        CWPSTRUCT *cwp = (CWPSTRUCT *)lParam;
        if (cwp->message == WM_MENUSELECT) {
            HWND bridge = FindWindowW(BRIDGE_WND_CLASS, NULL);
            if (bridge) {
                MenuSelectMsg msg;
                memset(&msg, 0, sizeof(msg));
                msg.pid = GetCurrentProcessId();
                msg.item = LOWORD(cwp->wParam);
                msg.flags = HIWORD(cwp->wParam);
                HMENU hMenu = (HMENU)cwp->lParam;

                if (msg.flags == 0xFFFF && hMenu == NULL) {
                    msg.closed = TRUE;
                } else if (hMenu) {
                    wchar_t raw[256] = L"";
                    UINT byPos = (msg.flags & MF_POPUP) ? MF_BYPOSITION : MF_BYCOMMAND;
                    if (GetMenuStringW(hMenu, msg.item, raw, 256, byPos) > 0) {
                        clean_menu_text(raw, msg.text, 256);
                    }
                }

                if (msg.closed || msg.text[0] != L'\0') {
                    COPYDATASTRUCT cds;
                    cds.dwData = MENU_COPYDATA_ID;
                    cds.cbData = sizeof(msg);
                    cds.lpData = &msg;
                    DWORD_PTR res = 0;
                    SendMessageTimeoutW(bridge, WM_COPYDATA, (WPARAM)cwp->hwnd, (LPARAM)&cds,
                                        SMTO_ABORTIFHUNG, 100, &res);
                }
            }
        }
    }
    return CallNextHookEx(NULL, code, wParam, lParam);
}
