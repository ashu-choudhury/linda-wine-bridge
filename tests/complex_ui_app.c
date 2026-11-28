/*
 * complex_ui_app.c — Comprehensive Win32 Enterprise Mail & Review Suite
 * test harness for linda-wine-bridge.
 *
 * Exercises end-to-end:
 *   - Menu bar with nested submenu (File -> New -> Mail Message, Exit)
 *   - Search Edit box + Search button (live-filters SysListView32)
 *   - Multi-column SysListView32 (Report view, LVS_EX_CHECKBOXES, Context Menu)
 *   - Context menu on ListView (WM_CONTEXTMENU -> Mark Read / Reply / Delete)
 *   - ListBox (3 items)
 *   - Nested SysTreeView32 (3 levels, expand/collapse)
 *   - Multi-page SysTabControl32 (Inbox / Reviews / Settings pages)
 *   - ComboBox (CBS_DROPDOWNLIST), CheckBox, RadioButton, TrackBar, UpDown, ProgressBar
 *   - Multi-line Edit + Modal MessageBoxW confirmation dialog
 *   - StatusBar (msctls_statusbar32)
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <wchar.h>

#define ID_SEARCH_EDIT 100
#define ID_SEARCH_BTN  101
#define ID_LISTVIEW    102
#define ID_LISTBOX     103
#define ID_TREEVIEW    104
#define ID_TAB         105
#define ID_COMBO       106
#define ID_CHECK       107
#define ID_RADIO1      108
#define ID_TRACKBAR    109
#define ID_UPDOWN      110
#define ID_UPDOWN_EDIT 111
#define ID_PROGRESS    112
#define ID_EDIT        113
#define ID_BTN_SEND    114
#define ID_STATUSBAR   115
#define ID_REVIEW_EDIT 116

#define IDM_NEW_MSG    201
#define IDM_EXIT       202
#define IDM_CTX_READ   301
#define IDM_CTX_REPLY  302
#define IDM_CTX_DELETE 303

static HWND g_controls[12];
static int g_num_controls = 0;
static HWND g_lv = NULL;
static HWND g_search = NULL;
static HWND g_status = NULL;
static HWND g_review_edit = NULL;
static HWND g_tab = NULL;

static void add_lv_col(HWND lv, int col, const wchar_t *text, int width) {
    LVCOLUMNW lvc;
    ZeroMemory(&lvc, sizeof(lvc));
    lvc.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
    lvc.pszText = (LPWSTR)text;
    lvc.cx = width;
    lvc.iSubItem = col;
    SendMessageW(lv, LVM_INSERTCOLUMNW, (WPARAM)col, (LPARAM)&lvc);
}

static void add_lv_row(HWND lv, int row, const wchar_t *c0, const wchar_t *c1, const wchar_t *c2) {
    LVITEMW lvi;
    ZeroMemory(&lvi, sizeof(lvi));
    lvi.mask = LVIF_TEXT;
    lvi.iItem = row;
    lvi.iSubItem = 0;
    lvi.pszText = (LPWSTR)c0;
    SendMessageW(lv, LVM_INSERTITEMW, 0, (LPARAM)&lvi);

    lvi.iSubItem = 1;
    lvi.pszText = (LPWSTR)c1;
    SendMessageW(lv, LVM_SETITEMTEXTW, (WPARAM)row, (LPARAM)&lvi);

    lvi.iSubItem = 2;
    lvi.pszText = (LPWSTR)c2;
    SendMessageW(lv, LVM_SETITEMTEXTW, (WPARAM)row, (LPARAM)&lvi);
}

static void populate_lv(HWND lv, const wchar_t *filter) {
    SendMessageW(lv, LVM_DELETEALLITEMS, 0, 0);
    struct { const wchar_t *subj; const wchar_t *status; const wchar_t *from; } rows[] = {
        { L"Welcome", L"Unread", L"alice@example.com" },
        { L"Invoice", L"Read", L"billing@example.com" },
        { L"Meeting", L"Unread", L"bob@example.com" },
        { L"Code Review", L"Flagged", L"carol@example.com" },
    };
    int idx = 0;
    for (int i = 0; i < 4; i++) {
        if (!filter || !filter[0] || wcsstr(rows[i].subj, filter) || wcsstr(rows[i].from, filter)) {
            add_lv_row(lv, idx++, rows[i].subj, rows[i].status, rows[i].from);
        }
    }
    if (idx > 0) {
        ListView_SetItemState(lv, 0, LVIS_FOCUSED | LVIS_SELECTED, LVIS_FOCUSED | LVIS_SELECTED);
    }
}

static HTREEITEM add_tv_item(HWND tv, HTREEITEM parent, const wchar_t *text) {
    TVINSERTSTRUCTW tvis;
    ZeroMemory(&tvis, sizeof(tvis));
    tvis.hParent = parent;
    tvis.hInsertAfter = TVI_LAST;
    tvis.item.mask = TVIF_TEXT;
    tvis.item.pszText = (LPWSTR)text;
    return (HTREEITEM)SendMessageW(tv, TVM_INSERTITEMW, 0, (LPARAM)&tvis);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            HINSTANCE hInst = ((CREATESTRUCTW *)lParam)->hInstance;

            HMENU hMenu = CreateMenu();
            HMENU hFile = CreatePopupMenu();
            HMENU hNewSub = CreatePopupMenu();
            AppendMenuW(hNewSub, MF_STRING, IDM_NEW_MSG, L"&Mail Message\tCtrl+N");
            AppendMenuW(hFile, MF_POPUP, (UINT_PTR)hNewSub, L"&New");
            AppendMenuW(hFile, MF_STRING, IDM_EXIT, L"E&xit");
            AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hFile, L"&File");
            SetMenu(hwnd, hMenu);

            /* 0: Search Edit */
            g_search = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"Edit", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                10, 10, 310, 24, hwnd, (HMENU)ID_SEARCH_EDIT, hInst, NULL);
            HWND sbtn = CreateWindowExW(
                0, L"Button", L"Search",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                330, 10, 100, 24, hwnd, (HMENU)ID_SEARCH_BTN, hInst, NULL);

            /* 2: Multi-column SysListView32 */
            g_lv = CreateWindowExW(
                WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                10, 42, 420, 120, hwnd, (HMENU)ID_LISTVIEW, hInst, NULL);
            SendMessageW(g_lv, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_CHECKBOXES);
            add_lv_col(g_lv, 0, L"Subject", 140);
            add_lv_col(g_lv, 1, L"Status", 80);
            add_lv_col(g_lv, 2, L"From", 180);
            populate_lv(g_lv, NULL);

            /* 3: ListBox */
            HWND lb = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"ListBox", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | LBS_NOTIFY | LBS_HASSTRINGS | WS_VSCROLL,
                10, 170, 200, 80, hwnd, (HMENU)ID_LISTBOX, hInst, NULL);
            SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)L"Alpha");
            SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)L"Beta");
            SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)L"Gamma");
            SendMessageW(lb, LB_SETCURSEL, 0, 0);

            /* 4: SysTreeView32 */
            HWND tv = CreateWindowExW(
                WS_EX_CLIENTEDGE, WC_TREEVIEWW, L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | TVS_HASLINES | TVS_LINESATROOT | TVS_HASBUTTONS | TVS_SHOWSELALWAYS,
                220, 170, 210, 110, hwnd, (HMENU)ID_TREEVIEW, hInst, NULL);
            HTREEITEM root1 = add_tv_item(tv, TVI_ROOT, L"Mailbox");
            HTREEITEM child1 = add_tv_item(tv, root1, L"Inbox (4)");
            add_tv_item(tv, child1, L"Priority");
            add_tv_item(tv, root1, L"Drafts");
            add_tv_item(tv, root1, L"Sent");
            HTREEITEM root2 = add_tv_item(tv, TVI_ROOT, L"Archive");
            add_tv_item(tv, root2, L"2025");
            SendMessageW(tv, TVM_EXPAND, TVE_EXPAND, (LPARAM)root1);
            SendMessageW(tv, TVM_EXPAND, TVE_EXPAND, (LPARAM)child1);
            SendMessageW(tv, TVM_SELECTITEM, TVGN_CARET, (LPARAM)child1);

            /* 5: SysTabControl32 */
            g_tab = CreateWindowExW(
                0, WC_TABCONTROLW, L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                10, 288, 420, 36, hwnd, (HMENU)ID_TAB, hInst, NULL);
            TCITEMW tci;
            ZeroMemory(&tci, sizeof(tci));
            tci.mask = TCIF_TEXT;
            tci.pszText = L"Inbox";
            SendMessageW(g_tab, TCM_INSERTITEMW, 0, (LPARAM)&tci);
            tci.pszText = L"Reviews";
            SendMessageW(g_tab, TCM_INSERTITEMW, 1, (LPARAM)&tci);
            tci.pszText = L"Settings";
            SendMessageW(g_tab, TCM_INSERTITEMW, 2, (LPARAM)&tci);

            /* 6: ComboBox */
            HWND cb = CreateWindowExW(
                0, L"ComboBox", L"",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST,
                10, 332, 160, 120, hwnd, (HMENU)ID_COMBO, hInst, NULL);
            SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"IMAP");
            SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"POP3");
            SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"Exchange");
            SendMessageW(cb, CB_SETCURSEL, 0, 0);

            /* 7: CheckBox */
            HWND chk = CreateWindowExW(
                0, L"Button", L"Auto-sync",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                180, 332, 110, 24, hwnd, (HMENU)ID_CHECK, hInst, NULL);

            /* 8: RadioButton */
            HWND rad1 = CreateWindowExW(
                0, L"Button", L"HTML",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_GROUP | BS_AUTORADIOBUTTON,
                300, 332, 90, 24, hwnd, (HMENU)ID_RADIO1, hInst, NULL);
            SendMessageW(rad1, BM_SETCHECK, BST_CHECKED, 0);

            /* 9: TrackBar */
            HWND tb = CreateWindowExW(
                0, TRACKBAR_CLASSW, L"Volume",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_AUTOTICKS,
                10, 368, 200, 30, hwnd, (HMENU)ID_TRACKBAR, hInst, NULL);
            SendMessageW(tb, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
            SendMessageW(tb, TBM_SETPOS, TRUE, 50);

            /* ProgressBar */
            HWND pb = CreateWindowExW(
                0, PROGRESS_CLASSW, L"Sync Progress",
                WS_CHILD | WS_VISIBLE,
                220, 372, 210, 20, hwnd, (HMENU)ID_PROGRESS, hInst, NULL);
            SendMessageW(pb, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
            SendMessageW(pb, PBM_SETPOS, 75, 0);

            /* 10: Review Edit */
            g_review_edit = CreateWindowExW(
                WS_EX_CLIENTEDGE, L"Edit", L"Looks good to ship!",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL,
                10, 408, 300, 56, hwnd, (HMENU)ID_REVIEW_EDIT, hInst, NULL);

            /* 11: Send Mail PushButton (opens modal MessageBox) */
            HWND btn = CreateWindowExW(
                0, L"Button", L"Send Mail",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                320, 408, 110, 30, hwnd, (HMENU)ID_BTN_SEND, hInst, NULL);

            /* StatusBar */
            g_status = CreateWindowExW(
                0, STATUSCLASSNAMEW, L"Ready",
                WS_CHILD | WS_VISIBLE,
                0, 0, 0, 0, hwnd, (HMENU)ID_STATUSBAR, hInst, NULL);
            SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)L"Connected: IMAP | 4 messages");

            g_controls[0] = g_lv;
            g_controls[1] = g_search;
            g_controls[2] = sbtn;
            g_controls[3] = lb;
            g_controls[4] = tv;
            g_controls[5] = g_tab;
            g_controls[6] = cb;
            g_controls[7] = chk;
            g_controls[8] = rad1;
            g_controls[9] = tb;
            g_controls[10] = g_review_edit;
            g_controls[11] = btn;
            g_num_controls = 12;

            SetFocus(g_lv);
            return 0;
        }
        case WM_CONTEXTMENU: {
            if ((HWND)wParam == g_lv) {
                HMENU ctx = CreatePopupMenu();
                AppendMenuW(ctx, MF_STRING, IDM_CTX_READ, L"Mark Read");
                AppendMenuW(ctx, MF_STRING, IDM_CTX_REPLY, L"Reply All");
                AppendMenuW(ctx, MF_STRING, IDM_CTX_DELETE, L"Delete");
                RECT rc;
                GetWindowRect(g_lv, &rc);
                TrackPopupMenu(ctx, TPM_LEFTALIGN | TPM_TOPALIGN, rc.left + 20, rc.top + 20, 0, hwnd, NULL);
                DestroyMenu(ctx);
                return 0;
            }
            break;
        }
        case WM_COMMAND: {
            WORD id = LOWORD(wParam);
            if (id == ID_SEARCH_BTN) {
                wchar_t q[128] = L"";
                GetWindowTextW(g_search, q, 128);
                populate_lv(g_lv, q);
                return 0;
            } else if (id == ID_BTN_SEND) {
                MessageBoxW(hwnd, L"Send this message now?", L"Confirm Send", MB_YESNO | MB_ICONQUESTION);
                SetFocus(g_lv);
                return 0;
            } else if (id == IDM_EXIT) {
                PostQuitMessage(0);
                return 0;
            }
            break;
        }
        case WM_SIZE:
            if (g_status) SendMessageW(g_status, WM_SIZE, 0, 0);
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR lpCmdLine, int nCmdShow) {
    (void)hPrev; (void)lpCmdLine;
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_WIN95_CLASSES | ICC_LISTVIEW_CLASSES | ICC_TREEVIEW_CLASSES | ICC_TAB_CLASSES | ICC_BAR_CLASSES };
    InitCommonControlsEx(&icc);

    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hInst;
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"WineComplexUITestWnd";
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(
        0, L"WineComplexUITestWnd", L"Enterprise Mail & Review Suite",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 460, 540,
        NULL, NULL, hInst, NULL);
    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_TAB) {
            HWND cur = GetFocus();
            int idx = -1;
            for (int i = 0; i < g_num_controls; i++) {
                if (g_controls[i] == cur) { idx = i; break; }
            }
            int dir = (GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1;
            int next = (idx < 0) ? 0 : (idx + dir + g_num_controls) % g_num_controls;
            SetFocus(g_controls[next]);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
