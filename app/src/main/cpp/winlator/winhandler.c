/*
 * winhandler.exe: the helper Bannerlator starts as the first program of a Wine session (x86_64).
 *
 * It starts the game (or wfm.exe), keeps the processes started after it on the chosen CPU cores, and
 * answers the app's requests (WinHandler.java) over UDP on 127.0.0.1: it listens on 7946, announces
 * itself with INIT to 7947, and replies to whoever sent the request. Every packet is 64 bytes. It exits
 * about 2 s after the last process started after it is gone.
 *
 * This re-implements the prebuilt winhandler.exe from Winlator (brunodev85) that Bannerlator shipped
 * until 2026-12 (app/src/main/assets/winhandler.exe md5 f64864e1, its bring-to-front ShowWindow changed
 * from SW_RESTORE to SW_SHOW in d672c29c), written from that binary: same requests, packet layout,
 * argument handling and lifetime. Built by build-winhandler.sh (.github/workflows/_build.yml).
 * Added since: typing the soft keyboard's text (RC_TYPE_TEXT) and telling the app when a text box has
 * the focus (RC_TEXT_WATCH / RC_TEXT_FOCUS / RC_TEXT_TAP).
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <psapi.h>
#include <shellapi.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <tlhelp32.h>

#define SERVER_PORT 7946
#define CLIENT_PORT 7947
#define PACKET_SIZE 64

enum {
  RC_EXIT = 0,
  RC_INIT = 1,
  RC_EXEC = 2,
  RC_KILL_PROCESS = 3,
  RC_LIST_PROCESSES = 4,
  RC_GET_PROCESS = 5,
  RC_SET_PROCESS_AFFINITY = 6,
  RC_MOUSE_EVENT = 7,
  RC_KEYBOARD_EVENT = 11,
  RC_BRING_TO_FRONT = 12,
  RC_CURSOR_POS_FEEDBACK = 13,
  RC_TYPE_TEXT = 17,  /* [1] count, [2] that many UTF-16LE units (at most 30) */
  RC_TEXT_FOCUS = 18, /* to the app: [1] 1 = a text cursor is shown, [2] x, [6] y, [10] w, [14] h (screen pixels),
                       * [18] TEXT_TAPPED / TEXT_OTHER_BOX */
  RC_TEXT_WATCH = 19, /* [1] 1 = send RC_TEXT_FOCUS when it changes, 0 = stop */
  RC_TEXT_TAP = 20,   /* the user tapped (clicked): say in RC_TEXT_FOCUS whether it was on the text cursor's box */
};

static SOCKET server_sock = INVALID_SOCKET;

static int32_t rd32(const unsigned char *p) { int32_t v; memcpy(&v, p, 4); return v; }
static int16_t rd16(const unsigned char *p) { int16_t v; memcpy(&v, p, 2); return v; }
static int64_t rd64(const unsigned char *p) { int64_t v; memcpy(&v, p, 8); return v; }
static void wr32(unsigned char *p, uint32_t v) { memcpy(p, &v, 4); }
static void wr16(unsigned char *p, uint16_t v) { memcpy(p, &v, 2); }
static void wr64(unsigned char *p, uint64_t v) { memcpy(p, &v, 8); }

/* A NUL-terminated copy of n bytes at p[off], or NULL when they are not all inside the packet. */
static char *packet_string(const unsigned char *p, int off, int n) {
  if (n < 0 || off < 0 || off + n > PACKET_SIZE) return NULL;
  char *s = malloc((size_t)n + 1);
  if (!s) return NULL;
  memcpy(s, p + off, (size_t)n);
  s[n] = '\0';
  return s;
}

static void send_packet(const unsigned char *pkt, const struct sockaddr_in *to, int to_len) {
  sendto(server_sock, (const char *)pkt, PACKET_SIZE, 0, (const struct sockaddr *)to, to_len);
}

