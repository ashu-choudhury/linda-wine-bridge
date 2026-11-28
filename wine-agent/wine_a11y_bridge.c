/*
 * wine_a11y_bridge.c — Win32 accessibility bridge agent running inside Wine.
 *
 * Hooks SetWinEventHook(WINEVENT_OUTOFCONTEXT), queries MSAA (oleacc.dll),
 * UI Automation (uiautomationcore.dll), and cross-process Win32/CommCtrl
 * controls (SysListView32, ListBox, SysTreeView32, SysTabControl32, ComboBox,
 * Button, TrackBar, ProgressBar, UpDown, StatusBar, Edit/RichEdit), and serves
 * newline-delimited JSON over stdio pipes (bridged to AF_UNIX .sock by
 * wine-a11y-sock) to the Linda add-on.
 */

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <ole2.h>
#include <oleacc.h>
#include <rpc.h>
#include <rpcdcep.h>
#include <uiautomation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef BRIDGE_VERSION
#define BRIDGE_VERSION "dev"
#endif

#define WM_CLIENT_CMD    (WM_USER + 101)
#define BRIDGE_WND_CLASS L"WineA11yBridgeMsgWnd"
#define BRIDGE_MUTEX_NAME L"Local\\WineA11yBridgeMutex"
#define RING_NAME        L"Local\\WineA11yRing"
#define CTRL_RING_NAME   L"Local\\WineA11yCtrlRing"
#define WM_HOOK_EVENT    (WM_USER + 200)
#define WM_CTRL_EVENT    (WM_USER + 201)
#define TIMER_NAV_CHECK  1
#define RING_SLOTS       64
#define CTRL_RING_SLOTS  16
#define CTRL_TEXT_CHARS  2048

#define EVT_MENU_SELECT 1
#define EVT_MENU_CLOSE  2
#define EVT_TYPED_CHAR  3
#define EVT_NAV_HINT    4

#define CTRL_SPEAK_TEXT    1
#define CTRL_CANCEL_SPEECH 2
#define CTRL_BRAILLE_MSG   3

#ifndef STATE_SYSTEM_SELECTED
#define STATE_SYSTEM_SELECTED     0x00000002
#endif
#ifndef STATE_SYSTEM_FOCUSED
#define STATE_SYSTEM_FOCUSED      0x00000004
#endif
#ifndef STATE_SYSTEM_CHECKED
#define STATE_SYSTEM_CHECKED      0x00000010
#endif
#ifndef STATE_SYSTEM_MIXED
#define STATE_SYSTEM_MIXED        0x00000020
#endif
#ifndef STATE_SYSTEM_EXPANDED
#define STATE_SYSTEM_EXPANDED     0x00000200
#endif
#ifndef STATE_SYSTEM_COLLAPSED
#define STATE_SYSTEM_COLLAPSED    0x00000400
#endif
#ifndef STATE_SYSTEM_FOCUSABLE
#define STATE_SYSTEM_FOCUSABLE    0x00100000
#endif

/* --- 32-bit (WoW64) CommCtrl struct layouts for cross-process queries --- */
#pragma pack(push, 4)
typedef struct {
    UINT mask;
    int iItem;
    int iSubItem;
    UINT state;
    UINT stateMask;
    DWORD pszText;
    int cchTextMax;
    int iImage;
    DWORD lParam;
    int iIndent;
    int iGroupId;
    UINT cColumns;
    DWORD puColumns;
    DWORD piColFmt;
    int iGroup;
} LVITEMW_32;

typedef struct {
    UINT mask;
    DWORD hItem;
    UINT state;
    UINT stateMask;
    DWORD pszText;
    int cchTextMax;
    int iImage;
    int iSelectedImage;
    int cChildren;
    DWORD lParam;
} TVITEMW_32;

typedef struct {
    UINT mask;
    DWORD dwState;
    DWORD dwStateMask;
    DWORD pszText;
    int cchTextMax;
    int iImage;
    DWORD lParam;
} TCITEMW_32;

typedef struct {
    UINT mask;
    int cxy;
    DWORD pszText;
    DWORD hbm;
    int cchTextMax;
    int fmt;
    DWORD lParam;
    int iImage;
    int iOrder;
    UINT type;
    DWORD pvFilter;
    UINT state;
} HDITEMW_32;
#pragma pack(pop)

typedef struct {
    DWORD kind;
    DWORD pid;
    HWND hwnd;
    UINT item;
    UINT flags;
    wchar_t text[256];
} HookRingSlot;

typedef struct {
    volatile LONG write_idx;
    HookRingSlot slots[RING_SLOTS];
} HookRingBuffer;

typedef struct {
    DWORD kind;
    DWORD pid;
    wchar_t text[CTRL_TEXT_CHARS];
} CtrlRingSlot;

typedef struct {
    volatile LONG write_idx;
    CtrlRingSlot slots[CTRL_RING_SLOTS];
} CtrlRingBuffer;

typedef struct {
    HWND hwnd;
    LONG idChild;
    ULONG_PTR itemHandle;
    LONG role;
    LONG states;
    DWORD selStart;
    DWORD selEnd;
    wchar_t name[512];
    wchar_t value[512];
} ReportedNode;

static HookRingBuffer *g_ring = NULL;
static HANDLE g_ring_map = NULL;
static CtrlRingBuffer *g_ctrl_ring = NULL;
static HANDLE g_ctrl_ring_map = NULL;

static HANDLE g_stdin_handle = INVALID_HANDLE_VALUE;
static HANDLE g_stdout_handle = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_io_lock;
static IUIAutomation *g_uia = NULL;
static volatile LONG g_running = 1;
static DWORD g_main_tid = 0;
static HWND g_msg_wnd = NULL;
static HWND g_last_focus_hwnd = NULL;
static HWND g_last_fg_hwnd = NULL;
static ReportedNode g_last_reported;

/* --- JSON string escaping (UTF-16 -> UTF-8) --- */

static void append_str(char **buf, size_t *cap, size_t *len, const char *s) {
    size_t slen = strlen(s);
    if (*len + slen + 1 > *cap) {
        size_t new_cap = (*cap == 0) ? 1024 : *cap * 2;
        while (new_cap < *len + slen + 1) new_cap *= 2;
        *buf = (char *)realloc(*buf, new_cap);
        *cap = new_cap;
    }
    memcpy(*buf + *len, s, slen);
    *len += slen;
    (*buf)[*len] = '\0';
}

static void append_json_wstr(char **buf, size_t *cap, size_t *len, const wchar_t *ws) {
    if (!ws) {
        append_str(buf, cap, len, "null");
        return;
    }
    int u8len = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
    if (u8len <= 0) {
        append_str(buf, cap, len, "\"\"");
        return;
    }
    char *u8 = (char *)malloc((size_t)u8len);
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, u8, u8len, NULL, NULL);

    append_str(buf, cap, len, "\"");
    for (int i = 0; u8[i] != '\0'; i++) {
        unsigned char c = (unsigned char)u8[i];
        char esc[8];
        if (c == '"') append_str(buf, cap, len, "\\\"");
        else if (c == '\\') append_str(buf, cap, len, "\\\\");
        else if (c == '\n') append_str(buf, cap, len, "\\n");
        else if (c == '\r') append_str(buf, cap, len, "\\r");
        else if (c == '\t') append_str(buf, cap, len, "\\t");
        else if (c < 0x20) {
            snprintf(esc, sizeof(esc), "\\u%04x", c);
            append_str(buf, cap, len, esc);
        } else {
            esc[0] = (char)c;
            esc[1] = '\0';
            append_str(buf, cap, len, esc);
        }
    }
    append_str(buf, cap, len, "\"");
    free(u8);
}

static void send_line(const char *line) {
    EnterCriticalSection(&g_io_lock);
    if (g_stdout_handle != INVALID_HANDLE_VALUE) {
        size_t total = strlen(line);
        size_t sent = 0;
        while (sent < total) {
            DWORD written = 0;
            if (!WriteFile(g_stdout_handle, line + sent, (DWORD)(total - sent), &written, NULL) || written == 0) {
                g_running = 0;
                break;
            }
            sent += (size_t)written;
        }
        if (g_running) {
            DWORD written = 0;
            WriteFile(g_stdout_handle, "\n", 1, &written, NULL);
        }
    }
    LeaveCriticalSection(&g_io_lock);
}

/* --- Cross-process remote memory helper --- */

typedef struct {
    HANDLE hProc;
    BOOL isWow64;
    void *remoteBuf;
    size_t remoteSize;
} RemoteMem;

#define RMEM_TEXT_OFF 256
#define RMEM_TEXT_CHARS 512

static BOOL rmem_open(RemoteMem *rm, DWORD pid) {
    memset(rm, 0, sizeof(*rm));
    if (!pid) return FALSE;
    rm->hProc = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!rm->hProc) return FALSE;
    IsWow64Process(rm->hProc, &rm->isWow64);
    rm->remoteSize = 4096;
    rm->remoteBuf = VirtualAllocEx(rm->hProc, NULL, rm->remoteSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!rm->remoteBuf) {
        CloseHandle(rm->hProc);
        rm->hProc = NULL;
        return FALSE;
    }
    return TRUE;
}

static void rmem_close(RemoteMem *rm) {
    if (rm->hProc) {
        if (rm->remoteBuf) VirtualFreeEx(rm->hProc, rm->remoteBuf, 0, MEM_RELEASE);
        CloseHandle(rm->hProc);
    }
    memset(rm, 0, sizeof(*rm));
}

/* --- Win32 / CommCtrl direct inspection --- */

static BOOL get_listview_col_header(HWND hwndHdr, RemoteMem *rm, int col, wchar_t *out, int outChars) {
    out[0] = L'\0';
    if (!hwndHdr || !IsWindow(hwndHdr) || !rm->remoteBuf) return FALSE;
    wchar_t *remoteText = (wchar_t *)((BYTE *)rm->remoteBuf + RMEM_TEXT_OFF);
    wchar_t zero = L'\0';
    WriteProcessMemory(rm->hProc, remoteText, &zero, sizeof(wchar_t), NULL);

    if (rm->isWow64) {
        HDITEMW_32 hdi;
        memset(&hdi, 0, sizeof(hdi));
        hdi.mask = HDI_TEXT;
        hdi.pszText = (DWORD)(ULONG_PTR)remoteText;
        hdi.cchTextMax = RMEM_TEXT_CHARS;
        WriteProcessMemory(rm->hProc, rm->remoteBuf, &hdi, sizeof(hdi), NULL);
    } else {
        HDITEMW hdi;
        memset(&hdi, 0, sizeof(hdi));
        hdi.mask = HDI_TEXT;
        hdi.pszText = remoteText;
        hdi.cchTextMax = RMEM_TEXT_CHARS;
        WriteProcessMemory(rm->hProc, rm->remoteBuf, &hdi, sizeof(hdi), NULL);
    }

    DWORD_PTR res = 0;
    if (!SendMessageTimeoutW(hwndHdr, HDM_GETITEMW, (WPARAM)col, (LPARAM)rm->remoteBuf,
                             SMTO_ABORTIFHUNG, 150, &res) || !res) {
        return FALSE;
    }
    int toRead = (outChars < RMEM_TEXT_CHARS) ? outChars : RMEM_TEXT_CHARS;
    if (ReadProcessMemory(rm->hProc, remoteText, out, (size_t)toRead * sizeof(wchar_t), NULL)) {
        out[outChars - 1] = L'\0';
        return out[0] != L'\0';
    }
    return FALSE;
}

