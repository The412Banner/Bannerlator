// ARM64EC / FEXCore / Box64 / Wine-safe IAT + GetProcAddress NGX hook engine.
// Installed inside nvapi64.dll so that when nvsdk_ngx.lib (inside Cyberpunk 2077's
// sl.common.dll, RDR2.exe, etc.) tries to locate, signature-verify, and load
// nvngx.dll / _nvngx.dll, it cleanly passes WinVerifyTrust + CryptQueryObject
// and loads our C:\windows\system32\_nvngx.dll bridge without touching game folders
// or patching executable machine code (100% safe on ARM64EC thunks).
#pragma once

#include <windows.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <wchar.h>
#include <stdio.h>

#ifndef FILE_ATTRIBUTE_ARCHIVE
#define FILE_ATTRIBUTE_ARCHIVE 0x20
#endif

// Minimal WinTrust & Crypt32 definitions (avoid linking wintrust.lib / crypt32.lib)
typedef struct WlWintrustFileInfo {
    DWORD   cbStruct;
    LPCWSTR pcwszFilePath;
    HANDLE  hFile;
    GUID   *pgKnownSubject;
} WlWintrustFileInfo;

typedef struct WlWintrustData {
    DWORD cbStruct;
    LPVOID pPolicyCallbackData;
    LPVOID pSIPClientData;
    DWORD dwUIChoice;
    DWORD fdwRevocationChecks;
    DWORD dwUnionChoice; /* 1 = WTD_CHOICE_FILE */
    union {
        WlWintrustFileInfo *pFile;
        void *pOther;
    } u;
    DWORD dwStateAction; /* 1 = VERIFY, 2 = CLOSE */
    HANDLE hWVTStateData;
    WCHAR *pwszURLReference;
    DWORD dwProvFlags;
    DWORD dwUIContext;
    void *pSignatureSettings;
} WlWintrustData;