/* First process whose exe name matches (case-insensitive); 0 when none. */
static DWORD pid_by_name(const char *name) {
  DWORD pid = 0;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  PROCESSENTRY32 pe = {.dwSize = sizeof pe};
  if (Process32First(snap, &pe)) {
    do {
      if (_stricmp(pe.szExeFile, name) == 0) {
        pid = pe.th32ProcessID;
        break;
      }
    } while (Process32Next(snap, &pe));
  }
  CloseHandle(snap);
  return pid;
}

/* Ends the first process whose exe name matches exactly and can be opened. */
static void kill_process(const char *name) {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return;
  PROCESSENTRY32 pe = {.dwSize = sizeof pe};
  if (Process32First(snap, &pe)) {
    do {
      if (strcmp(pe.szExeFile, name) != 0) continue;
      HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
      if (h) {
        TerminateProcess(h, 1);
        CloseHandle(h);
        break;
      }
    } while (Process32Next(snap, &pe));
  }
  CloseHandle(snap);
}

/* One process for the task list: the 55 bytes after the 9-byte header of an RC_GET_PROCESS packet. */
typedef struct {
  DWORD pid;
  uint64_t memory; /* working set */
  DWORD affinity;
  BYTE wow64;
  char name[32];
} proc_info;

/* The processes that can be opened for query + read (others are left out, and not counted). */
static proc_info *list_processes(int *count) {
  *count = 0;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return NULL;
  proc_info *list = NULL;
  PROCESSENTRY32 pe = {.dwSize = sizeof pe};
  if (Process32First(snap, &pe)) {
    do {
      HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pe.th32ProcessID);
      if (!h) continue;
      proc_info pi = {.pid = pe.th32ProcessID};
      PROCESS_MEMORY_COUNTERS pmc = {0};
      if (K32GetProcessMemoryInfo(h, &pmc, sizeof pmc)) pi.memory = pmc.WorkingSetSize;
      DWORD_PTR proc_mask = 0, sys_mask = 0;
      if (GetProcessAffinityMask(h, &proc_mask, &sys_mask)) pi.affinity = (DWORD)proc_mask;
      BOOL wow64 = FALSE;
      IsWow64Process(h, &wow64);
      pi.wow64 = wow64 != 0;
      memcpy(pi.name, pe.szExeFile, sizeof pi.name);
      CloseHandle(h);
      proc_info *grown = realloc(list, sizeof *list * (size_t)(*count + 1));
      if (!grown) break;
      list = grown;
      list[(*count)++] = pi;
    } while (Process32Next(snap, &pe));
  }
  CloseHandle(snap);
  return list;
}

/* A top-level window a user would switch to: titled, visible, no parent or owner, not a tool window. */
static BOOL is_application_window(HWND w) {
  char title[256];
  if (GetWindowTextA(w, title, sizeof title) == 0) return FALSE;
  if (!IsWindowVisible(w)) return FALSE;
  if (GetParent(w) || GetWindow(w, GW_OWNER)) return FALSE;
  return (GetWindowLongW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) == 0;
}

/* SW_SHOW, not SW_RESTORE: a restore un-maximizes a maximized window (Toy Story 2's mode-select window
 * shrank to 0x0); SwitchToThisWindow still restores a minimized one. */
static void bring_to_front(const char *name, int64_t hwnd) {
  if (hwnd > 0) {
    HWND w = (HWND)(intptr_t)hwnd;
    ShowWindow(w, SW_SHOW);
    SwitchToThisWindow(w, TRUE);
    return;
  }
  DWORD pid = pid_by_name(name);
  if (!pid) return;
  HWND w = NULL;
  while ((w = FindWindowExA(NULL, w, NULL, NULL)) != NULL) {
    DWORD owner = 0;
    if (!GetWindowThreadProcessId(w, &owner) || owner != pid) continue;
    if (!is_application_window(w)) continue;
    ShowWindow(w, SW_SHOW);
    SwitchToThisWindow(w, TRUE);
    return;
  }
}