static BOOL get_listview_subitem(HWND hwnd, RemoteMem *rm, int item, int subitem, wchar_t *out, int outChars) {
    out[0] = L'\0';
    if (!rm->remoteBuf) return FALSE;
    wchar_t *remoteText = (wchar_t *)((BYTE *)rm->remoteBuf + RMEM_TEXT_OFF);
    wchar_t zero = L'\0';
    WriteProcessMemory(rm->hProc, remoteText, &zero, sizeof(wchar_t), NULL);

    if (rm->isWow64) {
        LVITEMW_32 lvi;
        memset(&lvi, 0, sizeof(lvi));
        lvi.mask = LVIF_TEXT;
        lvi.iItem = item;
        lvi.iSubItem = subitem;
        lvi.pszText = (DWORD)(ULONG_PTR)remoteText;
        lvi.cchTextMax = RMEM_TEXT_CHARS;
        WriteProcessMemory(rm->hProc, rm->remoteBuf, &lvi, sizeof(lvi), NULL);
    } else {
        LVITEMW lvi;
        memset(&lvi, 0, sizeof(lvi));
        lvi.mask = LVIF_TEXT;
        lvi.iItem = item;
        lvi.iSubItem = subitem;
        lvi.pszText = remoteText;
        lvi.cchTextMax = RMEM_TEXT_CHARS;
        WriteProcessMemory(rm->hProc, rm->remoteBuf, &lvi, sizeof(lvi), NULL);
    }

    DWORD_PTR res = 0;
    SendMessageTimeoutW(hwnd, LVM_GETITEMTEXTW, (WPARAM)item, (LPARAM)rm->remoteBuf,
                        SMTO_ABORTIFHUNG, 150, &res);
    int toRead = (outChars < RMEM_TEXT_CHARS) ? outChars : RMEM_TEXT_CHARS;
    if (ReadProcessMemory(rm->hProc, remoteText, out, (size_t)toRead * sizeof(wchar_t), NULL)) {
        out[outChars - 1] = L'\0';
        return out[0] != L'\0';
    }
    return FALSE;
}

static void append_wbuf(wchar_t *dst, size_t dstChars, const wchar_t *src) {
    size_t cur = wcslen(dst);
    size_t slen = wcslen(src);
    if (cur + slen + 1 >= dstChars) {
        if (cur + 1 >= dstChars) return;
        slen = dstChars - cur - 1;
    }
    wmemcpy(dst + cur, src, slen);
    dst[cur + slen] = L'\0';
}

static BOOL query_listview_item(HWND hwnd, DWORD pid, int idx,
                                wchar_t *nameOut, size_t nameChars,
                                wchar_t *valOut, size_t valChars,
                                LONG *roleOut, LONG *stateOut,
                                int *posIdx, int *posTotal) {
    DWORD_PTR count = 0;
    SendMessageTimeoutW(hwnd, LVM_GETITEMCOUNT, 0, 0, SMTO_ABORTIFHUNG, 150, &count);
    if (idx < 0 || (DWORD_PTR)idx >= count) return FALSE;

    *roleOut = ROLE_SYSTEM_LISTITEM;
    *posIdx = idx + 1;
    *posTotal = (int)count;

    DWORD_PTR istate = 0;
    SendMessageTimeoutW(hwnd, LVM_GETITEMSTATE, (WPARAM)idx,
                        LVIS_SELECTED | LVIS_FOCUSED | LVIS_STATEIMAGEMASK,
                        SMTO_ABORTIFHUNG, 150, &istate);
    LONG st = STATE_SYSTEM_FOCUSABLE;
    if (istate & LVIS_SELECTED) st |= STATE_SYSTEM_SELECTED;
    if (istate & LVIS_FOCUSED) st |= STATE_SYSTEM_FOCUSED;

    DWORD_PTR exStyle = 0;
    SendMessageTimeoutW(hwnd, LVM_GETEXTENDEDLISTVIEWSTYLE, 0, 0, SMTO_ABORTIFHUNG, 150, &exStyle);
    if (exStyle & LVS_EX_CHECKBOXES) {
        UINT chk = ((UINT)istate & LVIS_STATEIMAGEMASK) >> 12;
        if (chk == 2) st |= STATE_SYSTEM_CHECKED;
    }
    *stateOut = st;

    RemoteMem rm;
    if (!rmem_open(&rm, pid)) return FALSE;

    get_listview_subitem(hwnd, &rm, idx, 0, nameOut, (int)nameChars);

    HWND hwndHdr = NULL;
    DWORD_PTR hdrRes = 0;
    if (SendMessageTimeoutW(hwnd, LVM_GETHEADER, 0, 0, SMTO_ABORTIFHUNG, 150, &hdrRes)) {
        hwndHdr = (HWND)(ULONG_PTR)hdrRes;
    }
    int ncols = 1;
    if (hwndHdr && IsWindow(hwndHdr)) {
        DWORD_PTR hc = 0;
        if (SendMessageTimeoutW(hwndHdr, HDM_GETITEMCOUNT, 0, 0, SMTO_ABORTIFHUNG, 150, &hc) && hc > 1) {
            ncols = (int)(hc > 12 ? 12 : hc);
        }
    }

    valOut[0] = L'\0';
    for (int col = 1; col < ncols; col++) {
        wchar_t cell[256] = L"";
        if (!get_listview_subitem(hwnd, &rm, idx, col, cell, 256) || !cell[0]) continue;
        if (valOut[0]) append_wbuf(valOut, valChars, L", ");
        wchar_t colName[128] = L"";
        if (hwndHdr && get_listview_col_header(hwndHdr, &rm, col, colName, 128) && colName[0]) {
            append_wbuf(valOut, valChars, colName);
            append_wbuf(valOut, valChars, L": ");
        }
        append_wbuf(valOut, valChars, cell);
    }

    rmem_close(&rm);
    return TRUE;
}

static BOOL query_listbox_item(HWND hwnd, int idx,
                               wchar_t *nameOut, size_t nameChars,
                               LONG *roleOut, LONG *stateOut,
                               int *posIdx, int *posTotal) {
    DWORD_PTR count = 0;
    SendMessageTimeoutW(hwnd, LB_GETCOUNT, 0, 0, SMTO_ABORTIFHUNG, 150, &count);
    if (idx < 0 || (DWORD_PTR)idx >= count) return FALSE;

    *roleOut = ROLE_SYSTEM_LISTITEM;
    *posIdx = idx + 1;
    *posTotal = (int)count;

    LONG st = STATE_SYSTEM_FOCUSABLE;
    DWORD_PTR sel = 0;
    SendMessageTimeoutW(hwnd, LB_GETSEL, (WPARAM)idx, 0, SMTO_ABORTIFHUNG, 150, &sel);
    DWORD_PTR cur = (DWORD_PTR)-1;
    SendMessageTimeoutW(hwnd, LB_GETCURSEL, 0, 0, SMTO_ABORTIFHUNG, 150, &cur);
    if ((int)sel > 0 || (int)cur == idx) st |= STATE_SYSTEM_SELECTED | STATE_SYSTEM_FOCUSED;
    *stateOut = st;

    nameOut[0] = L'\0';
    LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    BOOL isOwnerDrawNoStr = ((style & (LBS_OWNERDRAWFIXED | LBS_OWNERDRAWVARIABLE)) != 0) &&
                            ((style & LBS_HASSTRINGS) == 0);
    if (!isOwnerDrawNoStr) {
        if (IsWindowUnicode(hwnd)) {
            DWORD_PTR tlen = 0;
            SendMessageTimeoutW(hwnd, LB_GETTEXTLEN, (WPARAM)idx, 0, SMTO_ABORTIFHUNG, 150, &tlen);
            if (tlen > 0 && tlen < nameChars) {
                SendMessageTimeoutW(hwnd, LB_GETTEXT, (WPARAM)idx, (LPARAM)nameOut, SMTO_ABORTIFHUNG, 150, &tlen);
                nameOut[nameChars - 1] = L'\0';
            }
        } else {
            DWORD_PTR tlen = 0;
            SendMessageTimeoutA(hwnd, LB_GETTEXTLEN, (WPARAM)idx, 0, SMTO_ABORTIFHUNG, 150, &tlen);
            if (tlen > 0 && tlen < 512) {
                char abuf[512];
                abuf[0] = '\0';
                SendMessageTimeoutA(hwnd, LB_GETTEXT, (WPARAM)idx, (LPARAM)abuf, SMTO_ABORTIFHUNG, 150, &tlen);
                abuf[511] = '\0';
                MultiByteToWideChar(CP_ACP, 0, abuf, -1, nameOut, (int)nameChars);
                nameOut[nameChars - 1] = L'\0';
            }
        }
    }
    return TRUE;
}

static BOOL query_tab_item(HWND hwnd, DWORD pid, int idx,
                           wchar_t *nameOut, size_t nameChars,
                           LONG *roleOut, LONG *stateOut,
                           int *posIdx, int *posTotal) {
    DWORD_PTR count = 0;
    SendMessageTimeoutW(hwnd, TCM_GETITEMCOUNT, 0, 0, SMTO_ABORTIFHUNG, 150, &count);
    if (idx < 0 || (DWORD_PTR)idx >= count) return FALSE;

    *roleOut = ROLE_SYSTEM_PAGETAB;
    *posIdx = idx + 1;
    *posTotal = (int)count;

    DWORD_PTR cur = (DWORD_PTR)-1;
    SendMessageTimeoutW(hwnd, TCM_GETCURSEL, 0, 0, SMTO_ABORTIFHUNG, 150, &cur);
    *stateOut = STATE_SYSTEM_FOCUSABLE | (((int)cur == idx) ? (STATE_SYSTEM_SELECTED | STATE_SYSTEM_FOCUSED) : 0);

    RemoteMem rm;
    if (!rmem_open(&rm, pid)) return FALSE;
    wchar_t *remoteText = (wchar_t *)((BYTE *)rm.remoteBuf + RMEM_TEXT_OFF);
    wchar_t zero = L'\0';
    WriteProcessMemory(rm.hProc, remoteText, &zero, sizeof(wchar_t), NULL);

    if (rm.isWow64) {
        TCITEMW_32 tci;
        memset(&tci, 0, sizeof(tci));
        tci.mask = TCIF_TEXT;
        tci.pszText = (DWORD)(ULONG_PTR)remoteText;
        tci.cchTextMax = RMEM_TEXT_CHARS;
        WriteProcessMemory(rm.hProc, rm.remoteBuf, &tci, sizeof(tci), NULL);
    } else {
        TCITEMW tci;
        memset(&tci, 0, sizeof(tci));
        tci.mask = TCIF_TEXT;
        tci.pszText = remoteText;
        tci.cchTextMax = RMEM_TEXT_CHARS;
        WriteProcessMemory(rm.hProc, rm.remoteBuf, &tci, sizeof(tci), NULL);
    }

    DWORD_PTR res = 0;
    SendMessageTimeoutW(hwnd, TCM_GETITEMW, (WPARAM)idx, (LPARAM)rm.remoteBuf, SMTO_ABORTIFHUNG, 150, &res);
    int toRead = ((int)nameChars < RMEM_TEXT_CHARS) ? (int)nameChars : RMEM_TEXT_CHARS;
    if (ReadProcessMemory(rm.hProc, remoteText, nameOut, (size_t)toRead * sizeof(wchar_t), NULL)) {
        nameOut[nameChars - 1] = L'\0';
    } else {
        nameOut[0] = L'\0';
    }
    rmem_close(&rm);
    return TRUE;
}

