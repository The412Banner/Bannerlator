/*
 * DInputRumbleTest: on-device check of DirectInput force feedback (never shipped in the APK).
 *
 * Opens a window, lists the attached game controllers, takes the first one that reports
 * DIDC_FORCEFEEDBACK, acquires it exclusively and plays a fixed sequence of effects (constant,
 * periodic, ramp, envelope, device gain, two effects at once, stop-all). Every step and HRESULT goes
 * on screen and into DInputRumbleTest.log next to the exe. Live pad input is shown so the input path
 * can be checked at the same time.
 *
 * Pad: A = run the sequence again, B = list the devices again. Keyboard: R = run, S = list, Esc = quit.
 *
 * Build: build.sh (mingw-w64, i686 + x86_64).
 */
#define DIRECTINPUT_VERSION 0x0800
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dinput.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#ifdef _WIN64
#define ARCH_NAME "x86_64"
#else
#define ARCH_NAME "i386"
#endif

#define MAX_LINES 400
#define LINE_LEN 200

static HWND g_hwnd;
static HFONT g_font, g_font_big;
static FILE *g_log;
static char g_lines[MAX_LINES][LINE_LEN];
static int g_nlines;
static char g_status[LINE_LEN] = "Starting";
static char g_input[LINE_LEN] = "";

static LPDIRECTINPUT8A g_di;
static LPDIRECTINPUTDEVICE8A g_dev;
static GUID g_dev_guid;
static int g_have_dev, g_acquired;
static DWORD g_axes[2];
static int g_naxes;
static BYTE g_prev_buttons[128];

/* ------------------------------------------------------------------ log */