/* ---- Typing the soft keyboard's text (RC_TYPE_TEXT) -------------------------------------------------
 * The app sends finished text (capitals, symbols and other scripts already chosen by the keyboard). A
 * character that has a key on the foreground window's keyboard layout (with Shift at most) is typed on
 * that key, as a keyboard would type it, so a game that reads keys sees it too; any other character is
 * Unicode input (VK_PACKET, which reaches the window as WM_CHAR). The keyboard's editing keys come in
 * the same stream (stream_key), so they keep their order with the text.
 * A worker types one character at a time with short pauses a game that polls its keys can see. */
#define TYPE_QUEUE 4096
#define TYPE_HOLD_MS 14
#define TYPE_GAP_MS 6
static WCHAR type_queue[TYPE_QUEUE];
static int type_head, type_tail;
static CRITICAL_SECTION type_lock;
static HANDLE type_event;

static void key_input(INPUT *in, WORD vk, WORD scan, DWORD flags) {
  memset(in, 0, sizeof *in);
  in->type = INPUT_KEYBOARD;
  in->ki.wVk = vk;
  in->ki.wScan = scan;
  in->ki.dwFlags = flags;
}

/* The keys typed in the text stream: control characters, and the editing keys at the code points of
 * the Unicode private use area macOS gives them (NSUpArrowFunctionKey and on). */
static WORD stream_key(WCHAR c, DWORD *flags) {
  *flags = 0;
  switch (c) {
  case '\n':
  case '\r': return VK_RETURN;
  case '\t': return VK_TAB;
  case 0x08: return VK_BACK;
  case 0x1b: return VK_ESCAPE;
  }
  *flags = KEYEVENTF_EXTENDEDKEY;
  switch (c) {
  case 0x7f: return VK_DELETE;
  case 0xf700: return VK_UP;
  case 0xf701: return VK_DOWN;
  case 0xf702: return VK_LEFT;
  case 0xf703: return VK_RIGHT;
  case 0xf729: return VK_HOME;
  case 0xf72b: return VK_END;
  case 0xf72c: return VK_PRIOR;
  case 0xf72d: return VK_NEXT;
  }
  *flags = 0;
  return 0;
}

static void type_char(WCHAR c) {
  HWND fg = GetForegroundWindow();
  HKL layout = GetKeyboardLayout(fg ? GetWindowThreadProcessId(fg, NULL) : 0);
  DWORD ext = 0;
  WORD key = stream_key(c, &ext);
  SHORT vks = -1;
  if (key)
    vks = (SHORT)key;
  else if (c >= 0x20 && c < 0x7f)
    vks = VkKeyScanExW(c, layout);
  INPUT in[2];
  if (vks != -1 && (vks & 0x0600) == 0) { /* on a key, at most with Shift (no Ctrl/Alt) */
    WORD vk = LOBYTE(vks);
    BOOL shift = (HIBYTE(vks) & 1) != 0;
    if (vk >= 'A' && vk <= 'Z' && (GetKeyState(VK_CAPITAL) & 1)) shift = !shift;
    WORD scan = (WORD)MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC, layout);
    WORD shift_scan = (WORD)MapVirtualKeyExW(VK_LSHIFT, MAPVK_VK_TO_VSC, layout);
    if (shift) {
      key_input(&in[0], VK_LSHIFT, shift_scan, 0);
      SendInput(1, in, sizeof(INPUT));
    }
    key_input(&in[0], vk, scan, ext);
    SendInput(1, in, sizeof(INPUT));
    Sleep(TYPE_HOLD_MS);
    key_input(&in[0], vk, scan, ext | KEYEVENTF_KEYUP);
    SendInput(1, in, sizeof(INPUT));
    if (shift) {
      key_input(&in[0], VK_LSHIFT, shift_scan, KEYEVENTF_KEYUP);
      SendInput(1, in, sizeof(INPUT));
    }
  } else {
    key_input(&in[0], 0, c, KEYEVENTF_UNICODE);
    key_input(&in[1], 0, c, KEYEVENTF_UNICODE | KEYEVENTF_KEYUP);
    SendInput(2, in, sizeof(INPUT));
  }
  Sleep(TYPE_GAP_MS);
}