static BOOL query_treeview_item(HWND hwnd, DWORD pid, HTREEITEM hItem,
                                wchar_t *nameOut, size_t nameChars,
                                LONG *roleOut, LONG *stateOut,
                                int *posIdx, int *posTotal, int *levelOut) {
    if (!hItem) return FALSE;
    *roleOut = ROLE_SYSTEM_OUTLINEITEM;

    RemoteMem rm;
    if (!rmem_open(&rm, pid)) return FALSE;
    wchar_t *remoteText = (wchar_t *)((BYTE *)rm.remoteBuf + RMEM_TEXT_OFF);
    wchar_t zero = L'\0';
    WriteProcessMemory(rm.hProc, remoteText, &zero, sizeof(wchar_t), NULL);

    UINT itemState = 0;
    int cChildren = 0;

    if (rm.isWow64) {
        TVITEMW_32 tvi;
        memset(&tvi, 0, sizeof(tvi));
        tvi.mask = TVIF_TEXT | TVIF_STATE | TVIF_CHILDREN | TVIF_HANDLE;
        tvi.hItem = (DWORD)(ULONG_PTR)hItem;
        tvi.stateMask = TVIS_EXPANDED | TVIS_SELECTED;
        tvi.pszText = (DWORD)(ULONG_PTR)remoteText;
        tvi.cchTextMax = RMEM_TEXT_CHARS;
        WriteProcessMemory(rm.hProc, rm.remoteBuf, &tvi, sizeof(tvi), NULL);
        DWORD_PTR res = 0;
        if (SendMessageTimeoutW(hwnd, TVM_GETITEMW, 0, (LPARAM)rm.remoteBuf, SMTO_ABORTIFHUNG, 150, &res) && res) {
            ReadProcessMemory(rm.hProc, rm.remoteBuf, &tvi, sizeof(tvi), NULL);
            itemState = tvi.state;
            cChildren = tvi.cChildren;
        }
    } else {
        TVITEMW tvi;
        memset(&tvi, 0, sizeof(tvi));
        tvi.mask = TVIF_TEXT | TVIF_STATE | TVIF_CHILDREN | TVIF_HANDLE;
        tvi.hItem = hItem;
        tvi.stateMask = TVIS_EXPANDED | TVIS_SELECTED;
        tvi.pszText = remoteText;
        tvi.cchTextMax = RMEM_TEXT_CHARS;
        WriteProcessMemory(rm.hProc, rm.remoteBuf, &tvi, sizeof(tvi), NULL);
        DWORD_PTR res = 0;
        if (SendMessageTimeoutW(hwnd, TVM_GETITEMW, 0, (LPARAM)rm.remoteBuf, SMTO_ABORTIFHUNG, 150, &res) && res) {
            ReadProcessMemory(rm.hProc, rm.remoteBuf, &tvi, sizeof(tvi), NULL);
            itemState = tvi.state;
            cChildren = tvi.cChildren;
        }
    }

    int toRead = ((int)nameChars < RMEM_TEXT_CHARS) ? (int)nameChars : RMEM_TEXT_CHARS;
    if (ReadProcessMemory(rm.hProc, remoteText, nameOut, (size_t)toRead * sizeof(wchar_t), NULL)) {
        nameOut[nameChars - 1] = L'\0';
    } else {
        nameOut[0] = L'\0';
    }
    rmem_close(&rm);

    LONG st = STATE_SYSTEM_FOCUSABLE;
    if (itemState & TVIS_SELECTED) st |= STATE_SYSTEM_SELECTED | STATE_SYSTEM_FOCUSED;
    if (cChildren > 0) {
        st |= (itemState & TVIS_EXPANDED) ? STATE_SYSTEM_EXPANDED : STATE_SYSTEM_COLLAPSED;
    }
    *stateOut = st;

    /* Compute tree level (1-based) and sibling index/count */
    int lvl = 1;
    HTREEITEM p = hItem;
    for (int guard = 0; guard < 32; guard++) {
        DWORD_PTR parentRes = 0;
        if (!SendMessageTimeoutW(hwnd, TVM_GETNEXTITEM, TVGN_PARENT, (LPARAM)p, SMTO_ABORTIFHUNG, 100, &parentRes) || !parentRes) {
            break;
        }
        p = (HTREEITEM)parentRes;
        lvl++;
    }
    *levelOut = lvl;

    int prevCount = 0;
    HTREEITEM sib = hItem;
    for (int guard = 0; guard < 200; guard++) {
        DWORD_PTR r = 0;
        if (!SendMessageTimeoutW(hwnd, TVM_GETNEXTITEM, TVGN_PREVIOUS, (LPARAM)sib, SMTO_ABORTIFHUNG, 100, &r) || !r) break;
        sib = (HTREEITEM)r;
        prevCount++;
    }
    int nextCount = 0;
    sib = hItem;
    for (int guard = 0; guard < 200; guard++) {
        DWORD_PTR r = 0;
        if (!SendMessageTimeoutW(hwnd, TVM_GETNEXTITEM, TVGN_NEXT, (LPARAM)sib, SMTO_ABORTIFHUNG, 100, &r) || !r) break;
        sib = (HTREEITEM)r;
        nextCount++;
    }
    *posIdx = prevCount + 1;
    *posTotal = prevCount + 1 + nextCount;
    return TRUE;
}

static wchar_t *read_edit_text(HWND hwnd, DWORD *sel_start, DWORD *sel_end) {
    *sel_start = 0;
    *sel_end = 0;
    DWORD_PTR res = 0;
    SendMessageTimeoutW(hwnd, EM_GETSEL, (WPARAM)sel_start, (LPARAM)sel_end,
                        SMTO_ABORTIFHUNG, 150, &res);
    DWORD_PTR len = 0;
    if (!SendMessageTimeoutW(hwnd, WM_GETTEXTLENGTH, 0, 0, SMTO_ABORTIFHUNG, 150, &len)) {
        return NULL;
    }
    if (len > 65535) len = 65535;
    wchar_t *text = (wchar_t *)malloc(((size_t)len + 2) * sizeof(wchar_t));
    if (!text) return NULL;
    text[0] = L'\0';
    DWORD_PTR copied = 0;
    SendMessageTimeoutW(hwnd, WM_GETTEXT, (WPARAM)(len + 1), (LPARAM)text,
                        SMTO_ABORTIFHUNG, 200, &copied);
    return text;
}

