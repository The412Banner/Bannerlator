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