static DWORD WINAPI type_thread(LPVOID arg) {
  (void)arg;
  for (;;) {
    WaitForSingleObject(type_event, INFINITE);
    for (;;) {
      WCHAR c;
      EnterCriticalSection(&type_lock);
      if (type_head == type_tail) {
        LeaveCriticalSection(&type_lock);
        break;
      }
      c = type_queue[type_head];
      type_head = (type_head + 1) % TYPE_QUEUE;
      LeaveCriticalSection(&type_lock);
      type_char(c);
    }
  }
  return 0;
}

static void queue_text(const unsigned char *p, int n) {
  EnterCriticalSection(&type_lock);
  for (int i = 0; i < n; i++) {
    int next = (type_tail + 1) % TYPE_QUEUE;
    if (next == type_head) break; /* full: the rest is dropped */
    type_queue[type_tail] = (WCHAR)rd16(p + 2 * i);
    type_tail = next;
  }
  LeaveCriticalSection(&type_lock);
  SetEvent(type_event);
}

/* ---- Whether a text box has the focus (RC_TEXT_WATCH / RC_TEXT_FOCUS / RC_TEXT_TAP) ---------------------
 * While the app asks, the foreground thread's text cursor (GetGUIThreadInfo) is checked a few times a
 * second, and the app is told when one appears, moves or goes: its sign that the keyboard is wanted.
 * A cursor counts as gone only after it stayed away for a moment, so a focus change inside a window
 * does not hide and show the keyboard. It also says when a tap (RC_TEXT_TAP) lands on the box with the
 * cursor and when the cursor moves to another box: the app opens a keyboard the user had closed. A window
 * whose program switched typing on (ime_input_active_prop) counts as a text box without a cursor. */
#define WATCH_MS 150
#define WATCH_GONE_POLLS 4
#define TAP_SETTLE_MS 100 /* the click reaches the program before the check */
#define TEXT_TAPPED 1     /* RC_TEXT_FOCUS [18]: the tap was on the box with the text cursor */
#define TEXT_OTHER_BOX 2  /* RC_TEXT_FOCUS [18]: the text cursor moved to another box */
static volatile LONG text_watch;
static volatile LONG tap_time; /* GetTickCount of the last RC_TEXT_TAP, 0 = none */
/* Our Wine (win32u) sets this on a top-level window when its program switches typing on (2) or off (1):
 * games that draw their own text boxes (Unreal, Unity, SDL) give the window an input context only while
 * one is selected, and show no text cursor. */
static const WCHAR ime_input_active_prop[] = L"__wine_ime_input_active";

/* Whether the mouse pointer (where the tap clicked) is on the window with the text cursor. */
static BOOL pointer_on_box(HWND caret_window) {
  POINT pt;
  if (!GetCursorPos(&pt)) return FALSE;
  HWND w = WindowFromPoint(pt);
  return w && (w == caret_window || IsChild(caret_window, w));
}