static void out(const char *fmt, ...) {
    char buf[LINE_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    SYSTEMTIME t;
    GetLocalTime(&t);
    if (g_log) {
        fprintf(g_log, "%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, buf);
        fflush(g_log);
    }
    OutputDebugStringA(buf);
    if (g_nlines == MAX_LINES) {
        memmove(g_lines[0], g_lines[1], (MAX_LINES - 1) * LINE_LEN);
        g_nlines--;
    }
    lstrcpynA(g_lines[g_nlines++], buf, LINE_LEN);
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

static void status(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_status, sizeof g_status, fmt, ap);
    va_end(ap);
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

static const char *hr_name(HRESULT hr) {
    static char other[32];
    switch (hr) {
    case DI_OK: return "DI_OK";
    case S_FALSE: return "S_FALSE/DI_NOEFFECT";
    case DI_DOWNLOADSKIPPED: return "DI_DOWNLOADSKIPPED";
    case DI_EFFECTRESTARTED: return "DI_EFFECTRESTARTED";
    case DI_TRUNCATED: return "DI_TRUNCATED";
    case DI_TRUNCATEDANDRESTARTED: return "DI_TRUNCATEDANDRESTARTED";
    case DIERR_UNSUPPORTED: return "DIERR_UNSUPPORTED";
    case DIERR_INVALIDPARAM: return "DIERR_INVALIDPARAM";
    case DIERR_NOTACQUIRED: return "DIERR_NOTACQUIRED";
    case DIERR_NOTEXCLUSIVEACQUIRED: return "DIERR_NOTEXCLUSIVEACQUIRED";
    case DIERR_INPUTLOST: return "DIERR_INPUTLOST";
    case DIERR_OTHERAPPHASPRIO: return "DIERR_OTHERAPPHASPRIO";
    case DIERR_DEVICENOTREG: return "DIERR_DEVICENOTREG";
    case DIERR_NOTINITIALIZED: return "DIERR_NOTINITIALIZED";
    case DIERR_INCOMPLETEEFFECT: return "DIERR_INCOMPLETEEFFECT";
    case DIERR_NOTDOWNLOADED: return "DIERR_NOTDOWNLOADED";
    case DIERR_EFFECTPLAYING: return "DIERR_EFFECTPLAYING";
    case DIERR_DEVICEFULL: return "DIERR_DEVICEFULL";
    case DIERR_MOREDATA: return "DIERR_MOREDATA";
    case DIERR_NOINTERFACE: return "DIERR_NOINTERFACE";
    case DIERR_GENERIC: return "DIERR_GENERIC";
    }
    snprintf(other, sizeof other, "0x%08lx", (unsigned long)hr);
    return other;
}

static int check(const char *what, HRESULT hr) {
    out("  %s -> %s", what, hr_name(hr));
    return SUCCEEDED(hr);
}

/* ------------------------------------------------------------- devices */

typedef struct { int n, nff; } enum_ctx;

static BOOL CALLBACK list_dev(LPCDIDEVICEINSTANCEA d, LPVOID p) {
    enum_ctx *c = p;
    c->n++;
    out("  [%d] %s | product %s | VID %04lx PID %04lx | type 0x%08lx", c->n, d->tszInstanceName,
        d->tszProductName, (unsigned long)(d->guidProduct.Data1 & 0xffff),
        (unsigned long)(d->guidProduct.Data1 >> 16), (unsigned long)d->dwDevType);
    return DIENUM_CONTINUE;
}

static BOOL CALLBACK pick_ff(LPCDIDEVICEINSTANCEA d, LPVOID p) {
    enum_ctx *c = p;
    c->nff++;
    out("  force feedback: %s", d->tszInstanceName);
    if (!g_have_dev) {
        g_dev_guid = d->guidInstance;
        g_have_dev = 1;
    }
    return DIENUM_CONTINUE;
}

static BOOL CALLBACK list_actuator(LPCDIDEVICEOBJECTINSTANCEA o, LPVOID p) {
    (void)p;
    out("  actuator axis: %s (offset %lu)", o->tszName, (unsigned long)o->dwOfs);
    if (g_naxes < 2) g_axes[g_naxes++] = o->dwOfs;
    return DIENUM_CONTINUE;
}

static BOOL CALLBACK list_effect(LPCDIEFFECTINFOA e, LPVOID p) {
    (void)p;
    out("  effect: %s (type 0x%08lx)", e->tszName, (unsigned long)e->dwEffType);
    return DIENUM_CONTINUE;
}

static void release_device(void) {
    if (g_dev) {
        IDirectInputDevice8_Unacquire(g_dev);
        IDirectInputDevice8_Release(g_dev);
        g_dev = NULL;
    }
    g_have_dev = 0;
    g_acquired = 0;
    g_naxes = 0;
}

static void open_device(void) {
    release_device();
    out("== Game controllers (attached):");
    enum_ctx c = {0, 0};
    check("EnumDevices(GAMECTRL)", IDirectInput8_EnumDevices(g_di, DI8DEVCLASS_GAMECTRL, list_dev, &c,
                                                             DIEDFL_ATTACHEDONLY));
    if (!c.n) out("  none: the pad is not visible to DirectInput (check DirectInput visibility)");
    check("EnumDevices(GAMECTRL, FORCEFEEDBACK)",
          IDirectInput8_EnumDevices(g_di, DI8DEVCLASS_GAMECTRL, pick_ff, &c,
                                    DIEDFL_ATTACHEDONLY | DIEDFL_FORCEFEEDBACK));
    out("  %d controller(s), %d with force feedback", c.n, c.nff);
    if (!g_have_dev) {
        out("RESULT: no force-feedback controller. With Direct DInput off or DirectInput vibration off this is expected.");
        status("No force-feedback controller found (B / S = list again)");
        return;
    }
    if (!check("CreateDevice", IDirectInput8_CreateDevice(g_di, &g_dev_guid, &g_dev, NULL))) {
        g_dev = NULL;
        g_have_dev = 0;
        status("CreateDevice failed");
        return;
    }
    check("SetDataFormat(c_dfDIJoystick2)", IDirectInputDevice8_SetDataFormat(g_dev, &c_dfDIJoystick2));
    check("SetCooperativeLevel(EXCLUSIVE|FOREGROUND)",
          IDirectInputDevice8_SetCooperativeLevel(g_dev, g_hwnd, DISCL_EXCLUSIVE | DISCL_FOREGROUND));

    DIDEVCAPS caps = {sizeof caps};
    if (check("GetCapabilities", IDirectInputDevice8_GetCapabilities(g_dev, &caps)))
        out("  flags 0x%08lx%s | axes %lu buttons %lu povs %lu | FF sample period %lu, min time resolution %lu, driver %lu",
            (unsigned long)caps.dwFlags, (caps.dwFlags & DIDC_FORCEFEEDBACK) ? " (FORCEFEEDBACK)" : "",
            (unsigned long)caps.dwAxes, (unsigned long)caps.dwButtons, (unsigned long)caps.dwPOVs,
            (unsigned long)caps.dwFFSamplePeriod, (unsigned long)caps.dwFFMinTimeResolution,
            (unsigned long)caps.dwFFDriverVersion);

    check("EnumObjects(actuators)",
          IDirectInputDevice8_EnumObjects(g_dev, list_actuator, NULL, DIDFT_AXIS | DIDFT_FFACTUATOR));
    if (!g_naxes) {
        g_axes[0] = DIJOFS_X;
        g_axes[1] = DIJOFS_Y;
        g_naxes = 2;
        out("  no actuator axes listed, using X and Y");
    }
    check("EnumEffects(ALL)", IDirectInputDevice8_EnumEffects(g_dev, list_effect, NULL, DIEFT_ALL));

    DIPROPDWORD ac = {{sizeof ac, sizeof(DIPROPHEADER), 0, DIPH_DEVICE}, DIPROPAUTOCENTER_OFF};
    check("SetProperty(AUTOCENTER off)", IDirectInputDevice8_SetProperty(g_dev, DIPROP_AUTOCENTER, &ac.diph));
    DIPROPDWORD gain = {{sizeof gain, sizeof(DIPROPHEADER), 0, DIPH_DEVICE}, 10000};
    check("SetProperty(FFGAIN 10000)", IDirectInputDevice8_SetProperty(g_dev, DIPROP_FFGAIN, &gain.diph));
    status("Controller ready");
}

static int ensure_acquired(void) {
    if (!g_dev) return 0;
    if (g_acquired) return 1;
    HRESULT hr = IDirectInputDevice8_Acquire(g_dev);
    if (SUCCEEDED(hr)) {
        g_acquired = 1;
        out("  Acquire -> %s", hr_name(hr));
    }
    return g_acquired;
}

/* ------------------------------------------------------------- effects */

enum { K_CONST, K_SINE, K_SQUARE, K_RAMP, K_FADE, K_GAIN, K_TWO, K_STOPALL };

typedef struct {
    const char *name;
    int kind;
    int ms;
    LONG level;
} step_t;

static const step_t g_steps[] = {
    {"Constant force 100% (strong motor)", K_CONST, 1500, 10000},
    {"Constant force 40%", K_CONST, 1500, 4000},
    {"Sine 100%, 0.1 s period (buzz)", K_SINE, 1500, 10000},
    {"Square 70%, 0.25 s period (pulses)", K_SQUARE, 2000, 7000},
    {"Ramp 0 -> 100% over 2 s", K_RAMP, 2000, 10000},
    {"Constant 100% with a 1.5 s fade-out", K_FADE, 2000, 10000},
    {"Device gain 50% + constant 100% (should feel half)", K_GAIN, 1500, 10000},
    {"Two effects at once: constant 60% + sine 60%", K_TWO, 1500, 6000},
    {"Stop all after 0.7 s of a 3 s effect (should stop early)", K_STOPALL, 3000, 10000},
};
#define NSTEPS ((int)(sizeof g_steps / sizeof g_steps[0]))

static LPDIRECTINPUTEFFECT g_fx[2];
static int g_step = -1;          /* -1 idle */
static int g_phase;              /* 0 = playing, 1 = pause */
static ULONGLONG g_phase_start;
static int g_stopall_sent;
static int g_ok_steps, g_fail_steps;

static LPDIRECTINPUTEFFECT make_effect(REFGUID type, void *params, DWORD params_size, int ms,
                                       DIENVELOPE *env) {
    LONG dir[2] = {1, 0};
    DIEFFECT e;
    memset(&e, 0, sizeof e);
    e.dwSize = sizeof e;
    e.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
    e.dwDuration = (DWORD)ms * 1000;
    e.dwSamplePeriod = 0;
    e.dwGain = 10000;
    e.dwTriggerButton = DIEB_NOTRIGGER;
    e.dwTriggerRepeatInterval = 0;
    e.cAxes = (DWORD)g_naxes;
    e.rgdwAxes = g_axes;
    e.rglDirection = dir;
    e.lpEnvelope = env;
    e.cbTypeSpecificParams = params_size;
    e.lpvTypeSpecificParams = params;
    e.dwStartDelay = 0;
    LPDIRECTINPUTEFFECT fx = NULL;
    HRESULT hr = IDirectInputDevice8_CreateEffect(g_dev, type, &e, &fx, NULL);
    out("  CreateEffect -> %s", hr_name(hr));
    if (FAILED(hr)) return NULL;
    return fx;
}

static void set_gain(DWORD g) {
    DIPROPDWORD p = {{sizeof p, sizeof(DIPROPHEADER), 0, DIPH_DEVICE}, g};
    char what[48];
    snprintf(what, sizeof what, "SetProperty(FFGAIN %lu)", (unsigned long)g);
    check(what, IDirectInputDevice8_SetProperty(g_dev, DIPROP_FFGAIN, &p.diph));
}

static void free_effects(void) {
    for (int i = 0; i < 2; i++)
        if (g_fx[i]) {
            IDirectInputEffect_Stop(g_fx[i]);
            IDirectInputEffect_Release(g_fx[i]);
            g_fx[i] = NULL;
        }
}

static void start_step(int i) {
    const step_t *s = &g_steps[i];
    out("== Step %d/%d: %s", i + 1, NSTEPS, s->name);
    status("Step %d/%d: %s", i + 1, NSTEPS, s->name);
    free_effects();
    g_stopall_sent = 0;
    DICONSTANTFORCE cf = {s->level};
    DIPERIODIC pe = {(DWORD)s->level, 0, 0, 100000};
    DIRAMPFORCE rf = {0, s->level};
    DIENVELOPE env = {sizeof env, 10000, 0, 0, 1500000};
    switch (s->kind) {
    case K_CONST:
    case K_STOPALL:
        g_fx[0] = make_effect(&GUID_ConstantForce, &cf, sizeof cf, s->ms, NULL);
        break;
    case K_SINE:
        g_fx[0] = make_effect(&GUID_Sine, &pe, sizeof pe, s->ms, NULL);
        break;
    case K_SQUARE:
        pe.dwPeriod = 250000;
        g_fx[0] = make_effect(&GUID_Square, &pe, sizeof pe, s->ms, NULL);
        break;
    case K_RAMP:
        g_fx[0] = make_effect(&GUID_RampForce, &rf, sizeof rf, s->ms, NULL);
        break;
    case K_FADE:
        g_fx[0] = make_effect(&GUID_ConstantForce, &cf, sizeof cf, s->ms, &env);
        break;
    case K_GAIN:
        set_gain(5000);
        g_fx[0] = make_effect(&GUID_ConstantForce, &cf, sizeof cf, s->ms, NULL);
        break;
    case K_TWO:
        g_fx[0] = make_effect(&GUID_ConstantForce, &cf, sizeof cf, s->ms, NULL);
        g_fx[1] = make_effect(&GUID_Sine, &pe, sizeof pe, s->ms, NULL);
        break;
    }
    int ok = g_fx[0] != NULL && (s->kind != K_TWO || g_fx[1] != NULL);
    for (int k = 0; k < 2; k++)
        if (g_fx[k] && !check("Start(1)", IDirectInputEffect_Start(g_fx[k], 1, 0))) ok = 0;
    if (ok) g_ok_steps++; else g_fail_steps++;
    g_phase = 0;
    g_phase_start = GetTickCount64();
}

static void end_step(void) {
    const step_t *s = &g_steps[g_step];
    if (g_fx[0]) {
        DWORD st = 0;
        if (SUCCEEDED(IDirectInputEffect_GetEffectStatus(g_fx[0], &st)))
            out("  effect status at the end: %s", (st & DIEGES_PLAYING) ? "playing" : "stopped");
    }
    free_effects();
    if (s->kind == K_GAIN) set_gain(10000);
    g_phase = 1;
    g_phase_start = GetTickCount64();
}

static void run_sequence(void) {
    if (!g_dev) {
        out("No force-feedback controller; press B / S to list again.");
        return;
    }
    if (!ensure_acquired()) {
        out("  Acquire failed (window not in front?), retrying when it is");
    }
    g_ok_steps = g_fail_steps = 0;
    g_step = 0;
    start_step(0);
}

static void tick_sequence(void) {
    if (g_step < 0) return;
    ULONGLONG now = GetTickCount64();
    const step_t *s = &g_steps[g_step];
    if (g_phase == 0) {
        if (s->kind == K_STOPALL && !g_stopall_sent && now - g_phase_start >= 700) {
            g_stopall_sent = 1;
            check("SendForceFeedbackCommand(STOPALL)",
                  IDirectInputDevice8_SendForceFeedbackCommand(g_dev, DISFFC_STOPALL));
        }
        if (now - g_phase_start >= (ULONGLONG)s->ms + 100) end_step();
    } else if (now - g_phase_start >= 700) {
        if (++g_step < NSTEPS) {
            start_step(g_step);
        } else {
            g_step = -1;
            out("RESULT: %d of %d steps started without an error%s", g_ok_steps, NSTEPS,
                g_fail_steps ? " (see the errors above)" : "");
            out("Did each step feel like its name? A / R = run again, B / S = list devices again.");
            status("Done: %d/%d steps OK. A = again, B = list devices", g_ok_steps, NSTEPS);
        }
    }
}

/* --------------------------------------------------------------- input */

static void poll_input(void) {
    if (!g_dev || !ensure_acquired()) return;
    IDirectInputDevice8_Poll(g_dev);
    DIJOYSTATE2 js;
    HRESULT hr = IDirectInputDevice8_GetDeviceState(g_dev, sizeof js, &js);
    if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) {
        g_acquired = 0;
        return;
    }
    if (FAILED(hr)) return;
    char b[96] = "";
    int n = 0;
    for (int i = 0; i < 32 && n < 80; i++)
        if (js.rgbButtons[i] & 0x80) n += snprintf(b + n, sizeof b - n, "%d ", i);
    snprintf(g_input, sizeof g_input, "Pad: X %ld Y %ld RX %ld RY %ld Z %ld RZ %ld POV %ld | buttons: %s",
             js.lX, js.lY, js.lRx, js.lRy, js.lZ, js.lRz, (long)js.rgdwPOV[0], n ? b : "-");
    int a = (js.rgbButtons[0] & 0x80) && !(g_prev_buttons[0] & 0x80);
    int bb = (js.rgbButtons[1] & 0x80) && !(g_prev_buttons[1] & 0x80);
    memcpy(g_prev_buttons, js.rgbButtons, sizeof g_prev_buttons);
    InvalidateRect(g_hwnd, NULL, FALSE);
    if (a && g_step < 0) run_sequence();
    if (bb && g_step < 0) open_device();
}

/* -------------------------------------------------------------- window */

static void paint(HWND h) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    HGDIOBJ oldbmp = SelectObject(mem, bmp);
    HBRUSH bg = CreateSolidBrush(RGB(18, 18, 24));
    FillRect(mem, &rc, bg);
    DeleteObject(bg);
    SetBkMode(mem, TRANSPARENT);

    HGDIOBJ oldf = SelectObject(mem, g_font_big);
    SetTextColor(mem, RGB(120, 220, 255));
    TextOutA(mem, 12, 8, g_status, lstrlenA(g_status));
    SelectObject(mem, g_font);
    SetTextColor(mem, RGB(255, 210, 120));
    TextOutA(mem, 12, 44, g_input, lstrlenA(g_input));

    TEXTMETRICA tm;
    GetTextMetricsA(mem, &tm);
    int lh = tm.tmHeight + 2, top = 76;
    int fit = (rc.bottom - top) / lh;
    int first = g_nlines > fit ? g_nlines - fit : 0;
    for (int i = first; i < g_nlines; i++) {
        const char *l = g_lines[i];
        COLORREF col = RGB(220, 220, 220);
        if (!strncmp(l, "==", 2)) col = RGB(140, 255, 160);
        else if (!strncmp(l, "RESULT", 6)) col = RGB(255, 255, 120);
        else if (strstr(l, "DIERR_") || strstr(l, "failed")) col = RGB(255, 120, 120);
        SetTextColor(mem, col);
        TextOutA(mem, 12, top + (i - first) * lh, l, lstrlenA(l));
    }
    SelectObject(mem, oldf);
    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldbmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(h, &ps);
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_TIMER:
        poll_input();
        tick_sequence();
        return 0;
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) DestroyWindow(h);
        else if (w == 'R' && g_step < 0) run_sequence();
        else if (w == 'S' && g_step < 0) open_device();
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE) g_acquired = 0;
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint(h);
        return 0;
    case WM_DESTROY:
        free_effects();
        release_device();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show) {
    (void)prev;
    (void)cmd;
    (void)show;
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    char *slash = strrchr(path, '\\');
    if (n && slash) {
        lstrcpyA(slash + 1, "DInputRumbleTest.log");
        g_log = fopen(path, "a");
    }
    if (!g_log) {
        char tmp[MAX_PATH];
        GetTempPathA(MAX_PATH, tmp);
        lstrcatA(tmp, "DInputRumbleTest.log");
        g_log = fopen(tmp, "a");
    }

    g_font = CreateFontA(-18, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Tahoma");
    g_font_big = CreateFontA(-26, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Tahoma");

    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "DInputRumbleTest";
    RegisterClassA(&wc);
    g_hwnd = CreateWindowA("DInputRumbleTest", "DirectInput rumble test (" ARCH_NAME ")",
                           WS_OVERLAPPEDWINDOW | WS_VISIBLE, 20, 20, 1180, 660, NULL, NULL, inst, NULL);
    ShowWindow(g_hwnd, SW_MAXIMIZE);
    UpdateWindow(g_hwnd);
    SetForegroundWindow(g_hwnd);

    out("== DirectInput rumble test, %s build", ARCH_NAME);
    if (!check("DirectInput8Create",
               DirectInput8Create(inst, DIRECTINPUT_VERSION, &IID_IDirectInput8A, (void **)&g_di, NULL))) {
        status("DirectInput8Create failed");
    } else {
        open_device();
        if (g_dev) {
            out("Starting the sequence in 2 s. Hold the controller.");
            status("Starting in 2 s, hold the controller");
        }
    }
    SetTimer(g_hwnd, 1, 16, NULL);
    ULONGLONG t0 = GetTickCount64();
    int started = 0;
    MSG msg;
    for (;;) {
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) goto done;
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (!started && g_dev && GetTickCount64() - t0 >= 2000) {
            started = 1;
            run_sequence();
        }
        MsgWaitForMultipleObjects(0, NULL, FALSE, 16, QS_ALLINPUT);
    }
done:
    if (g_di) IDirectInput8_Release(g_di);
    out("== exit");
    if (g_log) fclose(g_log);
    return 0;
}
