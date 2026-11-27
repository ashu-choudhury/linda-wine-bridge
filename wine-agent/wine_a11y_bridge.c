/*
 * wine_a11y_bridge.c — Win32 accessibility bridge agent running inside Wine.
 *
 * Hooks SetWinEventHook(WINEVENT_OUTOFCONTEXT), queries MSAA (oleacc.dll),
 * UI Automation (uiautomationcore.dll), and Win32 window properties, and
 * serves newline-delimited JSON over 127.0.0.1:<port> to the Linda add-on.
 */

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <ole2.h>
#include <oleacc.h>
#include <uiautomation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define DEFAULT_PORT 47110
#define WM_CLIENT_CMD (WM_USER + 101)
#define BRIDGE_WND_CLASS L"WineA11yBridgeMsgWnd"
#define RING_NAME L"Local\\WineA11yRing"
#define WM_HOOK_EVENT (WM_USER + 200)
#define RING_SLOTS 64

#define EVT_MENU_SELECT 1
#define EVT_MENU_CLOSE  2
#define EVT_TYPED_CHAR  3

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

static HookRingBuffer *g_ring = NULL;
static HANDLE g_ring_map = NULL;

static SOCKET g_listen_sock = INVALID_SOCKET;
static SOCKET g_client_sock = INVALID_SOCKET;
static CRITICAL_SECTION g_sock_lock;
static IUIAutomation *g_uia = NULL;
static volatile LONG g_running = 1;
static DWORD g_main_tid = 0;
static HWND g_last_focus_hwnd = NULL;
static HWND g_last_fg_hwnd = NULL;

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
    EnterCriticalSection(&g_sock_lock);
    if (g_client_sock != INVALID_SOCKET) {
        size_t total = strlen(line);
        size_t sent = 0;
        while (sent < total) {
            int n = send(g_client_sock, line + sent, (int)(total - sent), 0);
            if (n <= 0) {
                closesocket(g_client_sock);
                g_client_sock = INVALID_SOCKET;
                break;
            }
            sent += (size_t)n;
        }
        if (g_client_sock != INVALID_SOCKET) {
            send(g_client_sock, "\n", 1, 0);
        }
    }
    LeaveCriticalSection(&g_sock_lock);
}

/* --- Node inspection (MSAA + UIA + Win32) --- */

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

static void serialize_node_with_ia(HWND hwnd, LONG idObject, LONG idChild,
                                   IAccessible *ev_ia,
                                   char **buf, size_t *cap, size_t *len) {
    if (!hwnd || !IsWindow(hwnd)) {
        append_str(buf, cap, len, "null");
        return;
    }

    wchar_t cls[128] = L"";
    GetClassNameW(hwnd, cls, 128);

    wchar_t wtext[512] = L"";
    GetWindowTextW(hwnd, wtext, 512);

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);

    RECT rc = {0, 0, 0, 0};
    GetWindowRect(hwnd, &rc);

    BSTR accName = NULL;
    BSTR accVal = NULL;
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

    BSTR uiaName = NULL;
    CONTROLTYPEID uiaType = 0;
    if (g_uia && idChild == CHILDID_SELF && ((!accName && !wtext[0]) || accRole == 0)) {
        IUIAutomationElement *elem = NULL;
        if (SUCCEEDED(IUIAutomation_ElementFromHandle(g_uia, (UIA_HWND)hwnd, &elem)) && elem) {
            if (!accName && !wtext[0]) {
                IUIAutomationElement_get_CurrentName(elem, &uiaName);
            }
            if (accRole == 0) {
                IUIAutomationElement_get_CurrentControlType(elem, &uiaType);
            }
            IUIAutomationElement_Release(elem);
        }
    }

    wchar_t *editText = NULL;
    DWORD selStart = 0, selEnd = 0;
    if (idChild == CHILDID_SELF &&
        (_wcsicmp(cls, L"Edit") == 0 || _wcsicmp(cls, L"RichEdit20W") == 0 ||
         _wcsicmp(cls, L"RichEdit20A") == 0)) {
        editText = read_edit_text(hwnd, &selStart, &selEnd);
    }

    const wchar_t *bestName = accName ? accName : (uiaName ? uiaName : (wtext[0] ? wtext : NULL));
    const wchar_t *bestVal = editText ? editText : accVal;

    int directChildren = 0;
    HWND ch = GetWindow(hwnd, GW_CHILD);
    while (ch) {
        directChildren++;
        ch = GetWindow(ch, GW_HWNDNEXT);
    }

    char tmp[256];
    snprintf(tmp, sizeof(tmp), "{\"hwnd\":\"0x%llx\",\"pid\":%lu,\"idChild\":%ld,\"className\":",
             (unsigned long long)(ULONG_PTR)hwnd, pid, idChild);
    append_str(buf, cap, len, tmp);
    append_json_wstr(buf, cap, len, cls);

    append_str(buf, cap, len, ",\"name\":");
    append_json_wstr(buf, cap, len, bestName);

    append_str(buf, cap, len, ",\"value\":");
    append_json_wstr(buf, cap, len, bestVal);

    snprintf(tmp, sizeof(tmp),
             ",\"role\":%ld,\"states\":%ld,\"uiaControlType\":%d,"
             "\"caret\":[%lu,%lu],"
             "\"rect\":[%ld,%ld,%ld,%ld],\"childCount\":%d,\"accChildCount\":%ld}",
             accRole, accState, (int)uiaType,
             selStart, selEnd,
             rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
             directChildren, accChildren);
    append_str(buf, cap, len, tmp);

    if (editText) free(editText);
    if (accName) SysFreeString(accName);
    if (accVal) SysFreeString(accVal);
    if (uiaName) SysFreeString(uiaName);
}