typedef HMODULE (WINAPI *PFN_LoadLibraryW)(LPCWSTR);
typedef HMODULE (WINAPI *PFN_LoadLibraryA)(LPCSTR);
typedef HMODULE (WINAPI *PFN_LoadLibraryExW)(LPCWSTR, HANDLE, DWORD);
typedef HMODULE (WINAPI *PFN_LoadLibraryExA)(LPCSTR, HANDLE, DWORD);
typedef FARPROC (WINAPI *PFN_GetProcAddress)(HMODULE, LPCSTR);
typedef DWORD   (WINAPI *PFN_GetFileAttributesW)(LPCWSTR);
typedef BOOL    (WINAPI *PFN_GetFileAttributesExW)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
typedef HANDLE  (WINAPI *PFN_CreateFileW)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef LONG    (WINAPI *PFN_WinVerifyTrust)(HWND, GUID *, LPVOID);
typedef BOOL    (WINAPI *PFN_CryptQueryObject)(DWORD, const void *, DWORD, DWORD, DWORD, DWORD *, DWORD *, DWORD *, void *, void *, const void **);
typedef LSTATUS (WINAPI *PFN_RegOpenKeyExW)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY);
typedef LSTATUS (WINAPI *PFN_RegEnumValueW)(HKEY, DWORD, LPWSTR, LPDWORD, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LSTATUS (WINAPI *PFN_RegQueryValueExW)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LSTATUS (WINAPI *PFN_RegCloseKey)(HKEY);

static HMODULE g_wl_self_mod = NULL;
static HMODULE g_wl_our_nvngx = NULL;
static DWORD   g_wl_tls_reent = TLS_OUT_OF_INDEXES;
static volatile LONG g_wl_hooks_installed = 0;
static CRITICAL_SECTION g_wl_hook_cs;
static int g_wl_hook_cs_ready = 0;
static WCHAR g_wl_signed_nv_dll[MAX_PATH] = {0};

static const HKEY k_wl_sig_hkey = (HKEY)(uintptr_t)0xFFFFFFFF13372137ULL;

static PFN_LoadLibraryW        o_LoadLibraryW = NULL;
static PFN_LoadLibraryA        o_LoadLibraryA = NULL;
static PFN_LoadLibraryExW      o_LoadLibraryExW = NULL;
static PFN_LoadLibraryExA      o_LoadLibraryExA = NULL;
static PFN_GetProcAddress      o_GetProcAddress = NULL;
static PFN_GetFileAttributesW  o_GetFileAttributesW = NULL;
static PFN_GetFileAttributesExW o_GetFileAttributesExW = NULL;
static PFN_CreateFileW         o_CreateFileW = NULL;
static PFN_WinVerifyTrust      o_WinVerifyTrust = NULL;
static PFN_CryptQueryObject    o_CryptQueryObject = NULL;
static PFN_RegOpenKeyExW       o_RegOpenKeyExW = NULL;
static PFN_RegEnumValueW       o_RegEnumValueW = NULL;
static PFN_RegQueryValueExW    o_RegQueryValueExW = NULL;
static PFN_RegCloseKey         o_RegCloseKey = NULL;

static void wl_hook_log(const char *msg) {
    if (!msg) return;
    HANDLE hf = CreateFileA("C:\\windows\\temp\\wl_fsr4_bridge.log",
                            FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(hf, msg, (DWORD)strlen(msg), &wr, NULL);
        WriteFile(hf, "\r\n", 2, &wr, NULL);
        CloseHandle(hf);
    }
}

static int wl_in_hook(void) {
    return (g_wl_tls_reent != TLS_OUT_OF_INDEXES) && (TlsGetValue(g_wl_tls_reent) != NULL);
}
static void wl_enter_hook(void) {
    if (g_wl_tls_reent != TLS_OUT_OF_INDEXES) TlsSetValue(g_wl_tls_reent, (LPVOID)1);
}
static void wl_leave_hook(void) {
    if (g_wl_tls_reent != TLS_OUT_OF_INDEXES) TlsSetValue(g_wl_tls_reent, NULL);
}

static const WCHAR *wl_basename_w(const WCHAR *path) {
    if (!path) return L"";
    const WCHAR *last = path;
    for (const WCHAR *p = path; *p; p++) {
        if (*p == L'\\' || *p == L'/') last = p + 1;
    }
    return last;
}

static const char *wl_basename_a(const char *path) {
    if (!path) return "";
    const char *last = path;
    for (const char *p = path; *p; p++) {
        if (*p == '\\' || *p == '/') last = p + 1;
    }
    return last;
}

// Matches nvngx.dll or _nvngx.dll (and NOT nvngx_dlss.dll / nvngx_dlssg.dll / nvngx_dlssd.dll)
static int wl_is_nvngx_core_w(const WCHAR *path) {
    const WCHAR *base = wl_basename_w(path);
    return _wcsicmp(base, L"nvngx.dll") == 0 ||
           _wcsicmp(base, L"_nvngx.dll") == 0 ||
           _wcsicmp(base, L"nvngx") == 0 ||
           _wcsicmp(base, L"_nvngx") == 0;
}

static int wl_is_nvngx_core_a(const char *path) {
    const char *base = wl_basename_a(path);
    return _stricmp(base, "nvngx.dll") == 0 ||
           _stricmp(base, "_nvngx.dll") == 0 ||
           _stricmp(base, "nvngx") == 0 ||
           _stricmp(base, "_nvngx") == 0;
}

static int wl_is_sig_target_w(const WCHAR *path) {
    if (!path) return 0;
    const WCHAR *base = wl_basename_w(path);
    if (wl_is_nvngx_core_w(base)) return 1;
    if (_wcsnicmp(base, L"amd_fidelityfx", 14) == 0) return 1;
    return 0;
}

static HMODULE wl_load_our_nvngx(void) {
    if (g_wl_our_nvngx) return g_wl_our_nvngx;
    if (!o_LoadLibraryW) return NULL;
    wl_enter_hook();
    HMODULE h = o_LoadLibraryW(L"C:\\windows\\system32\\_nvngx.dll");
    if (!h) h = o_LoadLibraryW(L"C:\\windows\\system32\\nvngx.dll");
    wl_leave_hook();
    if (h) g_wl_our_nvngx = h;
    return h;
}

static void wl_find_signed_nv_dll(void) {
    if (g_wl_signed_nv_dll[0]) return;
    WCHAR exe_dir[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameW(NULL, exe_dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    for (int i = (int)n - 1; i >= 0; i--) {
        if (exe_dir[i] == L'\\' || exe_dir[i] == L'/') {
            exe_dir[i + 1] = L'\0';
            break;
        }
    }
    static const WCHAR *const k_candidates[] = {
        L"nvngx_dlss.dll",
        L"sl.interposer.dll",
        L"sl.common.dll",
        L"sl.dlss.dll",
        L"nvngx_dlssg.dll",
    };
    PFN_GetFileAttributesW fnAttr = o_GetFileAttributesW ? o_GetFileAttributesW : GetFileAttributesW;
    for (size_t i = 0; i < sizeof(k_candidates) / sizeof(k_candidates[0]); i++) {
        WCHAR cand[MAX_PATH] = {0};
        _snwprintf(cand, MAX_PATH - 1, L"%ls%ls", exe_dir, k_candidates[i]);
        DWORD attr = fnAttr(cand);
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            wcsncpy(g_wl_signed_nv_dll, cand, MAX_PATH - 1);
            char logbuf[320];
            snprintf(logbuf, sizeof logbuf, "[nvapi] Found genuine NVIDIA-signed cert donor: %ls", k_candidates[i]);
            wl_hook_log(logbuf);
            return;
        }
    }
}

static void wl_patch_module_iat(HMODULE mod);

// ---- Hook implementations ----
static HMODULE WINAPI hk_LoadLibraryW(LPCWSTR lpName) {
    if (!wl_in_hook() && lpName && wl_is_nvngx_core_w(lpName)) {
        wl_hook_log("[nvapi] hk_LoadLibraryW intercepted nvngx -> _nvngx.dll");
        return wl_load_our_nvngx();
    }
    HMODULE h = o_LoadLibraryW ? o_LoadLibraryW(lpName) : NULL;
    if (h && !wl_in_hook()) {
        wl_enter_hook();
        wl_patch_module_iat(h);
        wl_leave_hook();
    }
    return h;
}

static HMODULE WINAPI hk_LoadLibraryA(LPCSTR lpName) {
    if (!wl_in_hook() && lpName && wl_is_nvngx_core_a(lpName)) {
        wl_hook_log("[nvapi] hk_LoadLibraryA intercepted nvngx -> _nvngx.dll");
        return wl_load_our_nvngx();
    }
    HMODULE h = o_LoadLibraryA ? o_LoadLibraryA(lpName) : NULL;
    if (h && !wl_in_hook()) {
        wl_enter_hook();
        wl_patch_module_iat(h);
        wl_leave_hook();
    }
    return h;
}

static HMODULE WINAPI hk_LoadLibraryExW(LPCWSTR lpName, HANDLE hFile, DWORD dwFlags) {
    if (!wl_in_hook() && lpName && wl_is_nvngx_core_w(lpName) &&
        !(dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE))) {
        wl_hook_log("[nvapi] hk_LoadLibraryExW intercepted nvngx -> _nvngx.dll");
        return wl_load_our_nvngx();
    }
    HMODULE h = o_LoadLibraryExW ? o_LoadLibraryExW(lpName, hFile, dwFlags) : NULL;
    if (h && !wl_in_hook() &&
        !(dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE))) {
        wl_enter_hook();
        wl_patch_module_iat(h);
        wl_leave_hook();
    }
    return h;
}