static DWORD WINAPI text_watch_thread(LPVOID arg) {
  (void)arg;
  int told = -1, gone = 0;
  RECT told_rect = {0};
  HWND told_window = NULL;
  struct sockaddr_in app = {0};
  app.sin_family = AF_INET;
  app.sin_port = htons(CLIENT_PORT);
  app.sin_addr.s_addr = inet_addr("127.0.0.1");
  for (;;) {
    Sleep(WATCH_MS);
    if (!text_watch) {
      told = -1;
      gone = 0;
      told_window = NULL;
      InterlockedExchange(&tap_time, 0);
      continue;
    }
    int active = 0;
    RECT r = {0};
    HWND window = NULL;
    HWND fg = GetForegroundWindow();
    DWORD tid = fg ? GetWindowThreadProcessId(fg, NULL) : 0;
    GUITHREADINFO gi = {.cbSize = sizeof gi};
    if (tid && GetGUIThreadInfo(tid, &gi) && gi.hwndCaret) {
      POINT a = {gi.rcCaret.left, gi.rcCaret.top}, b = {gi.rcCaret.right, gi.rcCaret.bottom};
      ClientToScreen(gi.hwndCaret, &a);
      ClientToScreen(gi.hwndCaret, &b);
      r.left = a.x;
      r.top = a.y;
      r.right = b.x > a.x ? b.x : a.x + 1;
      r.bottom = b.y > a.y ? b.y : a.y + 1;
      active = 1;
      window = gi.hwndCaret;
    } else if (fg) {
      HWND root = GetAncestor(fg, GA_ROOT);
      if (root && GetPropW(root, ime_input_active_prop) == (HANDLE)2 && GetWindowRect(root, &r)) {
        active = 1; /* the whole window stands for the text box */
        window = root;
      }
    }
    unsigned char flags = 0;
    LONG tap = tap_time;
    if (tap && GetTickCount() - (DWORD)tap >= TAP_SETTLE_MS) {
      InterlockedCompareExchange(&tap_time, 0, tap);
      if (active && pointer_on_box(window)) flags |= TEXT_TAPPED;
    }
    if (active && told == 1 && window != told_window) flags |= TEXT_OTHER_BOX;
    if (active) {
      gone = 0;
    } else if (told == 1 && ++gone < WATCH_GONE_POLLS) {
      continue;
    }
    if (!flags && active == told && (!active || memcmp(&r, &told_rect, sizeof r) == 0)) continue;
    if (server_sock == INVALID_SOCKET) continue;
    unsigned char pkt[PACKET_SIZE] = {0};
    pkt[0] = RC_TEXT_FOCUS;
    pkt[1] = (unsigned char)active;
    wr32(pkt + 2, (uint32_t)r.left);
    wr32(pkt + 6, (uint32_t)r.top);
    wr32(pkt + 10, (uint32_t)(r.right - r.left));
    wr32(pkt + 14, (uint32_t)(r.bottom - r.top));
    pkt[18] = flags;
    send_packet(pkt, &app, sizeof app);
    told = active;
    told_rect = r;
    told_window = window;
  }
  return 0;
}