static void serialize_node(HWND hwnd, LONG idObject, LONG idChild,
                           char **buf, size_t *cap, size_t *len) {
    serialize_node_with_ia(hwnd, idObject, idChild, NULL, buf, cap, len);
}

/* --- Menu WM_COPYDATA receiver (from wine-a11y-hook.dll) --- */

static void emit_menu_item_focus(DWORD pid, UINT item, const wchar_t *name) {
    char *buf = NULL;
    size_t cap = 0, len = 0;
    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "{\"type\":\"event\",\"event\":\"focus\",\"node\":"
             "{\"hwnd\":\"0x%x\",\"pid\":%lu,\"idChild\":%u,"
             "\"className\":\"#32768\",\"name\":",
             0x32768 + (item & 0xFFFF), pid, item + 1);
    append_str(&buf, &cap, &len, hdr);
    append_json_wstr(&buf, &cap, &len, name);
    append_str(&buf, &cap, &len,
               ",\"value\":null,\"role\":12,\"states\":1048580,\"uiaControlType\":50010,"
               "\"caret\":[0,0],\"rect\":[0,0,0,0],\"childCount\":0,\"accChildCount\":0}}");
    send_line(buf);
    free(buf);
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
            HWND fg = GetForegroundWindow();
            HWND target = fg;
            if (fg && IsWindow(fg)) {
                DWORD tid = GetWindowThreadProcessId(fg, NULL);
                GUITHREADINFO gti;
                memset(&gti, 0, sizeof(gti));
                gti.cbSize = sizeof(gti);
                if (GetGUIThreadInfo(tid, &gti) && gti.hwndFocus) {
                    target = gti.hwndFocus;
                }
            }
            if (target && IsWindow(target)) {
                char *buf = NULL;
                size_t cap = 0, len = 0;
                append_str(&buf, &cap, &len, "{\"type\":\"event\",\"event\":\"focus\",\"node\":");
                serialize_node(target, OBJID_CLIENT, CHILDID_SELF, &buf, &cap, &len);
                append_str(&buf, &cap, &len, "}");
                send_line(buf);
                free(buf);
            }
        } else if (slot.kind == EVT_MENU_SELECT && slot.text[0]) {
            emit_menu_item_focus(slot.pid, slot.item, slot.text);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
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

    EnterCriticalSection(&g_sock_lock);
    BOOL connected = (g_client_sock != INVALID_SOCKET);
    LeaveCriticalSection(&g_sock_lock);
    if (!connected) return;

    IAccessible *ev_ia = NULL;
    VARIANT ev_child;
    VariantInit(&ev_child);
    LONG resolved_child = idChild;
    if (SUCCEEDED(AccessibleObjectFromEvent(hwnd, idObject, idChild, &ev_ia, &ev_child)) && ev_ia) {
        if (ev_child.vt == VT_I4) resolved_child = ev_child.lVal;
    } else {
        ev_ia = NULL;
    }

    char *buf = NULL;
    size_t cap = 0, len = 0;
    char hdr[160];
    snprintf(hdr, sizeof(hdr), "{\"type\":\"event\",\"event\":\"%s\",\"node\":", ename);
    append_str(&buf, &cap, &len, hdr);
    serialize_node_with_ia(
        hwnd, idObject == OBJID_WINDOW ? OBJID_CLIENT : idObject,
        resolved_child, ev_ia, &buf, &cap, &len);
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
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":true,\"pid\":%lu}", id, GetCurrentProcessId());
        append_str(&buf, &cap, &len, hdr);
    } else if (strcmp(cmd, "getFocus") == 0) {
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
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":true,\"node\":", id);
        append_str(&buf, &cap, &len, hdr);
        serialize_node(target, OBJID_CLIENT, CHILDID_SELF, &buf, &cap, &len);
        append_str(&buf, &cap, &len, "}");
    } else if (strcmp(cmd, "getNode") == 0) {
        char hstr[64] = "";
        find_json_str(json, "hwnd", hstr, sizeof(hstr));
        HWND hwnd = parse_hwnd(hstr);
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":true,\"node\":", id);
        append_str(&buf, &cap, &len, hdr);
        serialize_node(hwnd, OBJID_CLIENT, CHILDID_SELF, &buf, &cap, &len);
        append_str(&buf, &cap, &len, "}");
    } else if (strcmp(cmd, "getParent") == 0) {
        char hstr[64] = "";
        find_json_str(json, "hwnd", hstr, sizeof(hstr));
        HWND hwnd = parse_hwnd(hstr);
        HWND parent = hwnd ? GetParent(hwnd) : NULL;
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":true,\"node\":", id);
        append_str(&buf, &cap, &len, hdr);
        serialize_node(parent, OBJID_CLIENT, CHILDID_SELF, &buf, &cap, &len);
        append_str(&buf, &cap, &len, "}");
    } else if (strcmp(cmd, "getChildren") == 0) {
        char hstr[64] = "";
        find_json_str(json, "hwnd", hstr, sizeof(hstr));
        HWND hwnd = parse_hwnd(hstr);
        snprintf(hdr, sizeof(hdr), "{\"id\":%ld,\"ok\":true,\"nodes\":[", id);
        append_str(&buf, &cap, &len, hdr);
        if (hwnd && IsWindow(hwnd)) {
            HWND ch = GetWindow(hwnd, GW_CHILD);
            int first = 1;
            int limit = 200;
            while (ch && limit-- > 0) {
                if (!first) append_str(&buf, &cap, &len, ",");
                first = 0;
                serialize_node(ch, OBJID_CLIENT, CHILDID_SELF, &buf, &cap, &len);
                ch = GetWindow(ch, GW_HWNDNEXT);
            }
        }
        append_str(&buf, &cap, &len, "]}");
    } else if (strcmp(cmd, "doAction") == 0) {
        char hstr[64] = "";
        find_json_str(json, "hwnd", hstr, sizeof(hstr));
        HWND hwnd = parse_hwnd(hstr);
        BOOL ok = FALSE;
        if (hwnd && IsWindow(hwnd)) {
            IAccessible *ia = NULL;
            if (SUCCEEDED(AccessibleObjectFromWindow(hwnd, OBJID_CLIENT, &IID_IAccessible, (void **)&ia)) && ia) {
                VARIANT v;
                VariantInit(&v);
                v.vt = VT_I4;
                v.lVal = CHILDID_SELF;
                if (SUCCEEDED(IAccessible_accDoDefaultAction(ia, v))) ok = TRUE;
                IAccessible_Release(ia);
            }
            if (!ok) {
                PostMessageW(hwnd, BM_CLICK, 0, 0);
                ok = TRUE;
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

/* --- Socket accept/read background thread --- */

static DWORD WINAPI net_thread_proc(LPVOID arg) {
    (void)arg;
    while (g_running) {
        SOCKET cli = accept(g_listen_sock, NULL, NULL);
        if (cli == INVALID_SOCKET) {
            Sleep(50);
            continue;
        }
        BOOL nodelay = TRUE;
        setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof(nodelay));
        EnterCriticalSection(&g_sock_lock);
        if (g_client_sock != INVALID_SOCKET) closesocket(g_client_sock);
        g_client_sock = cli;
        LeaveCriticalSection(&g_sock_lock);

        char line[4096];
        size_t pos = 0;
        while (g_running) {
            char ch;
            int n = recv(cli, &ch, 1, 0);
            if (n <= 0) break;
            if (ch == '\n') {
                line[pos] = '\0';
                if (pos > 0) {
                    char *copy = _strdup(line);
                    PostThreadMessageW(g_main_tid, WM_CLIENT_CMD, 0, (LPARAM)copy);
                }
                pos = 0;
            } else if (pos + 1 < sizeof(line)) {
                line[pos++] = ch;
            }
        }
        EnterCriticalSection(&g_sock_lock);
        if (g_client_sock == cli) {
            closesocket(g_client_sock);
            g_client_sock = INVALID_SOCKET;
        }
        LeaveCriticalSection(&g_sock_lock);
    }
    return 0;
}

int main(int argc, char **argv) {
    int port = DEFAULT_PORT;
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--port") == 0) {
            port = atoi(argv[i + 1]);
        }
    }

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
    InitializeCriticalSection(&g_sock_lock);
    g_main_tid = GetCurrentThreadId();

    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    CoCreateInstance(&CLSID_CUIAutomation, NULL, CLSCTX_INPROC_SERVER,
                     &IID_IUIAutomation, (void **)&g_uia);

    g_listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOL reuse = TRUE;
    setsockopt(g_listen_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)port);

    if (bind(g_listen_sock, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR ||
        listen(g_listen_sock, 4) == SOCKET_ERROR) {
        fprintf(stderr, "wine-a11y-bridge: bind/listen failed on port %d (err=%d)\n",
                port, WSAGetLastError());
        return 1;
    }

    g_ring_map = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                    sizeof(HookRingBuffer), RING_NAME);
    if (g_ring_map) {
        g_ring = (HookRingBuffer *)MapViewOfFile(g_ring_map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(HookRingBuffer));
        if (g_ring) memset(g_ring, 0, sizeof(HookRingBuffer));
    }

    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = bridge_wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = BRIDGE_WND_CLASS;
    RegisterClassW(&wc);
    HWND msg_wnd = CreateWindowExW(0, BRIDGE_WND_CLASS, L"", 0, 0, 0, 0, 0,
                                   NULL, NULL, wc.hInstance, NULL);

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

    HANDLE net_thread = CreateThread(NULL, 0, net_thread_proc, NULL, 0, NULL);
    printf("wine-a11y-bridge listening on 127.0.0.1:%d (hook=%p uia=%p)\n",
           port, (void *)hook, (void *)g_uia);
    fflush(stdout);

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
    if (getmsg_hook) UnhookWindowsHookEx(getmsg_hook);
    if (menu_hook) UnhookWindowsHookEx(menu_hook);
    if (hook_dll) FreeLibrary(hook_dll);
    if (msg_wnd) DestroyWindow(msg_wnd);
    if (g_ring) UnmapViewOfFile(g_ring);
    if (g_ring_map) CloseHandle(g_ring_map);
    if (hook) UnhookWinEvent(hook);
    if (g_listen_sock != INVALID_SOCKET) closesocket(g_listen_sock);
    if (net_thread) CloseHandle(net_thread);
    if (g_uia) IUIAutomation_Release(g_uia);
    CoUninitialize();
    DeleteCriticalSection(&g_sock_lock);
    WSACleanup();
    return 0;
}