static HMODULE WINAPI hk_LoadLibraryExA(LPCSTR lpName, HANDLE hFile, DWORD dwFlags) {
    if (!wl_in_hook() && lpName && wl_is_nvngx_core_a(lpName) &&
        !(dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE))) {
        wl_hook_log("[nvapi] hk_LoadLibraryExA intercepted nvngx -> _nvngx.dll");
        return wl_load_our_nvngx();
    }
    HMODULE h = o_LoadLibraryExA ? o_LoadLibraryExA(lpName, hFile, dwFlags) : NULL;
    if (h && !wl_in_hook() &&
        !(dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE))) {
        wl_enter_hook();
        wl_patch_module_iat(h);
        wl_leave_hook();
    }
    return h;
}

static DWORD WINAPI hk_GetFileAttributesW(LPCWSTR lpFileName) {
    if (!wl_in_hook() && lpFileName && wl_is_nvngx_core_w(lpFileName)) {
        return FILE_ATTRIBUTE_ARCHIVE;
    }
    return o_GetFileAttributesW ? o_GetFileAttributesW(lpFileName) : INVALID_FILE_ATTRIBUTES;
}

static BOOL WINAPI hk_GetFileAttributesExW(LPCWSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInfo) {
    if (!wl_in_hook() && lpFileName && wl_is_nvngx_core_w(lpFileName)) {
        const WCHAR *target = g_wl_signed_nv_dll[0] ? g_wl_signed_nv_dll : L"C:\\windows\\system32\\_nvngx.dll";
        if (o_GetFileAttributesExW) return o_GetFileAttributesExW(target, fInfoLevelId, lpFileInfo);
    }
    return o_GetFileAttributesExW ? o_GetFileAttributesExW(lpFileName, fInfoLevelId, lpFileInfo) : FALSE;
}