static void serialize_node_full(HWND hwnd, LONG idObject, LONG idChild,
                                ULONG_PTR itemHandle, IAccessible *ev_ia,
                                char **buf, size_t *cap, size_t *len,
                                ReportedNode *outInfo) {
    if (!hwnd || !IsWindow(hwnd)) {
        append_str(buf, cap, len, "null");
        return;
    }

    wchar_t cls[128] = L"";
    GetClassNameW(hwnd, cls, 128);

    wchar_t wtext[512] = L"";
    if (idChild == CHILDID_SELF && itemHandle == 0) {
        GetWindowTextW(hwnd, wtext, 512);
        if (_wcsicmp(cls, L"Static") == 0) {
            LONG st = GetWindowLongW(hwnd, GWL_STYLE) & SS_TYPEMASK;
            if (st == SS_ICON || st == SS_BITMAP || wtext[0] == 0xFFFF) {
                wtext[0] = L'\0';
            }
        }
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);

    RECT rc = {0, 0, 0, 0};
    GetWindowRect(hwnd, &rc);

    BSTR accName = NULL;
    BSTR accVal = NULL;
    BSTR accDesc = NULL;
    LONG accRole = 0;
    LONG accState = 0;
    LONG accChildren = 0;

    IAccessible *ia = ev_ia;
    BOOL release_ia = FALSE;
    if (!ia) {
        HRESULT hrIa = AccessibleObjectFromWindow(
            hwnd, (DWORD)(idObject != 0 ? idObject : OBJID_CLIENT),
            &IID_IAccessible, (void **)&ia);
        if (SUCCEEDED(hrIa) && ia) {
            release_ia = TRUE;
        } else {
            ia = NULL;
        }
    }

    VARIANT varChild;
    VariantInit(&varChild);
    if (ia) {
        varChild.vt = VT_I4;
        varChild.lVal = idChild;
        IAccessible_get_accName(ia, varChild, &accName);
        IAccessible_get_accValue(ia, varChild, &accVal);
        IAccessible_get_accDescription(ia, varChild, &accDesc);
        VARIANT vRole, vState;
        VariantInit(&vRole);
        VariantInit(&vState);
        if (SUCCEEDED(IAccessible_get_accRole(ia, varChild, &vRole)) && vRole.vt == VT_I4) {
            accRole = vRole.lVal;
        }
        if (SUCCEEDED(IAccessible_get_accState(ia, varChild, &vState)) && vState.vt == VT_I4) {
            accState = vState.lVal;
        }
        if (idChild == CHILDID_SELF) {
            IAccessible_get_accChildCount(ia, &accChildren);
        }
        VariantClear(&vRole);
        VariantClear(&vState);
        if (release_ia) IAccessible_Release(ia);
    }

    /* Direct Win32 / CommCtrl enrichment */
    wchar_t ccName[512] = L"";
    wchar_t ccVal[1024] = L"";
    BOOL haveCCName = FALSE;
    BOOL haveCCVal = FALSE;
    int posIdx = 0, posTotal = 0, posLevel = 0;

    if (_wcsicmp(cls, L"SysListView32") == 0 && idChild > 0) {
        LONG r = 0, s = 0;
        if (query_listview_item(hwnd, pid, (int)(idChild - 1), ccName, 512, ccVal, 1024,
                                &r, &s, &posIdx, &posTotal)) {
            haveCCName = TRUE;
            if (ccVal[0]) haveCCVal = TRUE;
            accRole = r;
            accState = s;
        }
    } else if ((_wcsicmp(cls, L"ListBox") == 0 || _wcsicmp(cls, L"ComboLBox") == 0) && idChild > 0) {
        LONG r = 0, s = 0;
        if (query_listbox_item(hwnd, (int)(idChild - 1), ccName, 512, &r, &s, &posIdx, &posTotal)) {
            if (ccName[0]) haveCCName = TRUE;
            accRole = r;
            accState = s;
        }
    } else if (_wcsicmp(cls, L"SysTabControl32") == 0 && idChild > 0) {
        LONG r = 0, s = 0;
        if (query_tab_item(hwnd, pid, (int)(idChild - 1), ccName, 512, &r, &s, &posIdx, &posTotal)) {
            haveCCName = TRUE;
            accRole = r;
            accState = s;
        }
    } else if (_wcsicmp(cls, L"SysTreeView32") == 0 && (itemHandle != 0 || idChild > 0)) {
        HTREEITEM hItem = itemHandle ? (HTREEITEM)itemHandle : (HTREEITEM)(ULONG_PTR)idChild;
        LONG r = 0, s = 0;
        if (query_treeview_item(hwnd, pid, hItem, ccName, 512, &r, &s, &posIdx, &posTotal, &posLevel)) {
            haveCCName = TRUE;
            accRole = r;
            accState = s;
        }
    } else if (_wcsicmp(cls, L"ComboBox") == 0 && idChild == CHILDID_SELF) {
        DWORD_PTR count = 0, cur = (DWORD_PTR)-1, dropped = 0;
        SendMessageTimeoutW(hwnd, CB_GETCOUNT, 0, 0, SMTO_ABORTIFHUNG, 150, &count);
        SendMessageTimeoutW(hwnd, CB_GETCURSEL, 0, 0, SMTO_ABORTIFHUNG, 150, &cur);
        SendMessageTimeoutW(hwnd, CB_GETDROPPEDSTATE, 0, 0, SMTO_ABORTIFHUNG, 150, &dropped);
        accRole = ROLE_SYSTEM_COMBOBOX;
        accState |= STATE_SYSTEM_FOCUSABLE;
        accState |= dropped ? STATE_SYSTEM_EXPANDED : STATE_SYSTEM_COLLAPSED;
        if ((int)cur >= 0 && (DWORD_PTR)cur < count) {
            posIdx = (int)cur + 1;
            posTotal = (int)count;
            LONG cstyle = GetWindowLongW(hwnd, GWL_STYLE);
            BOOL cOwnerDrawNoStr = ((cstyle & (CBS_OWNERDRAWFIXED | CBS_OWNERDRAWVARIABLE)) != 0) &&
                                   ((cstyle & CBS_HASSTRINGS) == 0);
            if (!cOwnerDrawNoStr) {
                if (IsWindowUnicode(hwnd)) {
                    DWORD_PTR tlen = 0;
                    SendMessageTimeoutW(hwnd, CB_GETLBTEXTLEN, cur, 0, SMTO_ABORTIFHUNG, 150, &tlen);
                    if (tlen > 0 && tlen < 1024) {
                        SendMessageTimeoutW(hwnd, CB_GETLBTEXT, cur, (LPARAM)ccVal, SMTO_ABORTIFHUNG, 150, &tlen);
                        ccVal[1023] = L'\0';
                        haveCCVal = TRUE;
                    }
                } else {
                    DWORD_PTR tlen = 0;
                    SendMessageTimeoutA(hwnd, CB_GETLBTEXTLEN, cur, 0, SMTO_ABORTIFHUNG, 150, &tlen);
                    if (tlen > 0 && tlen < 512) {
                        char abuf[512];
                        abuf[0] = '\0';
                        SendMessageTimeoutA(hwnd, CB_GETLBTEXT, cur, (LPARAM)abuf, SMTO_ABORTIFHUNG, 150, &tlen);
                        abuf[511] = '\0';
                        MultiByteToWideChar(CP_ACP, 0, abuf, -1, ccVal, 1024);
                        ccVal[1023] = L'\0';
                        haveCCVal = TRUE;
                    }
                }
            }
        }
    } else if (_wcsicmp(cls, L"Button") == 0 && idChild == CHILDID_SELF) {
        LONG style = GetWindowLongW(hwnd, GWL_STYLE) & BS_TYPEMASK;
        DWORD_PTR chk = 0;
        if (style == BS_CHECKBOX || style == BS_AUTOCHECKBOX || style == BS_3STATE || style == BS_AUTO3STATE) {
            accRole = ROLE_SYSTEM_CHECKBUTTON;
            SendMessageTimeoutW(hwnd, BM_GETCHECK, 0, 0, SMTO_ABORTIFHUNG, 150, &chk);
            if (chk == BST_CHECKED) accState |= STATE_SYSTEM_CHECKED;
            else if (chk == BST_INDETERMINATE) accState |= STATE_SYSTEM_MIXED;
            else accState &= ~STATE_SYSTEM_CHECKED;
        } else if (style == BS_RADIOBUTTON || style == BS_AUTORADIOBUTTON) {
            accRole = ROLE_SYSTEM_RADIOBUTTON;
            SendMessageTimeoutW(hwnd, BM_GETCHECK, 0, 0, SMTO_ABORTIFHUNG, 150, &chk);
            if (chk == BST_CHECKED) accState |= STATE_SYSTEM_CHECKED;
            else accState &= ~STATE_SYSTEM_CHECKED;
        } else if (style == BS_GROUPBOX) {
            accRole = ROLE_SYSTEM_GROUPING;
        } else {
            accRole = ROLE_SYSTEM_PUSHBUTTON;
        }
        accState |= STATE_SYSTEM_FOCUSABLE;
    } else if (_wcsicmp(cls, L"msctls_trackbar32") == 0 && idChild == CHILDID_SELF) {
        DWORD_PTR pos = 0;
        SendMessageTimeoutW(hwnd, TBM_GETPOS, 0, 0, SMTO_ABORTIFHUNG, 150, &pos);
        swprintf(ccVal, 1024, L"%ld", (long)pos);
        haveCCVal = TRUE;
        accRole = ROLE_SYSTEM_SLIDER;
        accState |= STATE_SYSTEM_FOCUSABLE;
    } else if (_wcsicmp(cls, L"msctls_progress32") == 0 && idChild == CHILDID_SELF) {
        DWORD_PTR pos = 0, rmin = 0, rmax = 100;
        SendMessageTimeoutW(hwnd, PBM_GETPOS, 0, 0, SMTO_ABORTIFHUNG, 150, &pos);
        SendMessageTimeoutW(hwnd, PBM_GETRANGE, TRUE, 0, SMTO_ABORTIFHUNG, 150, &rmin);
        SendMessageTimeoutW(hwnd, PBM_GETRANGE, FALSE, 0, SMTO_ABORTIFHUNG, 150, &rmax);
        long span = (long)rmax - (long)rmin;
        long pct = (span > 0) ? (((long)pos - (long)rmin) * 100 / span) : (long)pos;
        swprintf(ccVal, 1024, L"%ld%%", pct);
        haveCCVal = TRUE;
        accRole = ROLE_SYSTEM_PROGRESSBAR;
    } else if (_wcsicmp(cls, L"msctls_updown32") == 0 && idChild == CHILDID_SELF) {
        DWORD_PTR pos = 0;
        SendMessageTimeoutW(hwnd, UDM_GETPOS32, 0, 0, SMTO_ABORTIFHUNG, 150, &pos);
        swprintf(ccVal, 1024, L"%ld", (long)pos);
        haveCCVal = TRUE;
        accRole = ROLE_SYSTEM_SPINBUTTON;
        accState |= STATE_SYSTEM_FOCUSABLE;
    } else if (_wcsicmp(cls, L"msctls_statusbar32") == 0 && idChild == CHILDID_SELF) {
        accRole = ROLE_SYSTEM_STATUSBAR;
        DWORD_PTR parts = 0;
        SendMessageTimeoutW(hwnd, SB_GETPARTS, 0, 0, SMTO_ABORTIFHUNG, 150, &parts);
        int nparts = (int)(parts > 16 ? 16 : parts);
        if (nparts <= 0) nparts = 1;
        RemoteMem rm;
        if (rmem_open(&rm, pid)) {
            ccVal[0] = L'\0';
            for (int i = 0; i < nparts; i++) {
                wchar_t zero = L'\0';
                WriteProcessMemory(rm.hProc, rm.remoteBuf, &zero, sizeof(wchar_t), NULL);
                DWORD_PTR res = 0;
                SendMessageTimeoutW(hwnd, SB_GETTEXTW, (WPARAM)i, (LPARAM)rm.remoteBuf,
                                    SMTO_ABORTIFHUNG, 150, &res);
                wchar_t part[256] = L"";
                ReadProcessMemory(rm.hProc, rm.remoteBuf, part, sizeof(part) - sizeof(wchar_t), NULL);
                part[255] = L'\0';
                if (part[0]) {
                    if (ccVal[0]) append_wbuf(ccVal, 1024, L" | ");
                    append_wbuf(ccVal, 1024, part);
                }
            }
            if (ccVal[0]) haveCCVal = TRUE;
            rmem_close(&rm);
        }
    } else if (_wcsicmp(cls, L"SysLink") == 0 && idChild == CHILDID_SELF) {
        accRole = ROLE_SYSTEM_LINK;
        accState |= STATE_SYSTEM_FOCUSABLE;
    }

    /* UIA fallback for custom / modern UI controls (WPF, WinUI, .NET, Electron) */
    BSTR uiaName = NULL;
    BSTR uiaVal = NULL;
    CONTROLTYPEID uiaType = 0;
    if (g_uia && idChild == CHILDID_SELF && !haveCCName &&
        ((!accName && !wtext[0]) || accRole == 0 || accRole == ROLE_SYSTEM_CLIENT)) {
        IUIAutomationElement *elem = NULL;
        IUIAutomationElement *focused = NULL;
        if (SUCCEEDED(IUIAutomation_GetFocusedElement(g_uia, &focused)) && focused) {
            UIA_HWND fhwnd = NULL;
            if (SUCCEEDED(IUIAutomationElement_get_CurrentNativeWindowHandle(focused, &fhwnd)) &&
                (HWND)fhwnd == hwnd) {
                elem = focused;
                focused = NULL;
            } else {
                IUIAutomationElement_Release(focused);
            }
        }
        if (!elem) {
            if (FAILED(IUIAutomation_ElementFromHandle(g_uia, (UIA_HWND)hwnd, &elem))) {
                elem = NULL;
            }
        }
        if (elem) {
            if (!accName && !wtext[0]) {
                IUIAutomationElement_get_CurrentName(elem, &uiaName);
            }
            if (accRole == 0 || accRole == ROLE_SYSTEM_CLIENT) {
                IUIAutomationElement_get_CurrentControlType(elem, &uiaType);
            }
            if (!accVal && !haveCCVal) {
                VARIANT vVal;
                VariantInit(&vVal);
                if (SUCCEEDED(IUIAutomationElement_GetCurrentPropertyValue(elem, UIA_ValueValuePropertyId, &vVal)) &&
                    vVal.vt == VT_BSTR && vVal.bstrVal) {
                    uiaVal = SysAllocString(vVal.bstrVal);
                }
                VariantClear(&vVal);
            }
            IUIAutomationElement_Release(elem);
        }
    }

    wchar_t *editText = NULL;
    DWORD selStart = 0, selEnd = 0;
    if (idChild == CHILDID_SELF &&
        (_wcsicmp(cls, L"Edit") == 0 || _wcsicmp(cls, L"RichEdit20W") == 0 ||
         _wcsicmp(cls, L"RichEdit20A") == 0 || _wcsicmp(cls, L"RICHEDIT50W") == 0 ||
         _wcsicmp(cls, L"RICHEDIT50A") == 0 || _wcsicmp(cls, L"RichEdit60W") == 0)) {
        editText = read_edit_text(hwnd, &selStart, &selEnd);
    }

    const wchar_t *bestName = haveCCName ? ccName
                            : (accName ? accName : (uiaName ? uiaName : (wtext[0] ? wtext : NULL)));
    const wchar_t *bestVal = editText ? editText
                           : (haveCCVal ? ccVal : (accVal ? accVal : uiaVal));

    wchar_t dlgDesc[512] = L"";
    if (!accDesc && idChild == CHILDID_SELF && _wcsicmp(cls, L"#32770") == 0) {
        HWND ch = GetWindow(hwnd, GW_CHILD);
        while (ch) {
            if (IsWindowVisible(ch)) {
                wchar_t ccls[64] = L"";
                GetClassNameW(ch, ccls, 64);
                if (_wcsicmp(ccls, L"Static") == 0) {
                    LONG sst = GetWindowLongW(ch, GWL_STYLE) & SS_TYPEMASK;
                    if (sst != SS_ICON && sst != SS_BITMAP) {
                        wchar_t stxt[256] = L"";
                        GetWindowTextW(ch, stxt, 256);
                        if (stxt[0] && stxt[0] != 0xFFFF) {
                            if (dlgDesc[0]) append_wbuf(dlgDesc, 512, L" ");
                            append_wbuf(dlgDesc, 512, stxt);
                        }
                    }
                }
            }
            ch = GetWindow(ch, GW_HWNDNEXT);
        }
    }
    const wchar_t *bestDesc = accDesc ? accDesc : (dlgDesc[0] ? dlgDesc : NULL);

    int directChildren = 0;
    if (idChild == CHILDID_SELF && itemHandle == 0) {
        HWND ch = GetWindow(hwnd, GW_CHILD);
        while (ch) {
            directChildren++;
            ch = GetWindow(ch, GW_HWNDNEXT);
        }
    }

    if (outInfo) {
        outInfo->hwnd = hwnd;
        outInfo->idChild = idChild;
        outInfo->itemHandle = itemHandle;
        outInfo->role = accRole;
        outInfo->states = accState;
        outInfo->selStart = selStart;
        outInfo->selEnd = selEnd;
        if (bestName) wcsncpy(outInfo->name, bestName, 511);
        else outInfo->name[0] = L'\0';
        outInfo->name[511] = L'\0';
        if (bestVal) wcsncpy(outInfo->value, bestVal, 511);
        else outInfo->value[0] = L'\0';
        outInfo->value[511] = L'\0';
    }

    char tmp[320];
    snprintf(tmp, sizeof(tmp),
             "{\"hwnd\":\"0x%llx\",\"pid\":%lu,\"idChild\":%ld,\"itemHandle\":\"0x%llx\",\"className\":",
             (unsigned long long)(ULONG_PTR)hwnd, pid, idChild, (unsigned long long)itemHandle);
    append_str(buf, cap, len, tmp);
    append_json_wstr(buf, cap, len, cls);

    append_str(buf, cap, len, ",\"name\":");
    append_json_wstr(buf, cap, len, bestName);

    append_str(buf, cap, len, ",\"value\":");
    append_json_wstr(buf, cap, len, bestVal);

    append_str(buf, cap, len, ",\"description\":");
    append_json_wstr(buf, cap, len, bestDesc);

    snprintf(tmp, sizeof(tmp),
             ",\"role\":%ld,\"states\":%ld,\"uiaControlType\":%d,"
             "\"pos\":[%d,%d,%d],"
             "\"caret\":[%lu,%lu],"
             "\"rect\":[%ld,%ld,%ld,%ld],\"childCount\":%d,\"accChildCount\":%ld}",
             accRole, accState, (int)uiaType,
             posIdx, posTotal, posLevel,
             selStart, selEnd,
             rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
             directChildren, accChildren);
    append_str(buf, cap, len, tmp);

    if (editText) free(editText);
    if (accName) SysFreeString(accName);
    if (accVal) SysFreeString(accVal);
    if (accDesc) SysFreeString(accDesc);
    if (uiaName) SysFreeString(uiaName);
    if (uiaVal) SysFreeString(uiaVal);
}