static void handle_request(const unsigned char *req, const struct sockaddr_in *from, int from_len) {
  switch (req[0]) {
  case RC_EXIT:
    ExitProcess(0);
    break;
  case RC_EXEC: { /* [5] file length, [9] parameters length, [13] file, then parameters */
    int file_len = rd32(req + 5), params_len = rd32(req + 9);
    char *file = packet_string(req, 13, file_len);
    char *params = file ? packet_string(req, 13 + file_len, params_len) : NULL;
    if (file && params) ShellExecuteA(NULL, "open", file, params, NULL, SW_SHOWNORMAL);
    free(file);
    free(params);
    break;
  }
  case RC_KILL_PROCESS: { /* [1] name length, [5] name */
    char *name = packet_string(req, 5, rd32(req + 1));
    if (name) kill_process(name);
    free(name);
    break;
  }
  case RC_LIST_PROCESSES: {
    int count = 0;
    proc_info *list = list_processes(&count);
    for (int i = 0; i < count; i++) {
      unsigned char pkt[PACKET_SIZE] = {0};
      pkt[0] = RC_GET_PROCESS;
      wr32(pkt + 1, PACKET_SIZE);
      wr16(pkt + 5, (uint16_t)count);
      wr16(pkt + 7, (uint16_t)i);
      wr32(pkt + 9, list[i].pid);
      wr64(pkt + 13, list[i].memory);
      wr32(pkt + 21, list[i].affinity);
      pkt[25] = list[i].wow64;
      memcpy(pkt + 26, list[i].name, sizeof list[i].name);
      if (sendto(server_sock, (const char *)pkt, PACKET_SIZE, 0, (const struct sockaddr *)from, from_len) ==
          SOCKET_ERROR)
        break;
    }
    free(list);
    break;
  }
  case RC_SET_PROCESS_AFFINITY: { /* [5] pid (0 = by name), [9] mask, [13] name length, [14] name */
    DWORD pid = (DWORD)rd32(req + 5);
    DWORD mask = (DWORD)rd32(req + 9);
    int name_len = (signed char)req[13];
    if (pid == 0 && name_len > 0) {
      char *name = packet_string(req, 14, name_len);
      if (name) pid = pid_by_name(name);
      free(name);
    }
    HANDLE h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (h) {
      SetProcessAffinityMask(h, (DWORD_PTR)mask);
      CloseHandle(h);
    }
    break;
  }
  case RC_MOUSE_EVENT: { /* [5] flags, [9] dx, [11] dy, [13] wheel data, [15] 1 = report the cursor */
    mouse_event((DWORD)rd32(req + 5), (DWORD)(int)rd16(req + 9), (DWORD)(int)rd16(req + 11),
                (DWORD)(int)rd16(req + 13), 0);
    POINT pt;
    if (req[15] == 1 && GetCursorPos(&pt)) {
      unsigned char pkt[PACKET_SIZE] = {0};
      pkt[0] = RC_CURSOR_POS_FEEDBACK;
      wr16(pkt + 1, (uint16_t)pt.x);
      wr16(pkt + 3, (uint16_t)pt.y);
      send_packet(pkt, from, from_len);
    }
    break;
  }
  case RC_KEYBOARD_EVENT: /* [1] virtual key, [2] flags */
    keybd_event(req[1], 0, (DWORD)rd32(req + 2), 0);
    break;
  case RC_TYPE_TEXT: { /* [1] count, [2] UTF-16LE units */
    int n = req[1];
    if (n > (PACKET_SIZE - 2) / 2) n = (PACKET_SIZE - 2) / 2;
    queue_text(req + 2, n);
    break;
  }
  case RC_TEXT_WATCH: /* [1] on */
    InterlockedExchange(&text_watch, req[1] ? 1 : 0);
    break;
  case RC_TEXT_TAP: { /* answered by the text-cursor check once the click has landed */
    LONG now = (LONG)GetTickCount();
    InterlockedExchange(&tap_time, now ? now : 1);
    break;
  }
  case RC_BRING_TO_FRONT: { /* [1] name length, [5] name, then the window handle (0 = find by name) */
    int name_len = rd32(req + 1);
    char *name = packet_string(req, 5, name_len);
    if (name) bring_to_front(name, 5 + name_len + 8 <= PACKET_SIZE ? rd64(req + 5 + name_len) : 0);
    free(name);
    break;
  }
  default:
    break;
  }
}

/* One server run: bind 127.0.0.1:7946, send INIT, answer requests until a receive fails. */
static void run_server(void) {
  WSADATA wsa;
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return;

  struct sockaddr_in server = {0}, client = {0};
  server.sin_family = AF_INET;
  server.sin_port = htons(SERVER_PORT);
  server.sin_addr.s_addr = inet_addr("127.0.0.1");
  client.sin_family = AF_INET;
  client.sin_port = htons(CLIENT_PORT);
  client.sin_addr.s_addr = inet_addr("127.0.0.1");

  if (server_sock != INVALID_SOCKET) {
    closesocket(server_sock);
    server_sock = INVALID_SOCKET;
  }
  server_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (server_sock == INVALID_SOCKET) {
    WSACleanup();
    return;
  }
  int reuse = 1;
  if (setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof reuse) != SOCKET_ERROR &&
      bind(server_sock, (const struct sockaddr *)&server, sizeof server) != SOCKET_ERROR) {
    int client_len = sizeof client;
    unsigned char buf[PACKET_SIZE] = {RC_INIT};
    while (sendto(server_sock, (const char *)buf, PACKET_SIZE, 0, (const struct sockaddr *)&client, client_len) ==
           SOCKET_ERROR) {
    }
    for (;;) {
      memset(buf, 0, sizeof buf);
      if (recvfrom(server_sock, (char *)buf, PACKET_SIZE, 0, (struct sockaddr *)&client, &client_len) ==
          SOCKET_ERROR)
        break;
      struct sockaddr_in from = client;
      handle_request(buf, &from, client_len);
    }
  }
  closesocket(server_sock);
  server_sock = INVALID_SOCKET;
  WSACleanup();
}