static HANDLE WINAPI hk_CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                                    LPSECURITY_ATTRIBUTES lpSec, DWORD dwCreation, DWORD dwFlags, HANDLE hTmpl) {
    if (!wl_in_hook() && lpFileName && wl_is_nvngx_core_w(lpFileName) &&
        !(dwDesiredAccess & GENERIC_WRITE)) {
        const WCHAR *target = g_wl_signed_nv_dll[0] ? g_wl_signed_nv_dll : L"C:\\windows\\system32\\_nvngx.dll";
        return o_CreateFileW(target, dwDesiredAccess, dwShareMode, lpSec, dwCreation, dwFlags, hTmpl);
    }
    return o_CreateFileW ? o_CreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSec, dwCreation, dwFlags, hTmpl)
                         : INVALID_HANDLE_VALUE;
}

static LONG WINAPI hk_WinVerifyTrust(HWND hwnd, GUID *pgActionID, LPVOID pWVTData) {
    if (!wl_in_hook() && pWVTData) {
        WlWintrustData *data = (WlWintrustData *)pWVTData;
        if (data->dwUnionChoice == 1u && data->u.pFile && data->u.pFile->pcwszFilePath &&
            wl_is_sig_target_w(data->u.pFile->pcwszFilePath)) {
            wl_hook_log("[nvapi] hk_WinVerifyTrust -> ERROR_SUCCESS for nvngx");
            if (data->dwStateAction == 1u && g_wl_signed_nv_dll[0] && o_WinVerifyTrust) {
                WlWintrustData copy = *data;
                WlWintrustFileInfo fcopy = *data->u.pFile;
                fcopy.pcwszFilePath = g_wl_signed_nv_dll;
                copy.u.pFile = &fcopy;
                wl_enter_hook();
                LONG r = o_WinVerifyTrust(hwnd, pgActionID, &copy);
                wl_leave_hook();
                data->hWVTStateData = copy.hWVTStateData;
                if (r == ERROR_SUCCESS) return ERROR_SUCCESS;
            }
            return ERROR_SUCCESS;
        }
    }
    if (!o_WinVerifyTrust) {
        HMODULE hw = o_LoadLibraryW ? o_LoadLibraryW(L"wintrust.dll") : NULL;
        if (hw && o_GetProcAddress) o_WinVerifyTrust = (PFN_WinVerifyTrust)(void *)o_GetProcAddress(hw, "WinVerifyTrust");
    }
    return o_WinVerifyTrust ? o_WinVerifyTrust(hwnd, pgActionID, pWVTData) : ERROR_SUCCESS;
}

static BOOL WINAPI hk_CryptQueryObject(DWORD dwObjectType, const void *pvObject, DWORD dwExpectedContent,
                                       DWORD dwExpectedFormat, DWORD dwFlags, DWORD *pdwEncoding,
                                       DWORD *pdwContent, DWORD *pdwFormat, void *phCertStore,
                                       void *phMsg, const void **ppvContext) {
    if (!o_CryptQueryObject) {
        HMODULE hc = o_LoadLibraryW ? o_LoadLibraryW(L"crypt32.dll") : NULL;
        if (hc && o_GetProcAddress) o_CryptQueryObject = (PFN_CryptQueryObject)(void *)o_GetProcAddress(hc, "CryptQueryObject");
    }
    if (!o_CryptQueryObject) return FALSE;
    if (!wl_in_hook() && dwObjectType == 1u /* CERT_QUERY_OBJECT_FILE */ && pvObject) {
        const WCHAR *wpath = (const WCHAR *)pvObject;
        if (wl_is_sig_target_w(wpath) && g_wl_signed_nv_dll[0]) {
            wl_hook_log("[nvapi] hk_CryptQueryObject redirected nvngx -> signed NVIDIA donor");
            return o_CryptQueryObject(dwObjectType, g_wl_signed_nv_dll, dwExpectedContent, dwExpectedFormat,
                                      dwFlags, pdwEncoding, pdwContent, pdwFormat, phCertStore, phMsg, ppvContext);
        }
    }
    return o_CryptQueryObject(dwObjectType, pvObject, dwExpectedContent, dwExpectedFormat,
                              dwFlags, pdwEncoding, pdwContent, pdwFormat, phCertStore, phMsg, ppvContext);
}