static void serialize_node(HWND hwnd, LONG idObject, LONG idChild,
                           char **buf, size_t *cap, size_t *len) {
    serialize_node_full(hwnd, idObject, idChild, 0, NULL, buf, cap, len, NULL);
}

/* --- Resolve effective focused control + child item --- */

static void resolve_effective_focus(HWND *outHwnd, LONG *outChild, ULONG_PTR *outHtree) {
    *outHwnd = NULL;
    *outChild = CHILDID_SELF;
    *outHtree = 0;

    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindow(fg)) fg = g_last_fg_hwnd;
    HWND target = NULL;
    if (fg && IsWindow(fg)) {
        wchar_t fg_cls[64] = L"";
        GetClassNameW(fg, fg_cls, 64);
        if (wcscmp(fg_cls, L"#32769") != 0) {
            DWORD tid = GetWindowThreadProcessId(fg, NULL);
            GUITHREADINFO gti;
            memset(&gti, 0, sizeof(gti));
            gti.cbSize = sizeof(gti);
            if (GetGUIThreadInfo(tid, &gti) && gti.hwndFocus) {
                target = gti.hwndFocus;
            } else {
                target = fg;
            }
        }
    }
    if ((!target || !IsWindow(target)) && g_last_focus_hwnd && IsWindow(g_last_focus_hwnd)) {
        target = g_last_focus_hwnd;
    }
    if (!target) target = fg;
    if (!target || !IsWindow(target)) return;

    *outHwnd = target;
    wchar_t cls[128] = L"";
    GetClassNameW(target, cls, 128);

    if (_wcsicmp(cls, L"SysListView32") == 0) {
        DWORD_PTR idx = (DWORD_PTR)-1;
        SendMessageTimeoutW(target, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_FOCUSED, SMTO_ABORTIFHUNG, 100, &idx);
        if ((int)idx < 0) {
            SendMessageTimeoutW(target, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_SELECTED, SMTO_ABORTIFHUNG, 100, &idx);
        }
        if ((int)idx >= 0) *outChild = (LONG)idx + 1;
    } else if (_wcsicmp(cls, L"ListBox") == 0 || _wcsicmp(cls, L"ComboLBox") == 0) {
        DWORD_PTR cur = (DWORD_PTR)-1;
        SendMessageTimeoutW(target, LB_GETCURSEL, 0, 0, SMTO_ABORTIFHUNG, 100, &cur);
        if ((int)cur >= 0) *outChild = (LONG)cur + 1;
    } else if (_wcsicmp(cls, L"SysTreeView32") == 0) {
        DWORD_PTR hItem = 0;
        SendMessageTimeoutW(target, TVM_GETNEXTITEM, TVGN_CARET, 0, SMTO_ABORTIFHUNG, 100, &hItem);
        if (hItem) {
            *outHtree = (ULONG_PTR)hItem;
            *outChild = (LONG)(ULONG_PTR)hItem;
        }
    } else if (_wcsicmp(cls, L"SysTabControl32") == 0) {
        DWORD_PTR cur = (DWORD_PTR)-1;
        SendMessageTimeoutW(target, TCM_GETCURSEL, 0, 0, SMTO_ABORTIFHUNG, 100, &cur);
        if ((int)cur >= 0) *outChild = (LONG)cur + 1;
    }
}

/* --- Menu & navigation hook receiver (from wine-a11y-hook.dll) --- */

static void emit_menu_item_focus(DWORD pid, UINT item, const wchar_t *name) {
    char *buf = NULL;
    size_t cap = 0, len = 0;
    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "{\"type\":\"event\",\"event\":\"focus\",\"node\":"
             "{\"hwnd\":\"0x%x\",\"pid\":%lu,\"idChild\":%u,\"itemHandle\":\"0x0\","
             "\"className\":\"#32768\",\"name\":",
             0x32768 + (item & 0xFFFF), pid, item + 1);
    append_str(&buf, &cap, &len, hdr);
    append_json_wstr(&buf, &cap, &len, name);
    append_str(&buf, &cap, &len,
               ",\"value\":null,\"description\":null,\"role\":12,\"states\":1048580,\"uiaControlType\":50010,"
               "\"pos\":[0,0,0],\"caret\":[0,0],\"rect\":[0,0,0,0],\"childCount\":0,\"accChildCount\":0}}");
    send_line(buf);
    free(buf);
}

static void check_nav_focus_change(void) {
    HWND fg = GetForegroundWindow();
    if (fg && IsWindow(fg)) {
        DWORD tid = GetWindowThreadProcessId(fg, NULL);
        GUITHREADINFO gti;
        memset(&gti, 0, sizeof(gti));
        gti.cbSize = sizeof(gti);
        if (GetGUIThreadInfo(tid, &gti) && (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE))) {
            return;
        }
    }

    HWND target = NULL;
    LONG idChild = CHILDID_SELF;
    ULONG_PTR htree = 0;
    resolve_effective_focus(&target, &idChild, &htree);
    if (!target || !IsWindow(target)) return;

    char *buf = NULL;
    size_t cap = 0, len = 0;
    ReportedNode cur;
    memset(&cur, 0, sizeof(cur));
    serialize_node_full(target, OBJID_CLIENT, idChild, htree, NULL, &buf, &cap, &len, &cur);

    const char *evName = NULL;
    if (cur.hwnd != g_last_reported.hwnd ||
        cur.idChild != g_last_reported.idChild ||
        cur.itemHandle != g_last_reported.itemHandle) {
        evName = "focus";
    } else if (cur.states != g_last_reported.states) {
        evName = "stateChange";
    } else if (wcscmp(cur.value, g_last_reported.value) != 0) {
        evName = "valueChange";
    } else if (wcscmp(cur.name, g_last_reported.name) != 0) {
        evName = "nameChange";
    } else if (cur.selStart != g_last_reported.selStart || cur.selEnd != g_last_reported.selEnd) {
        if (cur.selStart == cur.selEnd && g_last_reported.selStart == g_last_reported.selEnd &&
            wcscmp(cur.value, g_last_reported.value) != 0) {
            /* Collapsed caret moved due to typing/editing; update silently */
            g_last_reported = cur;
        } else {
            evName = "caret";
        }
    }

    if (evName && buf) {
        g_last_reported = cur;
        char *out = NULL;
        size_t ocap = 0, olen = 0;
        char hdr[128];
        snprintf(hdr, sizeof(hdr), "{\"type\":\"event\",\"event\":\"%s\",\"node\":", evName);
        append_str(&out, &ocap, &olen, hdr);
        append_str(&out, &ocap, &olen, buf);
        append_str(&out, &ocap, &olen, "}");
        send_line(out);
        free(out);
    }
    if (buf) free(buf);
}