static DWORD WINAPI server_thread(LPVOID arg) {
  (void)arg;
  for (;;) {
    run_server();
    Sleep(100);
  }
  return 0;
}

/* Every second: processes newer than this one (pid > ours) get the affinity mask once each. Returns
 * when two passes in a row found none of them, i.e. the game and everything it started are gone. */
static void watch_child_processes(int affinity) {
  DWORD self = GetCurrentProcessId();
  DWORD *seen = NULL;
  int nseen = 0, idle = 0;
  for (;;) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32 pe = {.dwSize = sizeof pe};
    if (snap == INVALID_HANDLE_VALUE || !Process32First(snap, &pe)) {
      if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
      idle = 0;
      Sleep(1000);
      continue;
    }
    int next_idle;
    for (;;) {
      DWORD pid = pe.th32ProcessID;
      if (pid > self) {
        if (affinity <= 0) { /* nothing to pin: only whether such a process exists matters */
          idle = 0;
          break;
        }
        idle = 0;
        int known = 0;
        for (int i = 0; i < nseen; i++)
          if (seen[i] == pid) {
            known = 1;
            break;
          }
        if (!known) {
          DWORD *grown = realloc(seen, sizeof *seen * (size_t)(nseen + 1));
          if (grown) {
            seen = grown;
            seen[nseen++] = pid;
          }
          HANDLE h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_INFORMATION, FALSE, pid);
          if (h) {
            SetProcessAffinityMask(h, (DWORD_PTR)(intptr_t)affinity);
            CloseHandle(h);
          }
        }
      }
      if (!Process32Next(snap, &pe)) break;
    }
    CloseHandle(snap);
    next_idle = idle + 1;
    if (idle > 1) break;
    Sleep(1000);
    idle = next_idle;
  }
  free(seen);
}

/* winhandler.exe [/affinity <hex mask>] [/dir <folder>] [program [args...]]: the options come in pairs
 * before the program; with no program it starts wfm.exe. The arguments are passed on joined by single
 * spaces, as the original did. */
int main(int argc, char **argv) {
  int affinity = 0;
  const char *dir = NULL;
  const char *program = "wfm.exe";
  int args_from = argc;
  /* At most argc / 2 option pairs; a pair's value may be argv[argc] (NULL), as in the original. */
  for (int i = 1, pairs = 0; argc > 1;) {
    if (strcmp(argv[i], "/affinity") == 0 || strcmp(argv[i], "/dir") == 0) {
      const char *value = argv[i + 1];
      if (argv[i][1] == 'a') {
        if (value) affinity = (int)strtol(value, NULL, 16);
      } else {
        dir = value;
      }
      i += 2;
      if (++pairs == argc / 2) {
        args_from = i;
        break;
      }
    } else {
      program = argv[i];
      args_from = i + 1;
      break;
    }
  }

  char *params = NULL;
  if (args_from < argc) {
    size_t len = 0;
    for (int k = args_from; k < argc; k++) len += strlen(argv[k]) + 1;
    params = malloc(len);
    if (params) {
      char *p = params;
      for (int k = args_from; k < argc; k++) {
        if (k != args_from) *p++ = ' ';
        size_t n = strlen(argv[k]);
        memcpy(p, argv[k], n);
        p += n;
      }
      *p = '\0';
    }
  }

  InitializeCriticalSection(&type_lock);
  type_event = CreateEventW(NULL, FALSE, FALSE, NULL);
  CreateThread(NULL, 0, type_thread, NULL, 0, NULL);
  CreateThread(NULL, 0, text_watch_thread, NULL, 0, NULL);
  CreateThread(NULL, 0, server_thread, NULL, 0, NULL);

  SHELLEXECUTEINFOA sei = {0};
  sei.cbSize = sizeof sei;
  sei.fMask = SEE_MASK_NOCLOSEPROCESS;
  sei.lpFile = program;
  sei.lpParameters = params;
  sei.lpDirectory = dir;
  sei.nShow = SW_SHOW;
  ShellExecuteExA(&sei);

  watch_child_processes(affinity);
  return 0;
}