static LSTATUS WINAPI hk_RegOpenKeyExW(HKEY hKey, LPCWSTR lpSubKey, DWORD ulOptions, REGSAM samDesired, PHKEY phkResult) {
    if (!wl_in_hook() && hKey == k_wl_sig_hkey && lpSubKey && phkResult) {
        // Child subkey opened relative to our synthetic signature-override key (e.g. NGXCore):
        // resolve against real HKLM\SOFTWARE\NVIDIA Corporation\Global\<subkey>
        WCHAR full[256];
        _snwprintf(full, 255, L"SOFTWARE\\NVIDIA Corporation\\Global\\%ls", lpSubKey);
        full[255] = L'\0';
        return o_RegOpenKeyExW ? o_RegOpenKeyExW(HKEY_LOCAL_MACHINE, full, ulOptions, samDesired, phkResult)
                               : ERROR_FILE_NOT_FOUND;
    }
    if (!wl_in_hook() && lpSubKey && phkResult &&
        (_wcsicmp(lpSubKey, L"SOFTWARE\\NVIDIA Corporation\\Global") == 0 ||
         _wcsicmp(lpSubKey, L"SYSTEM\\ControlSet001\\Services\\nvlddmkm") == 0 ||
         _wcsicmp(lpSubKey, L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm") == 0)) {
        *phkResult = k_wl_sig_hkey;
        return ERROR_SUCCESS;
    }
    return o_RegOpenKeyExW ? o_RegOpenKeyExW(hKey, lpSubKey, ulOptions, samDesired, phkResult) : ERROR_FILE_NOT_FOUND;
}

static LSTATUS WINAPI hk_RegEnumValueW(HKEY hKey, DWORD dwIndex, LPWSTR lpValueName, LPDWORD lpcchValueName,
                                       LPDWORD lpReserved, LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData) {
    if (hKey == k_wl_sig_hkey) {
        if (dwIndex != 0) return ERROR_NO_MORE_ITEMS;
        static const WCHAR k_guid[] = L"{41FCC608-8496-4DEF-B43E-7D9BD675A6FF}";
        DWORD len = (DWORD)wcslen(k_guid);
        if (!lpValueName || !lpcchValueName || !lpData || !lpcbData) return ERROR_INVALID_PARAMETER;
        if (*lpcchValueName <= len) { *lpcchValueName = len + 1; return ERROR_MORE_DATA; }
        memcpy(lpValueName, k_guid, (len + 1) * sizeof(WCHAR));
        *lpcchValueName = len;
        if (lpType) *lpType = REG_BINARY;
        if (*lpcbData < 1) { *lpcbData = 1; return ERROR_MORE_DATA; }
        lpData[0] = 0x01;
        *lpcbData = 1;
        return ERROR_SUCCESS;
    }
    return o_RegEnumValueW ? o_RegEnumValueW(hKey, dwIndex, lpValueName, lpcchValueName, lpReserved, lpType, lpData, lpcbData)
                           : ERROR_NO_MORE_ITEMS;
}

static LSTATUS WINAPI hk_RegQueryValueExW(HKEY hKey, LPCWSTR lpValueName, LPDWORD lpReserved,
                                          LPDWORD lpType, LPBYTE lpData, LPDWORD lpcbData) {
    if (hKey == k_wl_sig_hkey) {
        if (lpValueName && _wcsicmp(lpValueName, L"{41FCC608-8496-4DEF-B43E-7D9BD675A6FF}") == 0) {
            if (lpType) *lpType = REG_BINARY;
            if (!lpcbData) return ERROR_SUCCESS;
            if (!lpData) { *lpcbData = 1; return ERROR_SUCCESS; }
            if (*lpcbData < 1) { *lpcbData = 1; return ERROR_MORE_DATA; }
            lpData[0] = 0x01;
            *lpcbData = 1;
            return ERROR_SUCCESS;
        }
        return ERROR_FILE_NOT_FOUND;
    }
    return o_RegQueryValueExW ? o_RegQueryValueExW(hKey, lpValueName, lpReserved, lpType, lpData, lpcbData)
                              : ERROR_FILE_NOT_FOUND;
}

static LSTATUS WINAPI hk_RegCloseKey(HKEY hKey) {
    if (hKey == k_wl_sig_hkey) return ERROR_SUCCESS;
    return o_RegCloseKey ? o_RegCloseKey(hKey) : ERROR_SUCCESS;
}

static FARPROC WINAPI hk_GetProcAddress(HMODULE hMod, LPCSTR lpProcName) {
    FARPROC orig = o_GetProcAddress ? o_GetProcAddress(hMod, lpProcName) : NULL;
    if (!orig || wl_in_hook() || !lpProcName || ((uintptr_t)lpProcName < 0x10000u)) return orig;

    if (strcmp(lpProcName, "WinVerifyTrust") == 0) {
        if (!o_WinVerifyTrust) o_WinVerifyTrust = (PFN_WinVerifyTrust)(void *)orig;
        return (FARPROC)(void *)hk_WinVerifyTrust;
    }
    if (strcmp(lpProcName, "CryptQueryObject") == 0) {
        if (!o_CryptQueryObject) o_CryptQueryObject = (PFN_CryptQueryObject)(void *)orig;
        return (FARPROC)(void *)hk_CryptQueryObject;
    }
    if (strcmp(lpProcName, "LoadLibraryW") == 0) return (FARPROC)(void *)hk_LoadLibraryW;
    if (strcmp(lpProcName, "LoadLibraryA") == 0) return (FARPROC)(void *)hk_LoadLibraryA;
    if (strcmp(lpProcName, "LoadLibraryExW") == 0) return (FARPROC)(void *)hk_LoadLibraryExW;
    if (strcmp(lpProcName, "LoadLibraryExA") == 0) return (FARPROC)(void *)hk_LoadLibraryExA;
    if (strcmp(lpProcName, "GetFileAttributesW") == 0) return (FARPROC)(void *)hk_GetFileAttributesW;
    if (strcmp(lpProcName, "GetFileAttributesExW") == 0) return (FARPROC)(void *)hk_GetFileAttributesExW;
    if (strcmp(lpProcName, "CreateFileW") == 0) return (FARPROC)(void *)hk_CreateFileW;
    if (strcmp(lpProcName, "RegOpenKeyExW") == 0) return (FARPROC)(void *)hk_RegOpenKeyExW;
    if (strcmp(lpProcName, "RegEnumValueW") == 0) return (FARPROC)(void *)hk_RegEnumValueW;
    if (strcmp(lpProcName, "RegQueryValueExW") == 0) return (FARPROC)(void *)hk_RegQueryValueExW;
    if (strcmp(lpProcName, "RegCloseKey") == 0) return (FARPROC)(void *)hk_RegCloseKey;
    return orig;
}

static int wl_should_skip_module(HMODULE mod) {
    if (!mod || mod == g_wl_self_mod || mod == g_wl_our_nvngx) return 1;
    WCHAR path[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameW(mod, path, MAX_PATH);
    if (n == 0) return 1;
    const WCHAR *base = wl_basename_w(path);
    // Never patch core OS / Wine system DLLs to prevent recursion or loader side-effects
    if (_wcsicmp(base, L"ntdll.dll") == 0 ||
        _wcsicmp(base, L"kernel32.dll") == 0 ||
        _wcsicmp(base, L"kernelbase.dll") == 0 ||
        _wcsicmp(base, L"advapi32.dll") == 0 ||
        _wcsicmp(base, L"sechost.dll") == 0 ||
        _wcsicmp(base, L"wintrust.dll") == 0 ||
        _wcsicmp(base, L"crypt32.dll") == 0 ||
        _wcsicmp(base, L"ucrtbase.dll") == 0 ||
        _wcsicmp(base, L"msvcrt.dll") == 0 ||
        _wcsicmp(base, L"nvapi64.dll") == 0 ||
        _wcsicmp(base, L"_nvngx.dll") == 0 ||
        _wcsicmp(base, L"nvngx.dll") == 0 ||
        _wcsicmp(base, L"dxgi.dll") == 0 ||
        _wcsicmp(base, L"d3d12.dll") == 0 ||
        _wcsicmp(base, L"d3d12core.dll") == 0 ||
        _wcsicmp(base, L"d3d11.dll") == 0 ||
        _wcsicmp(base, L"vulkan-1.dll") == 0 ||
        _wcsicmp(base, L"winevulkan.dll") == 0) {
        return 1;
    }
    return 0;
}

static void *wl_hook_for_import(const char *funcName) {
    if (!funcName) return NULL;
    if (strcmp(funcName, "LoadLibraryW") == 0)         return (void *)hk_LoadLibraryW;
    if (strcmp(funcName, "LoadLibraryA") == 0)         return (void *)hk_LoadLibraryA;
    if (strcmp(funcName, "LoadLibraryExW") == 0)       return (void *)hk_LoadLibraryExW;
    if (strcmp(funcName, "LoadLibraryExA") == 0)       return (void *)hk_LoadLibraryExA;
    if (strcmp(funcName, "GetProcAddress") == 0)       return (void *)hk_GetProcAddress;
    if (strcmp(funcName, "GetFileAttributesW") == 0)   return (void *)hk_GetFileAttributesW;
    if (strcmp(funcName, "GetFileAttributesExW") == 0) return (void *)hk_GetFileAttributesExW;
    if (strcmp(funcName, "CreateFileW") == 0)          return (void *)hk_CreateFileW;
    if (strcmp(funcName, "WinVerifyTrust") == 0)       return (void *)hk_WinVerifyTrust;
    if (strcmp(funcName, "CryptQueryObject") == 0)     return (void *)hk_CryptQueryObject;
    if (strcmp(funcName, "RegOpenKeyExW") == 0)        return (void *)hk_RegOpenKeyExW;
    if (strcmp(funcName, "RegEnumValueW") == 0)        return (void *)hk_RegEnumValueW;
    if (strcmp(funcName, "RegQueryValueExW") == 0)     return (void *)hk_RegQueryValueExW;
    if (strcmp(funcName, "RegCloseKey") == 0)          return (void *)hk_RegCloseKey;
    return NULL;
}

static void wl_patch_module_iat(HMODULE mod) {
    if (wl_should_skip_module(mod)) return;
    uint8_t *base = (uint8_t *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    if (IsBadReadPtr(dos, sizeof *dos) || dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (IsBadReadPtr(nt, sizeof *nt) || nt->Signature != IMAGE_NT_SIGNATURE) return;

    IMAGE_DATA_DIRECTORY impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!impDir.VirtualAddress || !impDir.Size) return;
    IMAGE_IMPORT_DESCRIPTOR *desc = (IMAGE_IMPORT_DESCRIPTOR *)(base + impDir.VirtualAddress);

    for (; !IsBadReadPtr(desc, sizeof *desc) && desc->Name != 0; desc++) {
        if (!desc->OriginalFirstThunk || !desc->FirstThunk) continue;
        IMAGE_THUNK_DATA *origThunk = (IMAGE_THUNK_DATA *)(base + desc->OriginalFirstThunk);
        IMAGE_THUNK_DATA *iatThunk  = (IMAGE_THUNK_DATA *)(base + desc->FirstThunk);
        for (; origThunk->u1.AddressOfData != 0; origThunk++, iatThunk++) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME *ibn = (IMAGE_IMPORT_BY_NAME *)(base + origThunk->u1.AddressOfData);
            void *hookFn = wl_hook_for_import((const char *)ibn->Name);
            if (!hookFn) continue;
            void **slot = (void **)&iatThunk->u1.Function;
            if (*slot == hookFn) continue;
            DWORD oldProt = 0;
            if (VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &oldProt)) {
                *slot = hookFn;
                VirtualProtect(slot, sizeof(void *), oldProt, &oldProt);
            }
        }
    }
}

static int wl_is_arxan_protected_exe(void) {
    WCHAR exePath[MAX_PATH] = {0};
    if (!GetModuleFileNameW(NULL, exePath, MAX_PATH)) return 0;
    const WCHAR *base = wl_basename_w(exePath);
    return _wcsicmp(base, L"rdr2.exe") == 0 ||
           _wcsicmp(base, L"playrdr2.exe") == 0 ||
           _wcsicmp(base, L"gta5.exe") == 0;
}

// Bannerlator (after DroidDeck's DROIDDECK_UPSCALE_SIGFIX and d47ed325): WINLATOR_FSR4_SIGFIX=0 leaves the import tables
// and signature checks alone. Unset or 1: hooks installed, as v6 always does.
static int wl_sigfix_off(void) {
    char v[8];
    DWORD n = GetEnvironmentVariableA("WINLATOR_FSR4_SIGFIX", v, sizeof v);
    return n == 1 && v[0] == '0';
}

static void wl_install_ngx_hooks_once(void) {
    if (InterlockedCompareExchange(&g_wl_hooks_installed, 1, 0) != 0) return;
    if (wl_sigfix_off()) {
        wl_hook_log("[nvapi] WINLATOR_FSR4_SIGFIX=0: no import-table or signature hooks");
        return;
    }
    if (!g_wl_hook_cs_ready) { InitializeCriticalSection(&g_wl_hook_cs); g_wl_hook_cs_ready = 1; }
    g_wl_tls_reent = TlsAlloc();

    // RDR2 uses Arxan anti-tamper which terminates the game right after the loading screen
    // if its executable .text or IAT is modified. Rely cleanly on NGXCore registry keys +
    // EnableSignatureOverride ({41FCC608-...}=01) without touching RDR2.exe memory!
    if (wl_is_arxan_protected_exe()) {
        wl_hook_log("[nvapi] Arxan-protected game detected (RDR2) — skipping IAT/.text patching");
        return;
    }

    HMODULE hK32 = GetModuleHandleA("kernel32.dll");
    HMODULE hAdv = GetModuleHandleA("advapi32.dll");
    if (!hAdv) hAdv = LoadLibraryA("advapi32.dll");
    HMODULE hWt  = GetModuleHandleA("wintrust.dll");
    HMODULE hCr  = GetModuleHandleA("crypt32.dll");

    if (hK32) {
        o_LoadLibraryW         = (PFN_LoadLibraryW)(void *)GetProcAddress(hK32, "LoadLibraryW");
        o_LoadLibraryA         = (PFN_LoadLibraryA)(void *)GetProcAddress(hK32, "LoadLibraryA");
        o_LoadLibraryExW       = (PFN_LoadLibraryExW)(void *)GetProcAddress(hK32, "LoadLibraryExW");
        o_LoadLibraryExA       = (PFN_LoadLibraryExA)(void *)GetProcAddress(hK32, "LoadLibraryExA");
        o_GetProcAddress       = (PFN_GetProcAddress)(void *)GetProcAddress(hK32, "GetProcAddress");
        o_GetFileAttributesW   = (PFN_GetFileAttributesW)(void *)GetProcAddress(hK32, "GetFileAttributesW");
        o_GetFileAttributesExW = (PFN_GetFileAttributesExW)(void *)GetProcAddress(hK32, "GetFileAttributesExW");
        o_CreateFileW          = (PFN_CreateFileW)(void *)GetProcAddress(hK32, "CreateFileW");
    }
    if (hAdv) {
        o_RegOpenKeyExW    = (PFN_RegOpenKeyExW)(void *)GetProcAddress(hAdv, "RegOpenKeyExW");
        o_RegEnumValueW    = (PFN_RegEnumValueW)(void *)GetProcAddress(hAdv, "RegEnumValueW");
        o_RegQueryValueExW = (PFN_RegQueryValueExW)(void *)GetProcAddress(hAdv, "RegQueryValueExW");
        o_RegCloseKey      = (PFN_RegCloseKey)(void *)GetProcAddress(hAdv, "RegCloseKey");
    }
    if (hWt) o_WinVerifyTrust   = (PFN_WinVerifyTrust)(void *)GetProcAddress(hWt, "WinVerifyTrust");
    if (hCr) o_CryptQueryObject = (PFN_CryptQueryObject)(void *)GetProcAddress(hCr, "CryptQueryObject");

    wl_enter_hook();
    wl_find_signed_nv_dll();

    int patched = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me;
        memset(&me, 0, sizeof me);
        me.dwSize = sizeof me;
        if (Module32FirstW(snap, &me)) {
            do {
                if (!wl_should_skip_module(me.hModule)) {
                    wl_patch_module_iat(me.hModule);
                    patched++;
                }
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    } else {
        wl_patch_module_iat(GetModuleHandleW(NULL));
        patched = 1;
    }
    wl_leave_hook();

    char buf[128];
    snprintf(buf, sizeof buf, "[nvapi] Installed ARM64EC-safe NGX IAT hooks on %d modules", patched);
    wl_hook_log(buf);
}