static LRESULT CALLBACK bridge_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_HOOK_EVENT && g_ring) {
        LONG idx = ((LONG)wParam) & (RING_SLOTS - 1);
        HookRingSlot slot = g_ring->slots[idx];
        if (slot.kind == EVT_TYPED_CHAR) {
            wchar_t ws[2] = { slot.text[0], L'\0' };
            char *buf = NULL;
            size_t cap = 0, len = 0;
            char hdr[160];
            snprintf(hdr, sizeof(hdr),
                     "{\"type\":\"event\",\"event\":\"typedCharacter\",\"hwnd\":\"0x%llx\",\"pid\":%lu,\"ch\":",
                     (unsigned long long)(ULONG_PTR)slot.hwnd, slot.pid);
            append_str(&buf, &cap, &len, hdr);
            append_json_wstr(&buf, &cap, &len, ws);
            append_str(&buf, &cap, &len, "}");
            send_line(buf);
            free(buf);
        } else if (slot.kind == EVT_MENU_CLOSE) {
            HWND target = NULL;
            LONG idChild = CHILDID_SELF;
            ULONG_PTR htree = 0;
            resolve_effective_focus(&target, &idChild, &htree);
            if (target && IsWindow(target)) {
                char *buf = NULL;
                size_t cap = 0, len = 0;
                append_str(&buf, &cap, &len, "{\"type\":\"event\",\"event\":\"focus\",\"node\":");
                serialize_node_full(target, OBJID_CLIENT, idChild, htree, NULL,
                                    &buf, &cap, &len, &g_last_reported);
                append_str(&buf, &cap, &len, "}");
                send_line(buf);
                free(buf);
            }
        } else if (slot.kind == EVT_MENU_SELECT && slot.text[0]) {
            emit_menu_item_focus(slot.pid, slot.item, slot.text);
        } else if (slot.kind == EVT_NAV_HINT) {
            SetTimer(hwnd, TIMER_NAV_CHECK, 30, NULL);
        }
        return 0;
    }
    if (msg == WM_CTRL_EVENT && g_ctrl_ring) {
        LONG idx = ((LONG)wParam) & (CTRL_RING_SLOTS - 1);
        CtrlRingSlot slot = g_ctrl_ring->slots[idx];
        if (slot.kind == CTRL_SPEAK_TEXT && slot.text[0]) {
            char *buf = NULL;
            size_t cap = 0, len = 0;
            append_str(&buf, &cap, &len, "{\"type\":\"event\",\"event\":\"controllerSpeak\",\"text\":");
            append_json_wstr(&buf, &cap, &len, slot.text);
            append_str(&buf, &cap, &len, "}");
            send_line(buf);
            free(buf);
        } else if (slot.kind == CTRL_CANCEL_SPEECH) {
            send_line("{\"type\":\"event\",\"event\":\"controllerCancel\"}");
        } else if (slot.kind == CTRL_BRAILLE_MSG && slot.text[0]) {
            char *buf = NULL;
            size_t cap = 0, len = 0;
            append_str(&buf, &cap, &len, "{\"type\":\"event\",\"event\":\"controllerBraille\",\"text\":");
            append_json_wstr(&buf, &cap, &len, slot.text);
            append_str(&buf, &cap, &len, "}");
            send_line(buf);
            free(buf);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == TIMER_NAV_CHECK) {
        KillTimer(hwnd, TIMER_NAV_CHECK);
        check_nav_focus_change();
        return 0;
    }
    if (msg == WM_CLOSE) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* --- Official NVDA Controller ncalrpc RPC server --- */

static void push_ctrl_from_rpc(DWORD kind, const wchar_t *text) {
    if (!g_ctrl_ring || !g_msg_wnd) return;
    LONG idx = (InterlockedIncrement(&g_ctrl_ring->write_idx) - 1) & (CTRL_RING_SLOTS - 1);
    g_ctrl_ring->slots[idx].kind = kind;
    g_ctrl_ring->slots[idx].pid = 0;
    if (text) {
        wcsncpy(g_ctrl_ring->slots[idx].text, text, CTRL_TEXT_CHARS - 1);
        g_ctrl_ring->slots[idx].text[CTRL_TEXT_CHARS - 1] = L'\0';
    } else {
        g_ctrl_ring->slots[idx].text[0] = L'\0';
    }
    PostMessageW(g_msg_wnd, WM_CTRL_EVENT, (WPARAM)idx, 0);
}

static BOOL read_ndr_wstr(PRPC_MESSAGE msg, wchar_t *out, size_t outChars) {
    out[0] = L'\0';
    if (!msg->Buffer || msg->BufferLength < 12) return FALSE;
    const unsigned char *p = (const unsigned char *)msg->Buffer;
    DWORD actualCount = *(const DWORD *)(p + 8);
    if (actualCount == 0 || (size_t)msg->BufferLength < 12 + (size_t)actualCount * 2) return FALSE;
    size_t copyChars = actualCount;
    if (copyChars >= outChars) copyChars = outChars - 1;
    wmemcpy(out, (const wchar_t *)(p + 12), copyChars);
    out[copyChars] = L'\0';
    return TRUE;
}

static void reply_rpc_u32(PRPC_MESSAGE msg, DWORD val) {
    msg->BufferLength = sizeof(DWORD);
    if (I_RpcGetBuffer(msg) == RPC_S_OK && msg->Buffer) {
        *(DWORD *)msg->Buffer = val;
    }
}

static void __RPC_API nvda_ctrl1_dispatch(PRPC_MESSAGE msg) {
    wchar_t buf[CTRL_TEXT_CHARS];
    switch (msg->ProcNum) {
        case 0: /* testIfRunning */
            reply_rpc_u32(msg, 0);
            break;
        case 1: /* speakText */
            if (read_ndr_wstr(msg, buf, CTRL_TEXT_CHARS) && buf[0]) {
                push_ctrl_from_rpc(CTRL_SPEAK_TEXT, buf);
            }
            reply_rpc_u32(msg, 0);
            break;
        case 2: /* cancelSpeech */
            push_ctrl_from_rpc(CTRL_CANCEL_SPEECH, NULL);
            reply_rpc_u32(msg, 0);
            break;
        case 3: /* brailleMessage */
            if (read_ndr_wstr(msg, buf, CTRL_TEXT_CHARS) && buf[0]) {
                push_ctrl_from_rpc(CTRL_BRAILLE_MSG, buf);
            }
            reply_rpc_u32(msg, 0);
            break;
        default:
            reply_rpc_u32(msg, 0);
            break;
    }
}

static void __RPC_API nvda_ctrl2_dispatch(PRPC_MESSAGE msg) {
    wchar_t buf[CTRL_TEXT_CHARS];
    if (msg->ProcNum == 0) { /* getProcessId([out] ulong *pid) */
        msg->BufferLength = 8;
        if (I_RpcGetBuffer(msg) == RPC_S_OK && msg->Buffer) {
            DWORD *out = (DWORD *)msg->Buffer;
            out[0] = GetCurrentProcessId();
            out[1] = 0;
        }
        return;
    }
    if (msg->ProcNum == 1) { /* speakSsml */
        if (read_ndr_wstr(msg, buf, CTRL_TEXT_CHARS) && buf[0]) {
            wchar_t plain[CTRL_TEXT_CHARS];
            size_t j = 0;
            int in_tag = 0;
            for (size_t i = 0; buf[i] && j + 1 < CTRL_TEXT_CHARS; i++) {
                if (buf[i] == L'<') { in_tag = 1; continue; }
                if (buf[i] == L'>') {
                    in_tag = 0;
                    if (j > 0 && plain[j - 1] != L' ') plain[j++] = L' ';
                    continue;
                }
                if (!in_tag) plain[j++] = buf[i];
            }
            plain[j] = L'\0';
            if (plain[0]) push_ctrl_from_rpc(CTRL_SPEAK_TEXT, plain);
        }
    }
    reply_rpc_u32(msg, 0);
}

static void __RPC_API nvda_ctrl3_dispatch(PRPC_MESSAGE msg) {
    if (msg->ProcNum == 0) { /* isSpeaking([out] boolean *speaking) */
        msg->BufferLength = 8;
        if (I_RpcGetBuffer(msg) == RPC_S_OK && msg->Buffer) {
            DWORD *out = (DWORD *)msg->Buffer;
            out[0] = 0;
            out[1] = 0;
        }
        return;
    }
    reply_rpc_u32(msg, 0);
}

static RPC_DISPATCH_FUNCTION g_ctrl1_procs[] = {
    nvda_ctrl1_dispatch, nvda_ctrl1_dispatch, nvda_ctrl1_dispatch, nvda_ctrl1_dispatch
};
static RPC_DISPATCH_TABLE g_ctrl1_table = { 4, g_ctrl1_procs, 0 };

static RPC_DISPATCH_FUNCTION g_ctrl2_procs[] = {
    nvda_ctrl2_dispatch, nvda_ctrl2_dispatch
};
static RPC_DISPATCH_TABLE g_ctrl2_table = { 2, g_ctrl2_procs, 0 };

static RPC_DISPATCH_FUNCTION g_ctrl3_procs[] = {
    nvda_ctrl3_dispatch
};
static RPC_DISPATCH_TABLE g_ctrl3_table = { 1, g_ctrl3_procs, 0 };

static const RPC_SYNTAX_IDENTIFIER g_ndr_syntax = {
    { 0x8A885D04, 0x1CEB, 0x11C9, { 0x9F, 0xE8, 0x08, 0x00, 0x2B, 0x10, 0x48, 0x60 } },
    { 2, 0 }
};

static RPC_SERVER_INTERFACE g_ctrl1_iface = {
    sizeof(RPC_SERVER_INTERFACE),
    { { 0xDFF50B99, 0xF7FD, 0x4CA7, { 0xA8, 0x2C, 0xDA, 0xEB, 0x3E, 0x02, 0x52, 0x95 } }, { 1, 0 } },
    { { 0x8A885D04, 0x1CEB, 0x11C9, { 0x9F, 0xE8, 0x08, 0x00, 0x2B, 0x10, 0x48, 0x60 } }, { 2, 0 } },
    &g_ctrl1_table, 0, NULL, NULL, NULL, 0
};

static RPC_SERVER_INTERFACE g_ctrl2_iface = {
    sizeof(RPC_SERVER_INTERFACE),
    { { 0x3D168D45, 0xCB58, 0x4270, { 0x82, 0x57, 0x4E, 0x0B, 0xE5, 0x15, 0xD5, 0x57 } }, { 1, 0 } },
    { { 0x8A885D04, 0x1CEB, 0x11C9, { 0x9F, 0xE8, 0x08, 0x00, 0x2B, 0x10, 0x48, 0x60 } }, { 2, 0 } },
    &g_ctrl2_table, 0, NULL, NULL, NULL, 0
};

static RPC_SERVER_INTERFACE g_ctrl3_iface = {
    sizeof(RPC_SERVER_INTERFACE),
    { { 0x019E4216, 0xA9A1, 0x7540, { 0xA2, 0x17, 0xE1, 0xA2, 0xD2, 0x79, 0x30, 0x25 } }, { 1, 0 } },
    { { 0x8A885D04, 0x1CEB, 0x11C9, { 0x9F, 0xE8, 0x08, 0x00, 0x2B, 0x10, 0x48, 0x60 } }, { 2, 0 } },
    &g_ctrl3_table, 0, NULL, NULL, NULL, 0
};

static BOOL g_rpc_listening = FALSE;

static void start_nvda_rpc_server(void) {
    (void)g_ndr_syntax;
    DWORD sessionId = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);
    HANDLE hDesk = GetThreadDesktop(GetCurrentThreadId());
    wchar_t deskName[32] = L"Default";
    GetUserObjectInformationW(hDesk, UOI_NAME, deskName, sizeof(deskName), NULL);
    wchar_t ep[96];
    swprintf(ep, 96, L"NvdaCtlr.%lu.%ls", (unsigned long)sessionId, deskName);

    if (RpcServerUseProtseqEpW((RPC_WSTR)L"ncalrpc", RPC_C_LISTEN_MAX_CALLS_DEFAULT,
                               (RPC_WSTR)ep, NULL) == RPC_S_OK) {
        RpcServerRegisterIf2(&g_ctrl1_iface, NULL, NULL, RPC_IF_ALLOW_LOCAL_ONLY,
                             RPC_C_LISTEN_MAX_CALLS_DEFAULT, (unsigned)-1, NULL);
        RpcServerRegisterIf2(&g_ctrl2_iface, NULL, NULL, RPC_IF_ALLOW_LOCAL_ONLY,
                             RPC_C_LISTEN_MAX_CALLS_DEFAULT, (unsigned)-1, NULL);
        RpcServerRegisterIf2(&g_ctrl3_iface, NULL, NULL, RPC_IF_ALLOW_LOCAL_ONLY,
                             RPC_C_LISTEN_MAX_CALLS_DEFAULT, (unsigned)-1, NULL);
        if (RpcServerListen(1, RPC_C_LISTEN_MAX_CALLS_DEFAULT, TRUE) == RPC_S_OK) {
            g_rpc_listening = TRUE;
        }
    }
}

static void stop_nvda_rpc_server(void) {
    if (g_rpc_listening) {
        RpcMgmtStopServerListening(NULL);
        RpcServerUnregisterIf(&g_ctrl1_iface, NULL, FALSE);
        RpcServerUnregisterIf(&g_ctrl2_iface, NULL, FALSE);
        RpcServerUnregisterIf(&g_ctrl3_iface, NULL, FALSE);
        g_rpc_listening = FALSE;
    }
}

/* --- WinEvent hook --- */

static const char *event_name(DWORD ev) {
    switch (ev) {
        case EVENT_SYSTEM_FOREGROUND: return "foreground";
        case EVENT_OBJECT_FOCUS: return "focus";
        case EVENT_OBJECT_NAMECHANGE: return "nameChange";
        case EVENT_OBJECT_VALUECHANGE: return "valueChange";
        case EVENT_OBJECT_STATECHANGE: return "stateChange";
        case EVENT_OBJECT_SELECTION: return "selection";
        case EVENT_SYSTEM_MENUSTART: return "menuStart";
        case EVENT_SYSTEM_MENUEND: return "menuEnd";
        case EVENT_SYSTEM_MENUPOPUPSTART: return "menuStart";
        case EVENT_SYSTEM_MENUPOPUPEND: return "menuEnd";
        default: return NULL;
    }
}

static void CALLBACK win_event_proc(
    HWINEVENTHOOK hook, DWORD event, HWND hwnd,
    LONG idObject, LONG idChild, DWORD dwEventThread, DWORD dwmsEventTime
) {
    (void)hook; (void)dwmsEventTime;
    const char *ename = event_name(event);
    if (!ename || !hwnd || !IsWindow(hwnd)) return;

    GUITHREADINFO gti;
    memset(&gti, 0, sizeof(gti));
    gti.cbSize = sizeof(gti);
    if (dwEventThread && GetGUIThreadInfo(dwEventThread, &gti) &&
        (gti.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE))) {
        return;
    }

    if (event == EVENT_OBJECT_FOCUS) g_last_focus_hwnd = hwnd;
    else if (event == EVENT_SYSTEM_FOREGROUND) g_last_fg_hwnd = hwnd;

    if (!g_running) return;

    IAccessible *ev_ia = NULL;
    VARIANT ev_child;
    VariantInit(&ev_child);
    LONG resolved_child = idChild;
    if (SUCCEEDED(AccessibleObjectFromEvent(hwnd, idObject, idChild, &ev_ia, &ev_child)) && ev_ia) {
        if (ev_child.vt == VT_I4) resolved_child = ev_child.lVal;
    } else {
        ev_ia = NULL;
    }

    ULONG_PTR htree = 0;
    if (event == EVENT_OBJECT_FOCUS || event == EVENT_OBJECT_SELECTION) {
        wchar_t cls[128] = L"";
        GetClassNameW(hwnd, cls, 128);
        if (_wcsicmp(cls, L"SysListView32") == 0 && resolved_child == CHILDID_SELF) {
            DWORD_PTR idx = (DWORD_PTR)-1;
            SendMessageTimeoutW(hwnd, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_FOCUSED, SMTO_ABORTIFHUNG, 80, &idx);
            if ((int)idx < 0) SendMessageTimeoutW(hwnd, LVM_GETNEXTITEM, (WPARAM)-1, LVNI_SELECTED, SMTO_ABORTIFHUNG, 80, &idx);
            if ((int)idx >= 0) resolved_child = (LONG)idx + 1;
        } else if ((_wcsicmp(cls, L"ListBox") == 0 || _wcsicmp(cls, L"ComboLBox") == 0) && resolved_child == CHILDID_SELF) {
            DWORD_PTR cur = (DWORD_PTR)-1;
            SendMessageTimeoutW(hwnd, LB_GETCURSEL, 0, 0, SMTO_ABORTIFHUNG, 80, &cur);
            if ((int)cur >= 0) resolved_child = (LONG)cur + 1;
        } else if (_wcsicmp(cls, L"SysTabControl32") == 0 && resolved_child == CHILDID_SELF) {
            DWORD_PTR cur = (DWORD_PTR)-1;
            SendMessageTimeoutW(hwnd, TCM_GETCURSEL, 0, 0, SMTO_ABORTIFHUNG, 80, &cur);
            if ((int)cur >= 0) resolved_child = (LONG)cur + 1;
        } else if (_wcsicmp(cls, L"SysTreeView32") == 0) {
            DWORD_PTR hi = 0;
            SendMessageTimeoutW(hwnd, TVM_GETNEXTITEM, TVGN_CARET, 0, SMTO_ABORTIFHUNG, 80, &hi);
            if (hi) {
                htree = (ULONG_PTR)hi;
                resolved_child = (LONG)htree;
            }
        }
    }

    char *buf = NULL;
    size_t cap = 0, len = 0;
    char hdr[160];
    snprintf(hdr, sizeof(hdr), "{\"type\":\"event\",\"event\":\"%s\",\"node\":", ename);
    append_str(&buf, &cap, &len, hdr);
    ReportedNode *rep = (event == EVENT_OBJECT_FOCUS || event == EVENT_OBJECT_SELECTION) ? &g_last_reported : NULL;
    serialize_node_full(
        hwnd, idObject == OBJID_WINDOW ? OBJID_CLIENT : idObject,
        resolved_child, htree, ev_ia, &buf, &cap, &len, rep);
    append_str(&buf, &cap, &len, "}");
    send_line(buf);
    free(buf);
    if (ev_ia) IAccessible_Release(ev_ia);
    VariantClear(&ev_child);
}

/* --- Command handling on main STA thread --- */

static HWND parse_hwnd(const char *s) {
    if (!s) return NULL;
    unsigned long long val = strtoull(s, NULL, 0);
    return (HWND)(ULONG_PTR)val;
}

static ULONG_PTR parse_uptr(const char *s) {
    if (!s) return 0;
    return (ULONG_PTR)strtoull(s, NULL, 0);
}

static const char *find_json_str(const char *json, const char *key, char *out, size_t out_sz) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return NULL;
    p += strlen(pat);
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        out[i++] = *p++;
    }
    out[i] = '\0';
    return out;
}

static long find_json_int(const char *json, const char *key, long defval) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(json, pat);
    if (!p) return defval;
    p += strlen(pat);
    return strtol(p, NULL, 10);
}

static void handle_command(const char *json) {
    long id = find_json_int(json, "id", 0);
    char cmd[64] = "";
    if (!find_json_str(json, "cmd", cmd, sizeof(cmd))) return;

    char *buf = NULL;
    size_t cap = 0, len = 0;
    char hdr[128];

    if (strcmp(cmd, "ping") == 0) {
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":true,\"version\":\"%s\",\"pid\":%lu}",
                 id, BRIDGE_VERSION, GetCurrentProcessId());
        append_str(&buf, &cap, &len, hdr);
    } else if (strcmp(cmd, "quit") == 0) {
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":true}", id);
        append_str(&buf, &cap, &len, hdr);
        send_line(buf);
        free(buf);
        PostQuitMessage(0);
        return;
    } else if (strcmp(cmd, "getFocus") == 0) {
        HWND target = NULL;
        LONG idChild = CHILDID_SELF;
        ULONG_PTR htree = 0;
        resolve_effective_focus(&target, &idChild, &htree);
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":true,\"node\":", id);
        append_str(&buf, &cap, &len, hdr);
        serialize_node_full(target, OBJID_CLIENT, idChild, htree, NULL,
                            &buf, &cap, &len, &g_last_reported);
        append_str(&buf, &cap, &len, "}");
    } else if (strcmp(cmd, "getNode") == 0) {
        char hstr[64] = "";
        char istr[64] = "";
        find_json_str(json, "hwnd", hstr, sizeof(hstr));
        find_json_str(json, "itemHandle", istr, sizeof(istr));
        HWND hwnd = parse_hwnd(hstr);
        LONG idChild = find_json_int(json, "idChild", CHILDID_SELF);
        ULONG_PTR htree = parse_uptr(istr);
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":true,\"node\":", id);
        append_str(&buf, &cap, &len, hdr);
        serialize_node_full(hwnd, OBJID_CLIENT, idChild, htree, NULL, &buf, &cap, &len, NULL);
        append_str(&buf, &cap, &len, "}");
    } else if (strcmp(cmd, "getParent") == 0) {
        char hstr[64] = "";
        char istr[64] = "";
        find_json_str(json, "hwnd", hstr, sizeof(hstr));
        find_json_str(json, "itemHandle", istr, sizeof(istr));
        HWND hwnd = parse_hwnd(hstr);
        LONG idChild = find_json_int(json, "idChild", CHILDID_SELF);
        ULONG_PTR htree = parse_uptr(istr);
        HWND parent = (idChild != CHILDID_SELF || htree != 0) ? hwnd : (hwnd ? GetParent(hwnd) : NULL);
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":true,\"node\":", id);
        append_str(&buf, &cap, &len, hdr);
        serialize_node(parent, OBJID_CLIENT, CHILDID_SELF, &buf, &cap, &len);
        append_str(&buf, &cap, &len, "}");
    } else if (strcmp(cmd, "getChildren") == 0) {
        char hstr[64] = "";
        find_json_str(json, "hwnd", hstr, sizeof(hstr));
        HWND hwnd = parse_hwnd(hstr);
        LONG idChild = find_json_int(json, "idChild", CHILDID_SELF);
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":true,\"nodes\":[", id);
        append_str(&buf, &cap, &len, hdr);
        if (hwnd && IsWindow(hwnd) && idChild == CHILDID_SELF) {
            wchar_t cls[128] = L"";
            GetClassNameW(hwnd, cls, 128);
            int first = 1;
            if (_wcsicmp(cls, L"SysListView32") == 0) {
                DWORD_PTR cnt = 0;
                SendMessageTimeoutW(hwnd, LVM_GETITEMCOUNT, 0, 0, SMTO_ABORTIFHUNG, 150, &cnt);
                int n = (int)(cnt > 200 ? 200 : cnt);
                for (int i = 0; i < n; i++) {
                    if (!first) append_str(&buf, &cap, &len, ",");
                    first = 0;
                    serialize_node(hwnd, OBJID_CLIENT, i + 1, &buf, &cap, &len);
                }
            } else if (_wcsicmp(cls, L"ListBox") == 0 || _wcsicmp(cls, L"ComboLBox") == 0) {
                DWORD_PTR cnt = 0;
                SendMessageTimeoutW(hwnd, LB_GETCOUNT, 0, 0, SMTO_ABORTIFHUNG, 150, &cnt);
                int n = (int)(cnt > 200 ? 200 : cnt);
                for (int i = 0; i < n; i++) {
                    if (!first) append_str(&buf, &cap, &len, ",");
                    first = 0;
                    serialize_node(hwnd, OBJID_CLIENT, i + 1, &buf, &cap, &len);
                }
            } else if (_wcsicmp(cls, L"SysTabControl32") == 0) {
                DWORD_PTR cnt = 0;
                SendMessageTimeoutW(hwnd, TCM_GETITEMCOUNT, 0, 0, SMTO_ABORTIFHUNG, 150, &cnt);
                int n = (int)(cnt > 200 ? 200 : cnt);
                for (int i = 0; i < n; i++) {
                    if (!first) append_str(&buf, &cap, &len, ",");
                    first = 0;
                    serialize_node(hwnd, OBJID_CLIENT, i + 1, &buf, &cap, &len);
                }
            } else if (_wcsicmp(cls, L"SysTreeView32") == 0) {
                DWORD_PTR cur = 0;
                SendMessageTimeoutW(hwnd, TVM_GETNEXTITEM, TVGN_ROOT, 0, SMTO_ABORTIFHUNG, 150, &cur);
                int limit = 200;
                while (cur && limit-- > 0) {
                    if (!first) append_str(&buf, &cap, &len, ",");
                    first = 0;
                    serialize_node_full(hwnd, OBJID_CLIENT, (LONG)cur, (ULONG_PTR)cur, NULL, &buf, &cap, &len, NULL);
                    DWORD_PTR nxt = 0;
                    SendMessageTimeoutW(hwnd, TVM_GETNEXTITEM, TVGN_NEXTVISIBLE, (LPARAM)cur, SMTO_ABORTIFHUNG, 100, &nxt);
                    cur = nxt;
                }
            } else {
                HWND ch = GetWindow(hwnd, GW_CHILD);
                int limit = 200;
                while (ch && limit-- > 0) {
                    if (!first) append_str(&buf, &cap, &len, ",");
                    first = 0;
                    serialize_node(ch, OBJID_CLIENT, CHILDID_SELF, &buf, &cap, &len);
                    ch = GetWindow(ch, GW_HWNDNEXT);
                }
            }
        }
        append_str(&buf, &cap, &len, "]}");
    } else if (strcmp(cmd, "doAction") == 0) {
        char hstr[64] = "";
        char istr[64] = "";
        find_json_str(json, "hwnd", hstr, sizeof(hstr));
        find_json_str(json, "itemHandle", istr, sizeof(istr));
        HWND hwnd = parse_hwnd(hstr);
        LONG idChild = find_json_int(json, "idChild", CHILDID_SELF);
        ULONG_PTR htree = parse_uptr(istr);
        BOOL ok = FALSE;
        if (hwnd && IsWindow(hwnd)) {
            wchar_t cls[128] = L"";
            GetClassNameW(hwnd, cls, 128);
            if (_wcsicmp(cls, L"SysTabControl32") == 0 && idChild > 0) {
                SendMessageTimeoutW(hwnd, TCM_SETCURSEL, (WPARAM)(idChild - 1), 0, SMTO_ABORTIFHUNG, 150, NULL);
                ok = TRUE;
            } else if ((_wcsicmp(cls, L"ListBox") == 0 || _wcsicmp(cls, L"ComboLBox") == 0) && idChild > 0) {
                SendMessageTimeoutW(hwnd, LB_SETCURSEL, (WPARAM)(idChild - 1), 0, SMTO_ABORTIFHUNG, 150, NULL);
                ok = TRUE;
            } else if (_wcsicmp(cls, L"SysTreeView32") == 0 && (htree || idChild > 0)) {
                HTREEITEM hItem = htree ? (HTREEITEM)htree : (HTREEITEM)(ULONG_PTR)idChild;
                SendMessageTimeoutW(hwnd, TVM_EXPAND, TVE_TOGGLE, (LPARAM)hItem, SMTO_ABORTIFHUNG, 150, NULL);
                ok = TRUE;
            } else if (_wcsicmp(cls, L"ComboBox") == 0) {
                DWORD_PTR dropped = 0;
                SendMessageTimeoutW(hwnd, CB_GETDROPPEDSTATE, 0, 0, SMTO_ABORTIFHUNG, 100, &dropped);
                PostMessageW(hwnd, CB_SHOWDROPDOWN, dropped ? FALSE : TRUE, 0);
                ok = TRUE;
            } else {
                IAccessible *ia = NULL;
                if (SUCCEEDED(AccessibleObjectFromWindow(hwnd, OBJID_CLIENT, &IID_IAccessible, (void **)&ia)) && ia) {
                    VARIANT v;
                    VariantInit(&v);
                    v.vt = VT_I4;
                    v.lVal = idChild;
                    if (SUCCEEDED(IAccessible_accDoDefaultAction(ia, v))) ok = TRUE;
                    IAccessible_Release(ia);
                }
                if (!ok && idChild == CHILDID_SELF) {
                    PostMessageW(hwnd, BM_CLICK, 0, 0);
                    ok = TRUE;
                }
            }
        }
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":%s}", id, ok ? "true" : "false");
        append_str(&buf, &cap, &len, hdr);
    } else {
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":false,\"error\":\"unknown_cmd\"}", id);
        append_str(&buf, &cap, &len, hdr);
    }

    if (buf) {
        send_line(buf);
        free(buf);
    }
}

/* --- Stdin reader background thread --- */

static DWORD WINAPI stdio_thread_proc(LPVOID arg) {
    (void)arg;
    char line[4096];
    size_t pos = 0;
    char buf[1024];

    while (g_running) {
        DWORD nread = 0;
        if (!ReadFile(g_stdin_handle, buf, sizeof(buf), &nread, NULL) || nread == 0) {
            break;
        }
        for (DWORD i = 0; i < nread; i++) {
            char ch = buf[i];
            if (ch == '\n') {
                line[pos] = '\0';
                if (pos > 0) {
                    char *copy = _strdup(line);
                    PostThreadMessageW(g_main_tid, WM_CLIENT_CMD, 0, (LPARAM)copy);
                }
                pos = 0;
            } else if (ch != '\r' && pos + 1 < sizeof(line)) {
                line[pos++] = ch;
            }
        }
    }
    g_running = 0;
    PostThreadMessageW(g_main_tid, WM_QUIT, 0, 0);
    return 0;
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    HANDLE inst_mutex = CreateMutexW(NULL, TRUE, BRIDGE_MUTEX_NAME);
    if (inst_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND old_wnd = FindWindowExW(HWND_MESSAGE, NULL, BRIDGE_WND_CLASS, NULL);
        if (old_wnd) {
            PostMessageW(old_wnd, WM_CLOSE, 0, 0);
        }
        if (WaitForSingleObject(inst_mutex, 2500) != WAIT_OBJECT_0) {
            CloseHandle(inst_mutex);
            return 0;
        }
    }

    InitializeCriticalSection(&g_io_lock);
    memset(&g_last_reported, 0, sizeof(g_last_reported));
    g_main_tid = GetCurrentThreadId();
    g_stdin_handle = GetStdHandle(STD_INPUT_HANDLE);
    g_stdout_handle = GetStdHandle(STD_OUTPUT_HANDLE);

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    CoCreateInstance(&CLSID_CUIAutomation, NULL, CLSCTX_INPROC_SERVER,
                     &IID_IUIAutomation, (void **)&g_uia);

    g_ring_map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                    sizeof(HookRingBuffer), RING_NAME);
    if (g_ring_map) {
        g_ring = (HookRingBuffer *)MapViewOfFile(g_ring_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HookRingBuffer));
        if (g_ring) memset(g_ring, 0, sizeof(HookRingBuffer));
    }

    g_ctrl_ring_map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                         sizeof(CtrlRingBuffer), CTRL_RING_NAME);
    if (g_ctrl_ring_map) {
        g_ctrl_ring = (CtrlRingBuffer *)MapViewOfFile(g_ctrl_ring_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CtrlRingBuffer));
        if (g_ctrl_ring) memset(g_ctrl_ring, 0, sizeof(CtrlRingBuffer));
    }

    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = bridge_wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = BRIDGE_WND_CLASS;
    RegisterClassW(&wc);
    g_msg_wnd = CreateWindowExW(0, BRIDGE_WND_CLASS, L"", 0, 0, 0, 0, 0,
                                 HWND_MESSAGE, NULL, wc.hInstance, NULL);

    HMODULE hook_dll = NULL;
    HHOOK menu_hook = NULL;
    HHOOK getmsg_hook = NULL;
    wchar_t exe_path[MAX_PATH] = L"";
    if (GetModuleFileNameW(NULL, exe_path, MAX_PATH) > 0) {
        wchar_t *slash = wcsrchr(exe_path, L'\\');
        if (slash) {
            wcscpy(slash + 1, L"wine-a11y-hook.dll");
            hook_dll = LoadLibraryW(exe_path);
            if (hook_dll) {
                HOOKPROC hp = (HOOKPROC)GetProcAddress(hook_dll, "wine_menu_hook_proc");
                if (hp) {
                    menu_hook = SetWindowsHookExW(WH_CALLWNDPROC, hp, hook_dll, 0);
                }
                HOOKPROC gp = (HOOKPROC)GetProcAddress(hook_dll, "wine_getmsg_hook_proc");
                if (gp) {
                    getmsg_hook = SetWindowsHookExW(WH_GETMESSAGE, gp, hook_dll, 0);
                }
            }
        }
    }

    HWINEVENTHOOK hook = SetWinEventHook(
        EVENT_MIN, EVENT_MAX, NULL, win_event_proc,
        0, 0, WINEVENT_OUTOFCONTEXT
    );

    start_nvda_rpc_server();

    HANDLE io_thread = CreateThread(NULL, 0, stdio_thread_proc, NULL, 0, NULL);
    fprintf(stderr, "wine-a11y-bridge stdio ready (version=%s hook=%p uia=%p)\n",
            BRIDGE_VERSION, (void *)hook, (void *)g_uia);
    fflush(stderr);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.message == WM_CLIENT_CMD && msg.lParam) {
            char *cmd = (char *)msg.lParam;
            handle_command(cmd);
            free(cmd);
        } else {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    g_running = 0;
    stop_nvda_rpc_server();
    if (getmsg_hook) UnhookWindowsHookEx(getmsg_hook);
    if (menu_hook) UnhookWindowsHookEx(menu_hook);
    if (hook_dll) FreeLibrary(hook_dll);
    if (g_msg_wnd) DestroyWindow(g_msg_wnd);
    if (g_ctrl_ring) UnmapViewOfFile(g_ctrl_ring);
    if (g_ctrl_ring_map) CloseHandle(g_ctrl_ring_map);
    if (g_ring) UnmapViewOfFile(g_ring);
    if (g_ring_map) CloseHandle(g_ring_map);
    if (hook) UnhookWinEvent(hook);
    if (io_thread) CloseHandle(io_thread);
    if (g_uia) IUIAutomation_Release(g_uia);
    CoUninitialize();
    DeleteCriticalSection(&g_io_lock);
    if (inst_mutex) {
        ReleaseMutex(inst_mutex);
        CloseHandle(inst_mutex);
    }
    return 0;
}
