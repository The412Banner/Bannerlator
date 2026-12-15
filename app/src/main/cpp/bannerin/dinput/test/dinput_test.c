/*
 * dinput_test.exe <control file> v8|v7|real
 *
 * The BANNERIN-DInput end-to-end test under Wine. The DLLs under test (dinput8.dll / dinput.dll) sit
 * next to this program and are loaded by name (WINEDLLOVERRIDES forces native, as the app does).
 *
 *   v8, v7  Wine's DirectInput is the stand-in of mock_dinput.c (BANNERIN_DINPUT_WINE8 / _WINE7),
 *           which lists a keyboard and the slot-0 pad as Wine lists winebus' gamepad and answers with
 *           a marker state. The feeder (feeder/, the app's writer engine) publishes scripted pad
 *           states into the slot file; every value the test reads is checked against the value
 *           computed here, independently of the DLL, from the same state with the arithmetic of
 *           SDL 2.32.6, winebus and Wine's DirectInput (see ../src/hid.rs and ../src/scale.rs for
 *           where each step comes from). Also: device wrapping only for the pad, forwarding of the
 *           rest, buffered data incl. taps between polls, the live switch to Wine's path and back,
 *           range / dead zone properties, event notification, Unacquire, the COM class factory,
 *           EnumDevicesBySemantics (v8) and the A interfaces (v7).
 *           Force feedback (v8; v7: the A interfaces and DirectInput 5 structs): the DLL offers it on
 *           the pad while DirectInput vibration is on (control block ff_mode, BANNERIN_DINPUT_FF) and
 *           Wine's device (the stand-in, like winexinput's &IG_ device) has none: capabilities,
 *           actuators, effect types, effect objects and their return codes, commands, properties,
 *           the live switch; the effects' BXR1 rumble datagrams are received here on
 *           BANNERIN_XINPUT_RUMBLE_PORT. Off: Wine's answers. A Wine device with force feedback of
 *           its own (MOCK_PAD_FF=1): left to it.
 *   real    Wine's real builtin DirectInput, renamed next to the DLLs (the app's layout): the
 *           keyboard through dinput8.dll and dinput.dll, created, acquired and read.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define DIRECTINPUT_VERSION 0x0800
#include <winsock2.h>
#include <windows.h>
#include <initguid.h>
#include <dinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

DEFINE_GUID(MOCK_PAD_INSTANCE, 0x8badf00d, 0x1234, 0x5678, 0x90, 0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67);
DEFINE_GUID(PID_DRIVER, 0xeec6993a, 0xb3fd, 0x11d2, 0xa9, 0x16, 0x00, 0xc0, 0x4f, 0xb9, 0x86, 0x38); /* IID_IDirectInputPIDDriver */

static int g_fail;
static HANDLE g_ctl = INVALID_HANDLE_VALUE;
static void *(WINAPI *g_mock_last)(void);

#define CHECK(c, ...)                                                    \
    do {                                                                 \
        if (!(c)) {                                                      \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                  \
            printf(__VA_ARGS__);                                         \
            printf("\n");                                                \
            g_fail++;                                                    \
        }                                                                \
    } while (0)

#define OK(...) printf("ok   " __VA_ARGS__), printf("\n")

static void step(unsigned n) {
    char buf[32];
    int len = snprintf(buf, sizeof buf, "%08u %08u\n", n, 99999999u - n);
    if (g_ctl == INVALID_HANDLE_VALUE) return;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    DWORD w;
    WriteFile(g_ctl, buf, (DWORD)len, &w, &ov);
    FlushFileBuffers(g_ctl);
    Sleep(30);
}

/* ---- the expected values: SDL 2.32.6 -> winebus' gamepad -> Wine's DirectInput ------------------- */

typedef struct { int lx, ly, rx, ry, lt, rt, hx, hy; unsigned buttons; } padst; /* canonical buttons */
enum { B_A, B_B, B_X, B_Y, B_TL, B_TR, B_SELECT, B_START, B_MODE, B_THUMBL, B_THUMBR };

static int muldiv(int a, int b, int c) {
    long long r;
    if (!c) return -1;
    if (c < 0) { a = -a; c = -c; }
    if ((a < 0 && b < 0) || (a >= 0 && b >= 0)) r = ((long long)a * b + c / 2) / c;
    else r = ((long long)a * b - c / 2) / c;
    if (r > 2147483647LL || r < -2147483647LL) return -1;
    return (int)r;
}

static int c_round_half(int n) { return n >= 0 ? (n + 1) / 2 : (n - 1) / 2; }

typedef struct { int lmin, lmax, rmin, rmax, dz, sat; } props;

static int scale_axis(int v, props p) { /* joystick_hid.c scale_axis_value (32-bit fields) */
    int lmin = p.lmin, lmax = p.lmax, pmin = p.rmin, pmax = p.rmax, lctr, pctr, t;
    pctr = pmin == 0 ? pmax >> 1 : c_round_half(pmin + pmax);
    lctr = lmin == 0 ? lmax >> 1 : c_round_half(lmin + lmax);
    t = v - lctr;
    if (t <= 0) {
        lmax = muldiv(lmin - lctr, p.dz, 10000);
        lmin = muldiv(lmin - lctr, p.sat, 10000);
        pmax = pctr;
    } else {
        lmin = muldiv(lmax - lctr, p.dz, 10000);
        lmax = muldiv(lmax - lctr, p.sat, 10000);
        pmin = pctr;
    }
    if (t <= lmin) return pmin;
    if (t >= lmax) return pmax;
    return pmin + muldiv(t - lmin, pmax - pmin, lmax - lmin);
}

static int sdl_trigger(int v255) { /* AxisCorrect then the 0..32767 trigger mapping, in float like SDL */
    int j = v255 * 257 - 32768;
    float n = (float)(j + 32768) / 65535.0f;
    return (int)(n * 32767.0f);
}

static int hat_of(int x, int y) {
    if (!x && !y) return 0;
    if (!x && y < 0) return 1;
    if (x > 0 && y < 0) return 2;
    if (x > 0 && !y) return 3;
    if (x > 0 && y > 0) return 4;
    if (!x && y > 0) return 5;
    if (x < 0 && y > 0) return 6;
    if (x < 0 && !y) return 7;
    return 8;
}

/* What DIJOYSTATE (c_dfDIJoystick) holds for a pad state. `ax` = props of X, `other` = of the rest. */
static void expect_joy(const padst *s, props ax, props other, DIJOYSTATE *o) {
    props trig = other;
    trig.lmin = 0; trig.lmax = 32767;
    props stick = other;
    stick.lmin = -32768; stick.lmax = 32767;
    props x = ax;
    x.lmin = -32768; x.lmax = 32767;
    memset(o, 0, sizeof *o);
    o->lX = scale_axis(s->lx, x);
    o->lY = scale_axis(-s->ly - 1, stick);
    o->lZ = scale_axis(sdl_trigger(s->lt), trig);
    o->lRx = scale_axis(s->rx, stick);
    o->lRy = scale_axis(-s->ry - 1, stick);
    o->lRz = scale_axis(sdl_trigger(s->rt), trig);
    int hat = hat_of(s->hx, s->hy);
    o->rgdwPOV[0] = hat ? (DWORD)((hat - 1) * 4500) : 0xffffffffu;
    o->rgdwPOV[1] = o->rgdwPOV[2] = o->rgdwPOV[3] = 0xffffffffu;
    static const int order[10] = {B_A, B_B, B_X, B_Y, B_TL, B_TR, B_SELECT, B_START, B_THUMBL, B_THUMBR};
    for (int i = 0; i < 10; i++) o->rgbButtons[i] = (s->buttons >> order[i]) & 1 ? 0x80 : 0;
    o->rgbButtons[10] = s->hy < 0 ? 0x80 : 0;
    o->rgbButtons[11] = s->hx > 0 ? 0x80 : 0;
    o->rgbButtons[12] = s->hy > 0 ? 0x80 : 0;
    o->rgbButtons[13] = s->hx < 0 ? 0x80 : 0;
}

static const props DEF = {0, 0, 0, 65535, 0, 10000};

static void dump_joy(const char *tag, const DIJOYSTATE *j) {
    printf("     %s: X %ld Y %ld Z %ld Rx %ld Ry %ld Rz %ld POV %ld/%ld buttons", tag, (long)j->lX, (long)j->lY, (long)j->lZ,
           (long)j->lRx, (long)j->lRy, (long)j->lRz, (long)j->rgdwPOV[0], (long)j->rgdwPOV[1]);
    for (int i = 0; i < 16; i++) printf(" %02x", j->rgbButtons[i]);
    printf("\n");
}

/* ---- data formats ---------------------------------------------------------------------------- */

static DIOBJECTDATAFORMAT g_joy_objs[44];
static DIDATAFORMAT g_joy = {sizeof(DIDATAFORMAT), sizeof(DIOBJECTDATAFORMAT), DIDF_ABSAXIS, sizeof(DIJOYSTATE), 44, g_joy_objs};
static DIOBJECTDATAFORMAT g_kbd_objs[256];
static DIDATAFORMAT g_kbd = {sizeof(DIDATAFORMAT), sizeof(DIOBJECTDATAFORMAT), 0, 256, 256, g_kbd_objs};

static void init_formats(void) { /* Wine's dlls/dinput/data_formats.c c_dfDIJoystick / c_dfDIKeyboard */
    const GUID *g[8] = {&GUID_XAxis, &GUID_YAxis, &GUID_ZAxis, &GUID_RxAxis, &GUID_RyAxis, &GUID_RzAxis, &GUID_Slider, &GUID_Slider};
    for (int i = 0; i < 8; i++)
        g_joy_objs[i] = (DIOBJECTDATAFORMAT){g[i], (DWORD)(4 * i), DIDFT_OPTIONAL | DIDFT_AXIS | DIDFT_ANYINSTANCE, DIDOI_ASPECTPOSITION};
    for (int i = 0; i < 4; i++)
        g_joy_objs[8 + i] = (DIOBJECTDATAFORMAT){&GUID_POV, (DWORD)(32 + 4 * i), DIDFT_OPTIONAL | DIDFT_POV | DIDFT_ANYINSTANCE, 0};
    for (int i = 0; i < 32; i++)
        g_joy_objs[12 + i] = (DIOBJECTDATAFORMAT){NULL, (DWORD)(48 + i), DIDFT_OPTIONAL | DIDFT_BUTTON | DIDFT_ANYINSTANCE, 0};
    for (int i = 0; i < 256; i++)
        g_kbd_objs[i] = (DIOBJECTDATAFORMAT){&GUID_Key, (DWORD)i, DIDFT_OPTIONAL | DIDFT_BUTTON | DIDFT_MAKEINSTANCE(i), 0};
}

/* ---- helpers ----------------------------------------------------------------------------------- */

static int read_joy(IDirectInputDevice8W *d, DIJOYSTATE *j) {
    HRESULT hr = IDirectInputDevice8_GetDeviceState(d, sizeof *j, j);
    if (FAILED(hr)) { printf("     GetDeviceState: %#lx\n", (unsigned long)hr); return 0; }
    return 1;
}

/* Poll until the state equals `want` (the feeder needs a moment), at most 3 s. */
static int wait_joy(IDirectInputDevice8W *d, const DIJOYSTATE *want, DIJOYSTATE *first_new, LONG first_new_lx) {
    DIJOYSTATE j;
    int seen_new = 0;
    for (int i = 0; i < 300; i++) {
        if (read_joy(d, &j)) {
            if (!seen_new && first_new && j.lX == first_new_lx) {
                *first_new = j;
                seen_new = 1;
            }
            if (!memcmp(&j, want, sizeof j)) return 1;
        }
        Sleep(10);
    }
    dump_joy("got ", &j);
    dump_joy("want", want);
    return 0;
}

static int is_mock_state(const void *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (((const BYTE *)p)[i] != 0x5a) return 0;
    return 1;
}

typedef struct { DWORD ofs, data, time, seq; } ev;

static int drain(IDirectInputDevice8W *d, ev *out, int max) {
    DIDEVICEOBJECTDATA buf[64];
    DWORD n = 64;
    HRESULT hr = IDirectInputDevice8_GetDeviceData(d, sizeof buf[0], buf, &n, 0);
    if (FAILED(hr)) { printf("     GetDeviceData: %#lx\n", (unsigned long)hr); return -1; }
    int k = 0;
    for (DWORD i = 0; i < n && k < max; i++, k++) out[k] = (ev){buf[i].dwOfs, buf[i].dwData, buf[i].dwTimeStamp, buf[i].dwSequence};
    return k;
}

static void *wrapped_check(void *dev, const char *what) {
    void *mock = g_mock_last ? g_mock_last() : NULL;
    CHECK(dev && dev != mock, "%s: expected the wrapper, got Wine's (mock) device %p", what, dev);
    if (dev && dev != mock) OK("%s is wrapped", what);
    return dev;
}

static BOOL CALLBACK count_dev(const DIDEVICEINSTANCEW *i, void *ctx) { (void)i; (*(int *)ctx)++; return DIENUM_CONTINUE; }

static int g_sem_seen;
static BOOL CALLBACK sem_cb(const DIDEVICEINSTANCEW *i, IDirectInputDevice8W *dev, DWORD f, DWORD r, void *ctx) {
    (void)i; (void)f; (void)r; (void)ctx;
    void *mock = g_mock_last ? g_mock_last() : NULL;
    CHECK(dev && (void *)dev != mock, "EnumDevicesBySemantics handed out Wine's device");
    g_sem_seen++;
    return DIENUM_CONTINUE;
}


/* ---- force feedback ------------------------------------------------------------------------------ */

static SOCKET g_udp = INVALID_SOCKET;

static int udp_open(void) {
    const char *p = getenv("BANNERIN_XINPUT_RUMBLE_PORT");
    int port = p ? atoi(p) : 0;
    if (port <= 0) { printf("     no BANNERIN_XINPUT_RUMBLE_PORT\n"); return 0; }
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w)) return 0;
    g_udp = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_udp == INVALID_SOCKET) return 0;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(g_udp, (struct sockaddr *)&a, sizeof a)) { printf("     bind 127.0.0.1:%d failed: %d\n", port, WSAGetLastError()); return 0; }
    return 1;
}

typedef struct { int strong, weak, n; } rumble;

/* one BXR1 datagram within `ms` (well-formed, slot 0, 1500 ms) */
static int udp_recv(int ms, rumble *r) {
    fd_set fs;
    FD_ZERO(&fs);
    FD_SET(g_udp, &fs);
    struct timeval tv = {ms / 1000, (ms % 1000) * 1000};
    if (select(0, &fs, NULL, NULL, &tv) <= 0) return 0;
    unsigned char b[64];
    int n = recv(g_udp, (char *)b, sizeof b, 0);
    /* 12 bytes as BANNERIN-XInput's, plus the source byte 2 (this DLL) for the app's report */
    if (n != 13 || b[0] != 14 || memcmp(b + 1, "BXR1", 4) || b[5] != 0 || (b[10] | b[11] << 8) != 1500 || b[12] != 2) {
        printf("     malformed datagram (%d bytes)\n", n);
        r->strong = r->weak = -1;
        return 1;
    }
    r->strong = b[6] | b[7] << 8;
    r->weak = b[8] | b[9] << 8;
    return 1;
}

static void udp_drain(void) {
    rumble r;
    while (udp_recv(0, &r)) {}
}

/* Wait up to 2 s for a datagram with these motors (-1 = any value); prints what came. */
static int expect_rumble(int strong, int weak, const char *what) {
    rumble r = {-1, -1, 0};
    DWORD t0 = GetTickCount();
    int seen = 0;
    while (GetTickCount() - t0 < 2000) {
        if (!udp_recv(50, &r)) continue;
        seen++;
        if ((strong < 0 || r.strong == strong) && (weak < 0 || r.weak == weak)) {
            OK("%s: BXR1 strong %d weak %d", what, r.strong, r.weak);
            return 1;
        }
    }
    CHECK(0, "%s: no datagram with strong %d weak %d (%d seen, last %d/%d)", what, strong, weak, seen, r.strong, r.weak);
    return 0;
}

/* No non-zero datagram for `ms`. */
static int expect_quiet(int ms, const char *what) {
    rumble r;
    DWORD t0 = GetTickCount();
    while (GetTickCount() - t0 < (DWORD)ms) {
        if (udp_recv(20, &r) && (r.strong || r.weak)) {
            CHECK(0, "%s: datagram %d/%d", what, r.strong, r.weak);
            return 0;
        }
    }
    OK("%s: no rumble for %d ms", what, ms);
    return 1;
}

/* the engine's arithmetic (core/src/ff.rs) for a fast periodic effect, magnitude 10000, offset 0 */
static int fast_weak(int gain) {
    long long lvl = 1 + 32767 * 7 / 10; /* |Ls(0)| + 0.7 * Lu(10000) */
    long long share = lvl * 65535 / 32767;
    return (int)(share * gain / 65535);
}

typedef struct {
    DWORD axes[2];
    LONG dirs[2];
    DIENVELOPE env;
    union { DICONSTANTFORCE c; DIPERIODIC p; DIRAMPFORCE r; DICONDITION cond[2]; } ts;
    DIEFFECT e;
} effect_desc;

static void desc_init(effect_desc *d, DWORD ts_size) {
    memset(d, 0, sizeof *d);
    d->axes[0] = DIJOFS_X;
    d->axes[1] = DIJOFS_Y;
    d->dirs[0] = 1;
    d->e.dwSize = sizeof(DIEFFECT);
    d->e.dwFlags = DIEFF_OBJECTOFFSETS | DIEFF_CARTESIAN;
    d->e.dwDuration = INFINITE;
    d->e.dwGain = 10000;
    d->e.dwTriggerButton = DIEB_NOTRIGGER;
    d->e.cAxes = 2;
    d->e.rgdwAxes = d->axes;
    d->e.rglDirection = d->dirs;
    d->e.cbTypeSpecificParams = ts_size;
    d->e.lpvTypeSpecificParams = &d->ts;
}

static int g_enum_count, g_enum_names_ok;
static BOOL CALLBACK count_effects(const DIEFFECTINFOW *i, void *ctx) {
    (void)ctx;
    g_enum_count++;
    g_enum_names_ok &= i->dwSize == sizeof(DIEFFECTINFOW) && !wcsncmp(i->tszName, L"GUID_", 5);
    return DIENUM_CONTINUE;
}
static BOOL CALLBACK count_effects_a(const DIEFFECTINFOA *i, void *ctx) {
    (void)ctx;
    g_enum_count++;
    g_enum_names_ok &= i->dwSize == sizeof(DIEFFECTINFOA) && !strncmp(i->tszName, "GUID_", 5);
    return DIENUM_CONTINUE;
}

static int g_act, g_act_xy, g_axes_seen;
static BOOL CALLBACK count_actuators(const DIDEVICEOBJECTINSTANCEW *i, void *ctx) {
    (void)ctx;
    g_axes_seen++;
    int a = (i->dwType & DIDFT_FFACTUATOR) && (i->dwFlags & DIDOI_FFACTUATOR);
    g_act += a;
    if (a && i->wUsagePage == 1 && (i->wUsage == 0x30 || i->wUsage == 0x31)) g_act_xy++;
    return DIENUM_CONTINUE;
}

static int g_objs, g_trig;
static BOOL CALLBACK count_triggers(const DIDEVICEOBJECTINSTANCEW *i, void *ctx) {
    (void)ctx;
    g_objs++;
    g_trig += (DIDFT_GETTYPE(i->dwType) & DIDFT_BUTTON) && (i->dwType & DIDFT_FFEFFECTTRIGGER) && (i->dwFlags & DIDOI_FFEFFECTTRIGGER);
    return DIENUM_CONTINUE;
}

static IDirectInputEffect *g_created[8];
static int g_ncreated;
static BOOL CALLBACK collect_created(IDirectInputEffect *e, void *ctx) {
    (void)ctx;
    if (g_ncreated < 8) g_created[g_ncreated++] = e;
    return DIENUM_CONTINUE;
}

static DWORD ff_state(IDirectInputDevice8W *pad) {
    DWORD s = 0xdeadbeef;
    HRESULT hr = IDirectInputDevice8_GetForceFeedbackState(pad, &s);
    return hr == DI_OK ? s : (DWORD)hr;
}

static HRESULT get_dword(IDirectInputDevice8W *pad, REFGUID prop, DWORD *v) {
    DIPROPDWORD p = {{sizeof p, sizeof(DIPROPHEADER), 0, DIPH_DEVICE}, 0};
    HRESULT hr = IDirectInputDevice8_GetProperty(pad, prop, &p.diph);
    *v = p.dwData;
    return hr;
}

static HRESULT set_dword(IDirectInputDevice8W *pad, REFGUID prop, DWORD v) {
    DIPROPDWORD p = {{sizeof p, sizeof(DIPROPHEADER), 0, DIPH_DEVICE}, v};
    return IDirectInputDevice8_SetProperty(pad, prop, &p.diph);
}

static int has_ff(IDirectInputDevice8W *pad) {
    DIDEVCAPS c = {.dwSize = sizeof c};
    return IDirectInputDevice8_GetCapabilities(pad, &c) == DI_OK && (c.dwFlags & DIDC_FORCEFEEDBACK);
}

static IDirectInputDevice8W *new_pad(IDirectInput8W *di) {
    IDirectInputDevice8W *pad = NULL;
    HRESULT hr = IDirectInput8_CreateDevice(di, &MOCK_PAD_INSTANCE, &pad, NULL);
    CHECK(hr == DI_OK && pad, "pad CreateDevice %#lx", (unsigned long)hr);
    return pad;
}

/* EnumDevices with DIEDFL_FORCEFEEDBACK (how many games and the DirectX SDK samples look for a
 * force-feedback device): what is listed, and whether the pad comes with the PID driver GUID */
typedef struct { int n, pad, ffdrv; } ffenum;
static BOOL CALLBACK ff_enum_cb(const DIDEVICEINSTANCEW *i, void *ctx) {
    ffenum *e = ctx;
    e->n++;
    if (IsEqualGUID(&i->guidInstance, &MOCK_PAD_INSTANCE)) {
        e->pad++;
        if (IsEqualGUID(&i->guidFFDriver, &PID_DRIVER)) e->ffdrv++;
    }
    return DIENUM_CONTINUE;
}
static ffenum enum_ff(IDirectInput8W *di) {
    ffenum e = {0, 0, 0};
    HRESULT hr = IDirectInput8_EnumDevices(di, DI8DEVCLASS_ALL, ff_enum_cb, &e, DIEDFL_ATTACHEDONLY | DIEDFL_FORCEFEEDBACK);
    CHECK(hr == DI_OK, "EnumDevices(FORCEFEEDBACK) %#lx", (unsigned long)hr);
    return e;
}

static void test_ff_v8(IDirectInput8W *di) {
    HRESULT hr;
    CHECK(udp_open(), "the rumble listener");
    if (g_udp == INVALID_SOCKET) return;
    step(10); /* DirectInput vibration on */
    IDirectInputDevice8W *pad = new_pad(di);
    if (!pad) return;
    wrapped_check(pad, "pad (force feedback)");

    /* found the way games look for a force-feedback device */
    {
        ffenum fe = enum_ff(di);
        DIDEVICEINSTANCEW inst = {.dwSize = sizeof inst};
        hr = IDirectInputDevice8_GetDeviceInfo(pad, &inst);
        CHECK(fe.n == 1 && fe.pad == 1 && fe.ffdrv == 1, "EnumDevices(FORCEFEEDBACK), vibration on: %d listed, pad %d, with the PID driver %d (want the pad alone, with it)", fe.n, fe.pad, fe.ffdrv);
        CHECK(hr == DI_OK && IsEqualGUID(&inst.guidFFDriver, &PID_DRIVER), "GetDeviceInfo %#lx: guidFFDriver is not the PID driver", (unsigned long)hr);
        if (fe.n == 1 && fe.pad == 1 && fe.ffdrv == 1 && hr == DI_OK && IsEqualGUID(&inst.guidFFDriver, &PID_DRIVER))
            OK("EnumDevices with DIEDFL_FORCEFEEDBACK lists the pad, guidFFDriver = PID driver (list and GetDeviceInfo)");
    }

    /* capabilities: Wine's for a PID device (joystick_hid.c:2473-2492) */
    DIDEVCAPS caps = {.dwSize = sizeof caps};
    hr = IDirectInputDevice8_GetCapabilities(pad, &caps);
    DWORD want_flags = DIDC_ATTACHED | DIDC_EMULATED | DIDC_FORCEFEEDBACK | DIDC_STARTDELAY | DIDC_FFATTACK | DIDC_FFFADE | DIDC_SATURATION | DIDC_DEADBAND;
    int capsok = hr == DI_OK && caps.dwFlags == want_flags && caps.dwFFSamplePeriod == 1000000 && caps.dwFFMinTimeResolution == 1000000 &&
                 caps.dwHardwareRevision == 1 && caps.dwFFDriverVersion == 1 && caps.dwAxes == 6 && caps.dwButtons == 14;
    CHECK(capsok, "caps %#lx: flags %#lx (want %#lx), sample %lu, resolution %lu, hw %lu, driver %lu", (unsigned long)hr, (unsigned long)caps.dwFlags,
          (unsigned long)want_flags, (unsigned long)caps.dwFFSamplePeriod, (unsigned long)caps.dwFFMinTimeResolution,
          (unsigned long)caps.dwHardwareRevision, (unsigned long)caps.dwFFDriverVersion);
    if (capsok) OK("caps: DIDC_FORCEFEEDBACK + start delay, attack, fade, saturation, dead band; sample period / resolution 1000000, driver 1");
    DIDEVCAPS_DX3 c3 = {.dwSize = sizeof c3};
    hr = IDirectInputDevice8_GetCapabilities(pad, (DIDEVCAPS *)&c3);
    CHECK(hr == DI_OK && c3.dwFlags == want_flags, "DX3 caps %#lx flags %#lx", (unsigned long)hr, (unsigned long)c3.dwFlags);

    /* the X and Y axes are the actuators */
    g_act = g_act_xy = g_axes_seen = 0;
    hr = IDirectInputDevice8_EnumObjects(pad, count_actuators, NULL, DIDFT_AXIS);
    CHECK(hr == DI_OK && g_axes_seen == 6 && g_act == 2 && g_act_xy == 2, "EnumObjects: %d axes, %d actuators (%d X/Y)", g_axes_seen, g_act, g_act_xy);
    if (g_act == 2 && g_act_xy == 2) OK("EnumObjects: X and Y marked DIDFT_FFACTUATOR / DIDOI_FFACTUATOR, the other axes not");
    DIDEVICEOBJECTINSTANCEW oi = {.dwSize = sizeof oi};
    hr = IDirectInputDevice8_GetObjectInfo(pad, &oi, DIJOFS_Y, DIPH_BYOFFSET);
    CHECK(hr == DI_OK && (oi.dwType & DIDFT_FFACTUATOR) && (oi.dwFlags & DIDOI_FFACTUATOR), "GetObjectInfo(Y) %#lx type %#lx flags %#lx", (unsigned long)hr, (unsigned long)oi.dwType, (unsigned long)oi.dwFlags);
    hr = IDirectInputDevice8_GetObjectInfo(pad, &oi, DIJOFS_Z, DIPH_BYOFFSET);
    CHECK(hr == DI_OK && !(oi.dwType & DIDFT_FFACTUATOR), "GetObjectInfo(Z) %#lx type %#lx", (unsigned long)hr, (unsigned long)oi.dwType);
    hr = IDirectInputDevice8_GetObjectInfo(pad, &oi, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(0), DIPH_BYID);
    CHECK(hr == DI_OK && (oi.dwType & DIDFT_FFEFFECTTRIGGER) && (oi.dwFlags & DIDOI_FFEFFECTTRIGGER), "GetObjectInfo(button 0) %#lx type %#lx flags %#lx", (unsigned long)hr, (unsigned long)oi.dwType, (unsigned long)oi.dwFlags);

    /* the force-feedback object filters, as Windows answers them (Wine's EnumObjects refuses them) */
    g_act = g_act_xy = g_axes_seen = 0;
    hr = IDirectInputDevice8_EnumObjects(pad, count_actuators, NULL, DIDFT_AXIS | DIDFT_FFACTUATOR);
    CHECK(hr == DI_OK && g_axes_seen == 2 && g_act == 2 && g_act_xy == 2, "EnumObjects(AXIS | FFACTUATOR) %#lx: %d objects, %d actuators (%d X/Y)", (unsigned long)hr, g_axes_seen, g_act, g_act_xy);
    g_act = g_act_xy = g_axes_seen = 0;
    hr = IDirectInputDevice8_EnumObjects(pad, count_actuators, NULL, DIDFT_FFACTUATOR);
    CHECK(hr == DI_OK && g_axes_seen == 2 && g_act == 2, "EnumObjects(FFACTUATOR) %#lx: %d objects, %d actuators", (unsigned long)hr, g_axes_seen, g_act);
    g_objs = g_trig = 0;
    hr = IDirectInputDevice8_EnumObjects(pad, count_triggers, NULL, DIDFT_FFEFFECTTRIGGER);
    CHECK(hr == DI_OK && g_objs == 14 && g_trig == 14, "EnumObjects(FFEFFECTTRIGGER) %#lx: %d objects, %d trigger buttons", (unsigned long)hr, g_objs, g_trig);
    if (hr == DI_OK && g_axes_seen == 2 && g_act == 2 && g_objs == 14 && g_trig == 14)
        OK("EnumObjects with DIDFT_FFACTUATOR / DIDFT_FFEFFECTTRIGGER: the 2 actuators / 14 trigger buttons");

    /* effect types */
    g_enum_count = 0; g_enum_names_ok = 1;
    hr = IDirectInputDevice8_EnumEffects(pad, count_effects, NULL, DIEFT_ALL);
    CHECK(hr == DI_OK && g_enum_count == 11 && g_enum_names_ok, "EnumEffects %#lx: %d effects", (unsigned long)hr, g_enum_count);
    if (g_enum_count == 11) OK("EnumEffects: 11 effect types (Wine's ten + square, no custom)");
    g_enum_count = 0;
    IDirectInputDevice8_EnumEffects(pad, count_effects, NULL, DIEFT_PERIODIC);
    CHECK(g_enum_count == 5, "EnumEffects(DIEFT_PERIODIC): %d", g_enum_count);
    DIEFFECTINFOW info = {.dwSize = sizeof info};
    hr = IDirectInputDevice8_GetEffectInfo(pad, &info, &GUID_Sine);
    CHECK(hr == DI_OK && info.dwEffType == 0x8603 && info.dwStaticParams == 0x3ff && info.dwDynamicParams == 0x3ff && !lstrcmpW(info.tszName, L"GUID_Sine"),
          "GetEffectInfo(Sine) %#lx type %#lx params %#lx/%#lx", (unsigned long)hr, (unsigned long)info.dwEffType, (unsigned long)info.dwStaticParams, (unsigned long)info.dwDynamicParams);
    hr = IDirectInputDevice8_GetEffectInfo(pad, &info, &GUID_Spring);
    CHECK(hr == DI_OK && info.dwEffType == 0xc804 && info.dwDynamicParams == 0x367, "GetEffectInfo(Spring) %#lx type %#lx", (unsigned long)hr, (unsigned long)info.dwEffType);
    hr = IDirectInputDevice8_GetEffectInfo(pad, &info, &GUID_Square);
    CHECK(hr == DI_OK && info.dwEffType == 0x8603 && info.dwDynamicParams == 0x3ff && !lstrcmpW(info.tszName, L"GUID_Square"), "GetEffectInfo(Square) %#lx type %#lx", (unsigned long)hr, (unsigned long)info.dwEffType);
    info.dwSize = 8;
    CHECK(IDirectInputDevice8_GetEffectInfo(pad, &info, &GUID_Sine) == DIERR_INVALIDPARAM, "GetEffectInfo bad size");
    IDirectInputEffect *bad = (IDirectInputEffect *)1;
    hr = IDirectInputDevice8_CreateEffect(pad, &GUID_CustomForce, NULL, &bad, NULL);
    CHECK(hr == DIERR_DEVICENOTREG && !bad, "CreateEffect(CustomForce) %#lx", (unsigned long)hr);

    CHECK(IDirectInputDevice8_SetDataFormat(pad, &g_joy) == DI_OK, "SetDataFormat (ff)");
    hr = IDirectInputDevice8_SetCooperativeLevel(pad, NULL, DISCL_EXCLUSIVE | DISCL_BACKGROUND);
    CHECK(hr == DI_OK, "SetCooperativeLevel exclusive %#lx", (unsigned long)hr);

    /* created before the exclusive Acquire: stored, not downloaded */
    effect_desc cd;
    desc_init(&cd, sizeof(DICONSTANTFORCE));
    cd.ts.c.lMagnitude = 10000;
    IDirectInputEffect *con = NULL, *sine = NULL, *bare = NULL;
    hr = IDirectInputDevice8_CreateEffect(pad, &GUID_ConstantForce, &cd.e, &con, NULL);
    CHECK(hr == DI_OK && con, "CreateEffect(ConstantForce) %#lx", (unsigned long)hr);
    if (!con) return;
    CHECK(ff_state(pad) == (DWORD)DIERR_NOTEXCLUSIVEACQUIRED, "GetForceFeedbackState before Acquire: %#lx", (unsigned long)ff_state(pad));
    CHECK(IDirectInputEffect_Start(con, 1, 0) == (HRESULT)DIERR_NOTEXCLUSIVEACQUIRED, "Start before Acquire");
    hr = IDirectInputEffect_SetParameters(con, &cd.e, DIEP_GAIN);
    CHECK(hr == DI_DOWNLOADSKIPPED, "SetParameters not exclusive: %#lx (want DI_DOWNLOADSKIPPED)", (unsigned long)hr);
    CHECK(IDirectInputDevice8_Acquire(pad) == DI_OK, "Acquire (ff)");
    DWORD st = ff_state(pad);
    CHECK(st == (DIGFFS_EMPTY | DIGFFS_STOPPED | DIGFFS_ACTUATORSON), "state after the exclusive Acquire: %#lx", (unsigned long)st);

    udp_drain();
    hr = IDirectInputEffect_Start(con, 1, 0);
    CHECK(hr == DI_OK, "Start constant %#lx", (unsigned long)hr);
    expect_rumble(65535, 0, "constant force 10000");
    DWORD es = 0;
    CHECK(IDirectInputEffect_GetEffectStatus(con, &es) == DI_OK && es == DIEGES_PLAYING, "constant status %#lx", (unsigned long)es);
    CHECK(ff_state(pad) == DIGFFS_ACTUATORSON, "state while playing: %#lx", (unsigned long)ff_state(pad));

    effect_desc sd;
    desc_init(&sd, sizeof(DIPERIODIC));
    sd.ts.p.dwMagnitude = 10000;
    sd.ts.p.dwPeriod = 50000; /* 50 ms: the weak motor's steady buzz */
    hr = IDirectInputDevice8_CreateEffect(pad, &GUID_Sine, &sd.e, &sine, NULL);
    CHECK(hr == DI_OK && sine, "CreateEffect(Sine) %#lx", (unsigned long)hr);
    if (!sine) return;
    CHECK(IDirectInputEffect_Start(sine, INFINITE, 0) == DI_OK, "Start sine");
    expect_rumble(65535, fast_weak(65535), "constant + 50 ms sine");

    /* the device gain (DIPROP_FFGAIN, kept by Wine) scales both motors */
    CHECK(set_dword(pad, DIPROP_FFGAIN, 5000) == DI_OK, "FFGAIN 5000");
    DWORD v = 0;
    CHECK(get_dword(pad, DIPROP_FFGAIN, &v) == DI_OK && v == 5000, "FFGAIN read back %lu", (unsigned long)v);
    CHECK(set_dword(pad, DIPROP_FFGAIN, 10001) == DIERR_INVALIDPARAM, "FFGAIN 10001");
    IDirectInputEffect_Start(con, 1, 0); /* a fresh start: the anti-buzz guard starts over */
    expect_rumble(32767, fast_weak(32767), "FFGAIN 5000");
    CHECK(set_dword(pad, DIPROP_FFGAIN, 10000) == DI_OK, "FFGAIN 10000");
    expect_rumble(65535, fast_weak(65535), "FFGAIN back to 10000");

    CHECK(IDirectInputEffect_Stop(con) == DI_OK && IDirectInputEffect_Stop(sine) == DI_OK, "Stop both");
    expect_rumble(0, 0, "both stopped");
    CHECK(IDirectInputEffect_GetEffectStatus(con, &es) == DI_OK && es == 0, "status after Stop %#lx", (unsigned long)es);

    /* Wine's return codes */
    CHECK(IDirectInputEffect_SetParameters(con, &cd.e, DIEP_AXES) == DIERR_ALREADYINITIALIZED, "DIEP_AXES twice");
    CHECK(IDirectInputEffect_Download(con) == DI_NOEFFECT, "Download unchanged: DI_NOEFFECT");
    CHECK(IDirectInputEffect_Unload(con) == DI_OK, "Unload");
    CHECK(IDirectInputEffect_Stop(con) == (HRESULT)DIERR_NOTDOWNLOADED, "Stop after Unload");
    CHECK(IDirectInputEffect_Unload(con) == DI_NOEFFECT, "Unload twice");
    CHECK(IDirectInputEffect_GetEffectStatus(con, &es) == (HRESULT)DIERR_NOTDOWNLOADED, "status after Unload");
    CHECK(IDirectInputEffect_Start(con, 1, DIES_NODOWNLOAD) == (HRESULT)DIERR_NOTDOWNLOADED, "Start NODOWNLOAD, not downloaded");
    CHECK(IDirectInputEffect_Start(con, 1, 0x10) == DIERR_INVALIDPARAM, "Start bad flags");
    hr = IDirectInputDevice8_CreateEffect(pad, &GUID_RampForce, NULL, &bare, NULL);
    CHECK(hr == DI_OK && bare, "CreateEffect(RampForce) without parameters %#lx", (unsigned long)hr);
    if (bare) CHECK(IDirectInputEffect_Download(bare) == (HRESULT)DIERR_INCOMPLETEEFFECT, "Download with no parameters: DIERR_INCOMPLETEEFFECT");
    GUID g;
    CHECK(IDirectInputEffect_GetEffectGuid(sine, &g) == DI_OK && IsEqualGUID(&g, &GUID_Sine), "GetEffectGuid");
    CHECK(IDirectInputEffect_Escape(sine, NULL) == DIERR_UNSUPPORTED, "effect Escape");
    OK("effect return codes: DI_DOWNLOADSKIPPED, DIERR_NOTEXCLUSIVEACQUIRED, DIERR_ALREADYINITIALIZED, DI_NOEFFECT, DIERR_NOTDOWNLOADED, DIERR_INCOMPLETEEFFECT");

    /* the parameters read back: object ids as EnumObjects reports them, the data format's offsets */
    {
        DWORD ax[2] = {0, 0};
        LONG dr[2] = {0, 0};
        DICONSTANTFORCE cf = {0};
        DIEFFECT out;
        memset(&out, 0, sizeof out);
        out.dwSize = sizeof out;
        out.dwFlags = DIEFF_OBJECTIDS | DIEFF_CARTESIAN;
        out.cAxes = 2;
        out.rgdwAxes = ax;
        out.rglDirection = dr;
        out.cbTypeSpecificParams = sizeof cf;
        out.lpvTypeSpecificParams = &cf;
        hr = IDirectInputEffect_GetParameters(con, &out, DIEP_AXES | DIEP_DIRECTION | DIEP_TYPESPECIFICPARAMS | DIEP_DURATION | DIEP_GAIN);
        int gp = hr == DI_OK && ax[0] == (DIDFT_FFACTUATOR | DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(0)) && ax[1] == (DIDFT_FFACTUATOR | DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(1)) &&
                 dr[0] == 1 && dr[1] == 0 && cf.lMagnitude == 10000 && out.dwDuration == INFINITE && out.dwGain == 10000;
        CHECK(gp, "GetParameters %#lx: axes %#lx %#lx dirs %ld %ld magnitude %ld", (unsigned long)hr, (unsigned long)ax[0], (unsigned long)ax[1], (long)dr[0], (long)dr[1], (long)cf.lMagnitude);
        out.dwFlags = DIEFF_OBJECTOFFSETS | DIEFF_POLAR;
        hr = IDirectInputEffect_GetParameters(con, &out, DIEP_AXES | DIEP_DIRECTION);
        CHECK(hr == DI_OK && ax[0] == DIJOFS_X && ax[1] == DIJOFS_Y && dr[0] == 9000 && dr[1] == 0, "GetParameters offsets / polar %#lx: %lu %lu dir %ld", (unsigned long)hr, (unsigned long)ax[0], (unsigned long)ax[1], (long)dr[0]);
        out.cAxes = 1;
        CHECK(IDirectInputEffect_GetParameters(con, &out, DIEP_AXES) == (HRESULT)DIERR_MOREDATA && out.cAxes == 2, "GetParameters with room for 1 axis: DIERR_MOREDATA");
        if (gp) OK("GetParameters: actuator ids, data format offsets, polar from cartesian, DIERR_MOREDATA");
    }

    /* the live switch: Wine's path has no force feedback on this device */
    CHECK(IDirectInputEffect_Start(con, INFINITE, 0) == DI_OK, "Start constant again (downloads)");
    expect_rumble(65535, 0, "constant again");
    step(13); /* Wine's path */
    CHECK(IDirectInputEffect_GetEffectStatus(con, &es) == DI_OK && es == DIEGES_PLAYING, "status on Wine's path: still meant to play (%#lx)", (unsigned long)es);
    expect_rumble(0, 0, "switch to Wine's path: motors off");
    CHECK(IDirectInputEffect_Start(sine, INFINITE, 0) == DI_OK, "Start on Wine's path succeeds");
    expect_quiet(400, "plays suppressed on Wine's path");
    step(14); /* direct again */
    CHECK(IDirectInputEffect_GetEffectStatus(con, &es) == DI_OK && es == DIEGES_PLAYING, "status back on direct");
    expect_rumble(65535, fast_weak(65535), "back to direct: both resume");

    /* commands */
    CHECK(IDirectInputDevice8_SendForceFeedbackCommand(pad, DISFFC_SETACTUATORSOFF) == DI_OK, "ACTUATORSOFF");
    expect_rumble(0, 0, "actuators off");
    CHECK(ff_state(pad) == DIGFFS_ACTUATORSOFF, "state actuators off: %#lx", (unsigned long)ff_state(pad));
    CHECK(IDirectInputDevice8_SendForceFeedbackCommand(pad, DISFFC_SETACTUATORSON) == DI_OK, "ACTUATORSON");
    IDirectInputEffect_Start(con, INFINITE, 0); /* the anti-buzz guard starts over */
    expect_rumble(65535, -1, "actuators on");
    CHECK(IDirectInputDevice8_SendForceFeedbackCommand(pad, DISFFC_PAUSE) == DI_OK, "PAUSE");
    expect_rumble(0, 0, "paused");
    CHECK(ff_state(pad) & DIGFFS_PAUSED, "state paused");
    CHECK(IDirectInputDevice8_SendForceFeedbackCommand(pad, DISFFC_CONTINUE) == DI_OK, "CONTINUE");
    IDirectInputEffect_Start(con, INFINITE, 0);
    expect_rumble(65535, -1, "continued");
    CHECK(IDirectInputDevice8_SendForceFeedbackCommand(pad, DISFFC_STOPALL) == DI_OK, "STOPALL");
    expect_rumble(0, 0, "stop all");
    CHECK(IDirectInputEffect_GetEffectStatus(sine, &es) == DI_OK && es == 0, "STOPALL ends the playing state");
    CHECK(IDirectInputDevice8_SendForceFeedbackCommand(pad, 0x40) == DIERR_INVALIDPARAM, "unknown command");
    IDirectInputEffect_Start(con, 1, 0);
    expect_rumble(65535, 0, "constant before RESET");
    CHECK(IDirectInputDevice8_SendForceFeedbackCommand(pad, DISFFC_RESET) == DI_OK, "RESET");
    expect_rumble(0, 0, "reset");
    CHECK(IDirectInputEffect_GetEffectStatus(con, &es) == (HRESULT)DIERR_NOTDOWNLOADED, "RESET unloads the effects");
    CHECK(ff_state(pad) == (DIGFFS_EMPTY | DIGFFS_STOPPED | DIGFFS_ACTUATORSON), "state after RESET %#lx", (unsigned long)ff_state(pad));
    OK("commands: actuators off / on, pause / continue, stop all, reset");

    /* AUTOCENTER and FFLOAD (Wine's DIERR_UNSUPPORTED without force feedback) */
    CHECK(get_dword(pad, DIPROP_AUTOCENTER, &v) == DI_OK && v == DIPROPAUTOCENTER_ON, "AUTOCENTER default %lu", (unsigned long)v);
    CHECK(set_dword(pad, DIPROP_AUTOCENTER, 0) == DIERR_ACQUIRED, "AUTOCENTER while acquired: DIERR_ACQUIRED");
    CHECK(get_dword(pad, DIPROP_FFLOAD, &v) == DI_OK && v == 0, "FFLOAD empty %lu", (unsigned long)v);
    IDirectInputEffect_Start(con, 1, 0);
    CHECK(get_dword(pad, DIPROP_FFLOAD, &v) == DI_OK && v == 6, "FFLOAD with 1 of 16 slots %lu", (unsigned long)v);

    g_ncreated = 0;
    CHECK(IDirectInputDevice8_EnumCreatedEffectObjects(pad, collect_created, NULL, 0) == DI_OK && g_ncreated == 3 &&
          g_created[0] == con && g_created[1] == sine && g_created[2] == bare, "EnumCreatedEffectObjects: %d", g_ncreated);
    CHECK(IDirectInputDevice8_EnumCreatedEffectObjects(pad, collect_created, NULL, 1) == DIERR_INVALIDPARAM, "EnumCreatedEffectObjects flags");

    /* an exclusive Unacquire unloads */
    expect_rumble(65535, 0, "constant before Unacquire");
    CHECK(IDirectInputDevice8_Unacquire(pad) == DI_OK, "Unacquire (ff)");
    expect_rumble(0, 0, "Unacquire stops it");
    CHECK(IDirectInputEffect_GetEffectStatus(con, &es) == (HRESULT)DIERR_NOTEXCLUSIVEACQUIRED, "status unacquired");
    CHECK(set_dword(pad, DIPROP_AUTOCENTER, 0) == DI_OK && get_dword(pad, DIPROP_AUTOCENTER, &v) == DI_OK && v == 0, "AUTOCENTER off while unacquired");
    CHECK(IDirectInputDevice8_Acquire(pad) == DI_OK, "Acquire again (ff)");
    CHECK(IDirectInputEffect_GetEffectStatus(con, &es) == (HRESULT)DIERR_NOTDOWNLOADED, "unloaded by the Unacquire");

    /* the device released before its effects: they leave the engine, the objects stay valid */
    IDirectInputEffect_Start(con, INFINITE, 0);
    expect_rumble(65535, 0, "constant before the device's Release");
    ULONG r = IDirectInputDevice8_Release(pad);
    CHECK(r == 0, "pad (ff) refcount %lu", (unsigned long)r);
    expect_rumble(0, 0, "device released: stopped");
    CHECK(IDirectInputEffect_GetEffectStatus(con, &es) == (HRESULT)DIERR_NOTEXCLUSIVEACQUIRED, "effect of a released device");
    CHECK(IDirectInputEffect_Release(con) == 0 && IDirectInputEffect_Release(sine) == 0 && (!bare || IDirectInputEffect_Release(bare) == 0), "effects released");
    OK("Unacquire and the device's Release stop and unload its effects");

    /* off: Wine's answers */
    step(11);
    pad = new_pad(di);
    if (pad) {
        IDirectInputEffect *e = (IDirectInputEffect *)1;
        g_enum_count = 0;
        IDirectInputDevice8_EnumEffects(pad, count_effects, NULL, DIEFT_ALL);
        hr = IDirectInputDevice8_CreateEffect(pad, &GUID_ConstantForce, NULL, &e, NULL);
        CHECK(!has_ff(pad) && hr == DIERR_UNSUPPORTED && !e && g_enum_count == 0, "vibration off: caps ff %d, CreateEffect %#lx, %d effects", has_ff(pad), (unsigned long)hr, g_enum_count);
        CHECK(get_dword(pad, DIPROP_AUTOCENTER, &v) == DIERR_UNSUPPORTED, "vibration off: AUTOCENTER is Wine's DIERR_UNSUPPORTED");
        if (!has_ff(pad) && hr == DIERR_UNSUPPORTED) OK("DirectInput vibration off: no force feedback, Wine's answers");
        ffenum fe = enum_ff(di);
        CHECK(fe.n == 0, "EnumDevices(FORCEFEEDBACK), vibration off: %d listed (want none, as Wine)", fe.n);
        g_axes_seen = 0;
        hr = IDirectInputDevice8_EnumObjects(pad, count_actuators, NULL, DIDFT_AXIS | DIDFT_FFACTUATOR);
        CHECK(hr == DIERR_INVALIDPARAM && g_axes_seen == 0, "vibration off: EnumObjects(AXIS | FFACTUATOR) %#lx (want Wine's DIERR_INVALIDPARAM)", (unsigned long)hr);
        if (fe.n == 0) OK("DirectInput vibration off: EnumDevices with DIEDFL_FORCEFEEDBACK lists nothing (Wine's answer)");
        IDirectInputDevice8_Release(pad);
    }
    SetEnvironmentVariableW(L"BANNERIN_DINPUT_FF", L"1");
    pad = new_pad(di);
    if (pad) {
        CHECK(has_ff(pad), "BANNERIN_DINPUT_FF=1 wins over the setting");
        IDirectInputDevice8_Release(pad);
    }
    step(10);
    SetEnvironmentVariableW(L"BANNERIN_DINPUT_FF", L"0");
    pad = new_pad(di);
    if (pad) {
        CHECK(!has_ff(pad), "BANNERIN_DINPUT_FF=0 wins over the setting");
        IDirectInputDevice8_Release(pad);
    }
    SetEnvironmentVariableW(L"BANNERIN_DINPUT_FF", NULL);
    OK("BANNERIN_DINPUT_FF wins over the setting both ways");

    /* Wine's device has force feedback of its own: left to it */
    SetEnvironmentVariableW(L"MOCK_PAD_FF", L"1");
    pad = new_pad(di);
    if (pad) {
        IDirectInputEffect *e = (IDirectInputEffect *)1;
        DIDEVCAPS c = {.dwSize = sizeof c};
        IDirectInputDevice8_GetCapabilities(pad, &c);
        hr = IDirectInputDevice8_CreateEffect(pad, &GUID_ConstantForce, NULL, &e, NULL);
        CHECK(hr == E_ABORT && (c.dwFlags & DIDC_FORCEFEEDBACK) && c.dwFFSamplePeriod == 0, "Wine's force feedback: CreateEffect %#lx (want the stand-in's E_ABORT), caps %#lx", (unsigned long)hr, (unsigned long)c.dwFlags);
        if (hr == E_ABORT) OK("a Wine device with force feedback of its own keeps it (calls reach Wine)");
        ffenum fe = enum_ff(di);
        CHECK(fe.n == 1 && fe.pad == 1 && fe.ffdrv == 1, "EnumDevices(FORCEFEEDBACK), Wine's own: %d listed, pad %d, PID driver %d (want Wine's device once)", fe.n, fe.pad, fe.ffdrv);
        if (fe.n == 1 && fe.pad == 1) OK("a Wine device with force feedback of its own: EnumDevices with DIEDFL_FORCEFEEDBACK lists it once");
        IDirectInputDevice8_Release(pad);
    }
    SetEnvironmentVariableW(L"MOCK_PAD_FF", NULL);
    step(12);
}

/* DirectInput 5 through dinput.dll: the A interface and DIEFFECT_DX5 */
static void test_ff_v7(IDirectInputDeviceA *pa) {
    IDirectInputDevice2A *p2 = NULL;
    HRESULT hr = IDirectInputDevice_QueryInterface(pa, &IID_IDirectInputDevice2A, (void **)&p2);
    CHECK(hr == DI_OK && p2, "IDirectInputDevice2A %#lx", (unsigned long)hr);
    if (!p2) return;
    DIDEVCAPS c = {.dwSize = sizeof c};
    CHECK(IDirectInputDevice2_GetCapabilities(p2, &c) == DI_OK && (c.dwFlags & DIDC_FORCEFEEDBACK), "A caps %#lx", (unsigned long)c.dwFlags);
    g_enum_count = 0; g_enum_names_ok = 1;
    hr = IDirectInputDevice2_EnumEffects(p2, count_effects_a, NULL, DIEFT_ALL);
    CHECK(hr == DI_OK && g_enum_count == 11 && g_enum_names_ok, "A EnumEffects %#lx: %d", (unsigned long)hr, g_enum_count);
    DIEFFECTINFOA ia = {.dwSize = sizeof ia};
    hr = IDirectInputDevice2_GetEffectInfo(p2, &ia, &GUID_RampForce);
    CHECK(hr == DI_OK && ia.dwEffType == 0x8602 && !strcmp(ia.tszName, "GUID_RampForce"), "A GetEffectInfo %#lx type %#lx", (unsigned long)hr, (unsigned long)ia.dwEffType);
    hr = IDirectInputDevice2_GetEffectInfo(p2, &ia, &GUID_CustomForce);
    CHECK(hr == DIERR_DEVICENOTREG && ia.dwDynamicParams == 0x367 && !ia.dwEffType, "A GetEffectInfo(CustomForce) %#lx", (unsigned long)hr);
    effect_desc d;
    desc_init(&d, sizeof(DIRAMPFORCE));
    d.e.dwSize = sizeof(DIEFFECT_DX5);
    d.e.dwDuration = 500000;
    d.ts.r.lStart = -10000;
    d.ts.r.lEnd = 10000;
    IDirectInputEffect *e = NULL;
    hr = IDirectInputDevice2_CreateEffect(p2, &GUID_RampForce, &d.e, &e, NULL);
    CHECK(hr == DI_OK && e, "A CreateEffect(RampForce, DIEFFECT_DX5) %#lx", (unsigned long)hr);
    if (e) {
        DIEFFECT out;
        memset(&out, 0, sizeof out);
        out.dwSize = sizeof(DIEFFECT_DX5);
        CHECK(IDirectInputEffect_GetParameters(e, &out, DIEP_STARTDELAY) == DIERR_INVALIDPARAM, "DX5 struct: DIEP_STARTDELAY invalid");
        CHECK(IDirectInputEffect_GetParameters(e, &out, DIEP_DURATION) == DI_OK && out.dwDuration == 500000, "DX5 duration %lu", (unsigned long)out.dwDuration);
        CHECK(IDirectInputEffect_Release(e) == 0, "A effect release");
        OK("force feedback through DirectInput 5 A: caps, 11 effect types, ANSI names, DIEFFECT_DX5");
    }
    IDirectInputDevice2_Release(p2);
}

/* ---- the scripted pad test (DirectInput 8 through dinput8.dll) ---------------------------------- */

static void test_v8(HMODULE dll) {
    HRESULT(WINAPI * create)(HINSTANCE, DWORD, REFIID, void **, IUnknown *) = (void *)GetProcAddress(dll, "DirectInput8Create");
    CHECK(create != NULL, "DirectInput8Create missing");
    if (!create) return;
    IDirectInput8W *di = NULL;
    HRESULT hr = create(GetModuleHandleW(NULL), 0x0800, &IID_IDirectInput8W, (void **)&di, NULL);
    CHECK(hr == DI_OK && di, "DirectInput8Create %#lx", (unsigned long)hr);
    if (!di) return;
    int n = 0;
    hr = IDirectInput8_EnumDevices(di, DI8DEVCLASS_ALL, count_dev, &n, DIEDFL_ALLDEVICES);
    CHECK(hr == DI_OK && n == 2, "EnumDevices %#lx, %d devices (want Wine's 2)", (unsigned long)hr, n);

    IDirectInputDevice8W *kbd = NULL, *pad = NULL;
    hr = IDirectInput8_CreateDevice(di, &GUID_SysKeyboard, &kbd, NULL);
    CHECK(hr == DI_OK && kbd && (void *)kbd == g_mock_last(), "keyboard: %#lx, %p (want Wine's own device %p)", (unsigned long)hr, kbd, g_mock_last());
    if (hr == DI_OK && (void *)kbd == g_mock_last()) OK("keyboard comes from Wine unwrapped");
    hr = IDirectInput8_CreateDevice(di, &MOCK_PAD_INSTANCE, &pad, NULL);
    CHECK(hr == DI_OK, "pad CreateDevice %#lx", (unsigned long)hr);
    if (!pad) return;
    wrapped_check(pad, "pad (CreateDevice, W)");
    DIDEVICEINSTANCEW inst = {.dwSize = sizeof inst};
    hr = IDirectInputDevice8_GetDeviceInfo(pad, &inst);
    CHECK(hr == DI_OK && !lstrcmpW(inst.tszProductName, L"Generic HID Gamepad 0"), "GetDeviceInfo forwarded");

    CHECK(IDirectInputDevice8_SetDataFormat(pad, &g_joy) == DI_OK, "SetDataFormat");
    DIPROPDWORD buffer = {{sizeof buffer, sizeof(DIPROPHEADER), 0, DIPH_DEVICE}, 64};
    CHECK(IDirectInputDevice8_SetProperty(pad, DIPROP_BUFFERSIZE, &buffer.diph) == DI_OK, "BUFFERSIZE");
    CHECK(IDirectInputDevice8_Acquire(pad) == DI_OK, "Acquire");

    DIJOYSTATE want, got;
    padst s0 = {0};
    expect_joy(&s0, DEF, DEF, &want);
    CHECK(wait_joy(pad, &want, NULL, 0), "neutral pad state");
    ev evs[64];
    drain(pad, evs, 64); /* the first sample's events (Wine's initial centre -> the pad) */

    step(1);
    padst s1 = {1000, -2000, 32767, -32768, 255, 10, -1, -1, (1u << B_A) | (1u << B_START)};
    expect_joy(&s1, DEF, DEF, &want);
    if (wait_joy(pad, &want, NULL, 0)) OK("S1 state (all axes, POV up-left, A + Start, d-pad buttons)");
    else CHECK(0, "S1 state");
    int k = drain(pad, evs, 64);
    /* Wine's order: axes in device order (X Y RX RY Z RZ), the POV, then buttons; one sequence number */
    struct { DWORD ofs, data; } want_ev[] = {
        {DIJOFS_X, (DWORD)want.lX}, {DIJOFS_Y, (DWORD)want.lY}, {DIJOFS_RX, (DWORD)want.lRx}, {DIJOFS_RY, (DWORD)want.lRy},
        {DIJOFS_Z, (DWORD)want.lZ}, {DIJOFS_RZ, (DWORD)want.lRz}, {DIJOFS_POV(0), want.rgdwPOV[0]},
        {DIJOFS_BUTTON(0), 0x80}, {DIJOFS_BUTTON(7), 0x80}, {DIJOFS_BUTTON(10), 0x80}, {DIJOFS_BUTTON(13), 0x80},
    };
    int nev = (int)(sizeof want_ev / sizeof want_ev[0]);
    int evok = k == nev;
    for (int i = 0; evok && i < nev; i++) evok = evs[i].ofs == want_ev[i].ofs && evs[i].data == want_ev[i].data && evs[i].seq == evs[0].seq;
    if (!evok) {
        printf("     events (%d):", k);
        for (int i = 0; i < k; i++) printf(" [%lu=%ld seq %lu]", (unsigned long)evs[i].ofs, (long)evs[i].data, (unsigned long)evs[i].seq);
        printf("\n");
    }
    CHECK(evok, "S1 buffered events in Wine's order with one sequence number");
    if (evok) OK("S1 buffered events (%d) in Wine's order, one sequence number", k);

    step(2);
    padst s2 = {-32768, 32767, 0, 1, 0, 128, 1, 1, (1u << B_B) | (1u << B_SELECT) | (1u << B_MODE) | (1u << B_THUMBL) | (1u << B_THUMBR)};
    expect_joy(&s2, DEF, DEF, &want);
    if (wait_joy(pad, &want, NULL, 0)) OK("S2 state (other corners, Guide has no DirectInput object)");
    else CHECK(0, "S2 state");
    drain(pad, evs, 64);

    step(3); /* X tapped twice between two polls, then LX 777 */
    padst s3 = {777, 0, 0, 0, 0, 0, 0, 0, 0};
    expect_joy(&s3, DEF, DEF, &want);
    /* X must read pressed at least once on the way to the marker (a read may land between the taps;
     * otherwise the first read after them shows the missed taps once), and not after it */
    int xseen = 0, ok3 = 0;
    for (int i = 0; i < 300 && !ok3; i++) {
        if (read_joy(pad, &got)) {
            xseen |= got.rgbButtons[2] == 0x80;
            ok3 = got.lX == want.lX;
        }
        if (!ok3) Sleep(10);
    }
    CHECK(ok3 && xseen, "taps between polls: marker reached %d, X seen pressed %d", ok3, xseen);
    CHECK(wait_joy(pad, &want, NULL, 0), "marker state after the taps (X released again)");
    if (ok3 && xseen) OK("a tap between polls shows in the state");
    k = drain(pad, evs, 64);
    DWORD xs[8];
    int nx = 0;
    for (int i = 0; i < k; i++)
        if (evs[i].ofs == DIJOFS_BUTTON(2) && nx < 8) xs[nx++] = evs[i].data;
    int taps = nx == 4 && xs[0] == 0x80 && xs[1] == 0 && xs[2] == 0x80 && xs[3] == 0;
    int seqok = 1;
    for (int i = 1; i < k; i++) seqok &= evs[i].seq >= evs[i - 1].seq;
    CHECK(taps && seqok, "two taps between polls: X events %d (want press, release, press, release), sequence order %d", nx, seqok);
    if (taps && seqok) OK("two taps between polls queue press, release, press, release in order");

    step(4); /* forward: Wine's path (the mock's marker state) */
    int fwd = 0;
    for (int i = 0; i < 300 && !fwd; i++) {
        if (IDirectInputDevice8_GetDeviceState(pad, sizeof got, &got) == DI_OK && is_mock_state(&got, sizeof got)) fwd = 1;
        else Sleep(10);
    }
    CHECK(fwd, "forward mode: Wine's state");
    DIDEVICEOBJECTDATA d1;
    DWORD c1 = 1;
    hr = IDirectInputDevice8_GetDeviceData(pad, sizeof d1, &d1, &c1, 0);
    CHECK(hr == DI_OK && c1 == 1 && d1.dwOfs == 0xffff0000u, "forward mode: Wine's buffered data (%#lx, %lu, ofs %#lx)", (unsigned long)hr, (unsigned long)c1, (unsigned long)d1.dwOfs);
    if (fwd && c1 == 1 && d1.dwOfs == 0xffff0000u) OK("live switch to Wine's path: state and buffered data are Wine's");

    step(5); /* back to direct */
    padst s4 = {5000, 0, 0, 0, 0, 0, 0, 0, 1u << B_Y};
    expect_joy(&s4, DEF, DEF, &want);
    if (wait_joy(pad, &want, NULL, 0)) OK("live switch back to direct");
    else CHECK(0, "back to direct");

    /* range on every axis, a dead zone on X: the wrapper reads them back from Wine */
    DIPROPRANGE range = {{sizeof range, sizeof(DIPROPHEADER), 0, DIPH_DEVICE}, -1000, 1000};
    CHECK(IDirectInputDevice8_SetProperty(pad, DIPROP_RANGE, &range.diph) == DI_OK, "RANGE");
    DIPROPDWORD dz = {{sizeof dz, sizeof(DIPROPHEADER), DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(0), DIPH_BYID}, 2000};
    hr = IDirectInputDevice8_SetProperty(pad, DIPROP_DEADZONE, &dz.diph);
    CHECK(hr == DI_OK, "DEADZONE %#lx", (unsigned long)hr);
    step(6);
    padst s5 = {3000, -12000, 20000, -300, 64, 200, 0, 1, 0};
    props rx = {0, 0, -1000, 1000, 2000, 10000}, ro = {0, 0, -1000, 1000, 0, 10000};
    expect_joy(&s5, rx, ro, &want);
    if (wait_joy(pad, &want, NULL, 0)) OK("range -1000..1000 and X dead zone 20%% read back from Wine and applied");
    else CHECK(0, "range / dead zone");

    /* event notification: the watcher signals it when the slot changes */
    HANDLE evh = CreateEventW(NULL, FALSE, FALSE, NULL);
    CHECK(IDirectInputDevice8_Unacquire(pad) == DI_OK, "Unacquire");
    hr = IDirectInputDevice8_GetDeviceState(pad, sizeof got, &got);
    CHECK(hr == DIERR_NOTACQUIRED, "GetDeviceState after Unacquire: %#lx (want Wine's DIERR_NOTACQUIRED)", (unsigned long)hr);
    CHECK(IDirectInputDevice8_SetEventNotification(pad, evh) == DI_OK, "SetEventNotification");
    CHECK(IDirectInputDevice8_Acquire(pad) == DI_OK, "Acquire again");
    Sleep(50);
    ResetEvent(evh);
    step(1);
    DWORD w = WaitForSingleObject(evh, 2000);
    CHECK(w == WAIT_OBJECT_0, "the event was not signalled for a slot change (%lu)", (unsigned long)w);
    if (w == WAIT_OBJECT_0) OK("event notification signalled by the slot change");
    IDirectInputDevice8_SetEventNotification(pad, NULL);
    CloseHandle(evh);

    /* EnumDevicesBySemantics hands its callback the wrapped device */
    DIACTIONW act = {0};
    act.dwSemantic = DIAXIS_ANY_X_1;
    DIACTIONFORMATW af = {.dwSize = sizeof af, .dwActionSize = sizeof(DIACTIONW), .dwDataSize = 4, .dwNumActions = 1, .rgoAction = &act};
    af.dwGenre = 0x01000000; /* DIVIRTUAL_DRIVING_RACE */
    hr = IDirectInput8_EnumDevicesBySemantics(di, NULL, &af, sem_cb, NULL, 0);
    CHECK(hr == DI_OK && g_sem_seen == 1, "EnumDevicesBySemantics %#lx, %d callbacks", (unsigned long)hr, g_sem_seen);
    if (g_sem_seen == 1) OK("EnumDevicesBySemantics: the callback got the wrapped device");

    /* Auto visibility (BANNERIN_DINPUT_AUTOHIDE=1, the app's Direct controller): the pad stays in the
     * lists while no XInput DLL is loaded and leaves them once one is; opening it by GUID still works */
    SetEnvironmentVariableW(L"BANNERIN_DINPUT_AUTOHIDE", L"1");
    n = 0;
    hr = IDirectInput8_EnumDevices(di, DI8DEVCLASS_ALL, count_dev, &n, DIEDFL_ALLDEVICES);
    CHECK(hr == DI_OK && n == 2, "auto visibility, no XInput loaded: EnumDevices %#lx, %d devices (want 2)", (unsigned long)hr, n);
    if (hr == DI_OK && n == 2) OK("auto visibility: without XInput loaded the pad stays listed");
    HMODULE xi = LoadLibraryW(L"xinput1_3.dll");
    CHECK(xi != NULL, "auto visibility: xinput1_3.dll did not load (%lu)", (unsigned long)GetLastError());
    if (xi) {
        n = 0;
        hr = IDirectInput8_EnumDevices(di, DI8DEVCLASS_ALL, count_dev, &n, DIEDFL_ALLDEVICES);
        CHECK(hr == DI_OK && n == 1, "auto visibility, XInput loaded: EnumDevices %#lx, %d devices (want the keyboard alone)", (unsigned long)hr, n);
        if (hr == DI_OK && n == 1) OK("auto visibility: with XInput loaded EnumDevices leaves the pad out");
        g_sem_seen = 0;
        hr = IDirectInput8_EnumDevicesBySemantics(di, NULL, &af, sem_cb, NULL, 0);
        CHECK(hr == DI_OK && g_sem_seen == 0, "auto visibility, XInput loaded: EnumDevicesBySemantics %#lx, %d callbacks (want 0)", (unsigned long)hr, g_sem_seen);
        if (hr == DI_OK && g_sem_seen == 0) OK("auto visibility: with XInput loaded EnumDevicesBySemantics leaves the pad out");
        ffenum fe = enum_ff(di);
        CHECK(fe.pad == 0, "auto visibility, XInput loaded: EnumDevices(FORCEFEEDBACK) listed the pad %d time(s)", fe.pad);
        if (fe.pad == 0) OK("auto visibility: with XInput loaded EnumDevices with DIEDFL_FORCEFEEDBACK leaves the pad out");
        IDirectInputDevice8W *again = NULL;
        hr = IDirectInput8_CreateDevice(di, &MOCK_PAD_INSTANCE, &again, NULL);
        CHECK(hr == DI_OK && again, "auto visibility: CreateDevice by GUID %#lx", (unsigned long)hr);
        if (hr == DI_OK && again) OK("auto visibility: the pad still opens by its GUID");
        if (again) IDirectInputDevice8_Release(again);
        FreeLibrary(xi);
    }
    SetEnvironmentVariableW(L"BANNERIN_DINPUT_AUTOHIDE", NULL);

    test_ff_v8(di);

    ULONG r = IDirectInputDevice8_Release(pad);
    CHECK(r == 0, "pad refcount %lu", (unsigned long)r);
    IDirectInputDevice8_Release(kbd);
    r = IDirectInput8_Release(di);
    CHECK(r == 0, "IDirectInput8 refcount %lu", (unsigned long)r);

    /* COM: the class factory of dinput8.dll */
    HRESULT(WINAPI * getclass)(REFCLSID, REFIID, void **) = (void *)GetProcAddress(dll, "DllGetClassObject");
    IClassFactory *cf = NULL;
    hr = getclass ? getclass(&CLSID_DirectInput8, &IID_IClassFactory, (void **)&cf) : E_FAIL;
    CHECK(hr == S_OK && cf, "DllGetClassObject %#lx", (unsigned long)hr);
    if (cf) {
        IDirectInput8W *di2 = NULL;
        hr = IClassFactory_CreateInstance(cf, NULL, &IID_IDirectInput8W, (void **)&di2);
        CHECK(hr == S_OK && di2, "CreateInstance %#lx", (unsigned long)hr);
        if (di2) {
            IDirectInputDevice8W *pad2 = NULL;
            hr = IDirectInput8_CreateDevice(di2, &MOCK_PAD_INSTANCE, &pad2, NULL);
            CHECK(hr == DIERR_NOTINITIALIZED, "CreateDevice before Initialize: %#lx (want Wine's DIERR_NOTINITIALIZED)", (unsigned long)hr);
            CHECK(IDirectInput8_Initialize(di2, GetModuleHandleW(NULL), 0x0800) == DI_OK, "Initialize");
            hr = IDirectInput8_CreateDevice(di2, &MOCK_PAD_INSTANCE, &pad2, NULL);
            CHECK(hr == DI_OK, "CreateDevice after Initialize: %#lx", (unsigned long)hr);
            if (pad2) {
                wrapped_check(pad2, "pad (COM)");
                IDirectInputDevice8_Release(pad2);
            }
            IDirectInput8_Release(di2);
        }
        IClassFactory_Release(cf);
    }
}

/* ---- DirectInput 7 through dinput.dll (W and A interfaces) --------------------------------------- */

static void test_v7(HMODULE dll) {
    HRESULT(WINAPI * createex)(HINSTANCE, DWORD, REFIID, void **, IUnknown *) = (void *)GetProcAddress(dll, "DirectInputCreateEx");
    HRESULT(WINAPI * createa)(HINSTANCE, DWORD, void **, IUnknown *) = (void *)GetProcAddress(dll, "DirectInputCreateA");
    CHECK(createex && createa, "dinput.dll exports");
    if (!createex || !createa) return;
    IDirectInput7W *di = NULL;
    HRESULT hr = createex(GetModuleHandleW(NULL), 0x0700, &IID_IDirectInput7W, (void **)&di, NULL);
    CHECK(hr == DI_OK && di, "DirectInputCreateEx %#lx", (unsigned long)hr);
    if (!di) return;
    void *bad = (void *)1;
    hr = createex(GetModuleHandleW(NULL), 0x0700, &IID_IDirectInput8W, &bad, NULL);
    CHECK(hr == DIERR_NOINTERFACE && bad == (void *)1, "DirectInputCreateEx(IID_IDirectInput8W): %#lx, out %p (want Wine's DIERR_NOINTERFACE, out untouched)", (unsigned long)hr, bad);
    IDirectInputDevice7W *pad = NULL;
    hr = IDirectInput7_CreateDeviceEx(di, &MOCK_PAD_INSTANCE, &IID_IDirectInputDevice7W, (void **)&pad, NULL);
    CHECK(hr == DI_OK && pad, "CreateDeviceEx %#lx", (unsigned long)hr);
    if (!pad) return;
    wrapped_check(pad, "pad (CreateDeviceEx, DirectInput 7 W)");
    IDirectInputDevice8W *p8 = (IDirectInputDevice8W *)pad; /* the same vtable prefix */
    CHECK(IDirectInputDevice7_SetDataFormat(pad, &g_joy) == DI_OK, "SetDataFormat");
    DIPROPDWORD buffer = {{sizeof buffer, sizeof(DIPROPHEADER), 0, DIPH_DEVICE}, 16};
    CHECK(IDirectInputDevice7_SetProperty(pad, DIPROP_BUFFERSIZE, &buffer.diph) == DI_OK, "BUFFERSIZE");
    CHECK(IDirectInputDevice7_Acquire(pad) == DI_OK, "Acquire");
    DIJOYSTATE want;
    padst s0 = {0};
    expect_joy(&s0, DEF, DEF, &want);
    CHECK(wait_joy(p8, &want, NULL, 0), "neutral (v7)");
    DIDEVICEOBJECTDATA_DX3 dx3[32];
    DWORD c = 32;
    IDirectInputDevice7_GetDeviceData(pad, sizeof dx3[0], (DIDEVICEOBJECTDATA *)dx3, &c, 0);
    step(1);
    padst s1 = {1000, -2000, 32767, -32768, 255, 10, -1, -1, (1u << B_A) | (1u << B_START)};
    expect_joy(&s1, DEF, DEF, &want);
    if (wait_joy(p8, &want, NULL, 0)) OK("S1 state through DirectInput 7");
    else CHECK(0, "S1 (v7)");
    c = 32;
    hr = IDirectInputDevice7_GetDeviceData(pad, sizeof dx3[0], (DIDEVICEOBJECTDATA *)dx3, &c, 0);
    CHECK(hr == DI_OK && c == 11 && dx3[0].dwOfs == DIJOFS_X && dx3[0].dwData == (DWORD)want.lX, "DX3 buffered data: %#lx, %lu events", (unsigned long)hr, (unsigned long)c);
    if (hr == DI_OK && c == 11) OK("DirectInput 3 sized buffered data (%lu events)", (unsigned long)c);
    IDirectInputDevice7_Release(pad);
    IDirectInput7_Release(di);

    /* the A path */
    IDirectInputA *dia = NULL;
    hr = createa(GetModuleHandleW(NULL), 0x0500, (void **)&dia, NULL);
    CHECK(hr == DI_OK && dia, "DirectInputCreateA %#lx", (unsigned long)hr);
    if (!dia) return;
    IDirectInputDeviceA *pa = NULL;
    hr = IDirectInput_CreateDevice(dia, &MOCK_PAD_INSTANCE, &pa, NULL);
    CHECK(hr == DI_OK && pa, "CreateDevice A %#lx", (unsigned long)hr);
    if (pa) {
        wrapped_check(pa, "pad (DirectInput 5 A)");
        CHECK(IDirectInputDevice_SetDataFormat(pa, &g_joy) == DI_OK, "SetDataFormat A");
        CHECK(IDirectInputDevice_Acquire(pa) == DI_OK, "Acquire A");
        DIJOYSTATE got;
        hr = IDirectInputDevice_GetDeviceState(pa, sizeof got, &got);
        CHECK(hr == DI_OK && !memcmp(&got, &want, sizeof got), "S1 through the A interface");
        if (hr == DI_OK && !memcmp(&got, &want, sizeof got)) OK("S1 through the A interface");
        test_ff_v7(pa);
        IDirectInputDevice_Release(pa);
    }
    IDirectInput_Release(dia);
}

/* ---- Wine's real DirectInput, renamed next to the DLLs ------------------------------------------- */

static void test_real(HMODULE d8, HMODULE d7) {
    HRESULT(WINAPI * create8)(HINSTANCE, DWORD, REFIID, void **, IUnknown *) = (void *)GetProcAddress(d8, "DirectInput8Create");
    IDirectInput8W *di = NULL;
    HRESULT hr = create8 ? create8(GetModuleHandleW(NULL), 0x0800, &IID_IDirectInput8W, (void **)&di, NULL) : E_FAIL;
    CHECK(hr == DI_OK && di, "real: DirectInput8Create %#lx", (unsigned long)hr);
    if (di) {
        int n = 0;
        hr = IDirectInput8_EnumDevices(di, DI8DEVCLASS_ALL, count_dev, &n, 0);
        CHECK(hr == DI_OK && n >= 2, "real: EnumDevices %#lx, %d devices (want at least Wine's mouse and keyboard)", (unsigned long)hr, n);
        IDirectInputDevice8W *kbd = NULL;
        hr = IDirectInput8_CreateDevice(di, &GUID_SysKeyboard, &kbd, NULL);
        CHECK(hr == DI_OK && kbd, "real: keyboard %#lx", (unsigned long)hr);
        if (kbd) {
            CHECK(IDirectInputDevice8_SetDataFormat(kbd, &g_kbd) == DI_OK, "real: keyboard format");
            CHECK(IDirectInputDevice8_SetCooperativeLevel(kbd, NULL, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND) == DI_OK, "real: cooperative level");
            /* acquiring needs a desktop the runner may not have: reported, not judged */
            hr = IDirectInputDevice8_Acquire(kbd);
            BYTE keys[256];
            HRESULT hs = IDirectInputDevice8_GetDeviceState(kbd, sizeof keys, keys);
            printf("     real: keyboard Acquire %#lx, GetDeviceState %#lx\n", (unsigned long)hr, (unsigned long)hs);
            OK("real Wine DirectInput 8: keyboard created and given a data format through the forward");
            IDirectInputDevice8_Release(kbd);
        }
        IDirectInput8_Release(di);
    }
    HRESULT(WINAPI * createex)(HINSTANCE, DWORD, REFIID, void **, IUnknown *) = (void *)GetProcAddress(d7, "DirectInputCreateEx");
    IDirectInput7W *di7 = NULL;
    hr = createex ? createex(GetModuleHandleW(NULL), 0x0700, &IID_IDirectInput7W, (void **)&di7, NULL) : E_FAIL;
    CHECK(hr == DI_OK && di7, "real: DirectInputCreateEx %#lx", (unsigned long)hr);
    if (di7) {
        IDirectInputDevice7W *kbd = NULL;
        hr = IDirectInput7_CreateDeviceEx(di7, &GUID_SysKeyboard, &IID_IDirectInputDevice7W, (void **)&kbd, NULL);
        CHECK(hr == DI_OK && kbd, "real: keyboard (v7) %#lx", (unsigned long)hr);
        if (kbd) {
            OK("real Wine DirectInput 7: keyboard created through the forward");
            IDirectInputDevice7_Release(kbd);
        }
        IDirectInput7_Release(di7);
    }
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 3) {
        printf("usage: dinput_test.exe <control file> v8|v7|real\n");
        return 2;
    }
    init_formats();
    g_ctl = CreateFileA(argv[1], GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    const char *mode = argv[2];
    HMODULE d8 = LoadLibraryW(L"dinput8.dll"), d7 = LoadLibraryW(L"dinput.dll");
    CHECK(d8 && d7, "load dinput8.dll / dinput.dll");
    WCHAR path[MAX_PATH];
    if (d8 && GetModuleFileNameW(d8, path, MAX_PATH)) printf("     dinput8.dll = %ls\n", path);
    if (d7 && GetModuleFileNameW(d7, path, MAX_PATH)) printf("     dinput.dll = %ls\n", path);
    if (!strcmp(mode, "real")) {
        if (d8 && d7) test_real(d8, d7);
    } else {
        HMODULE mock = LoadLibraryW(!strcmp(mode, "v7") ? L"bannerin_wine_dinput.dll" : L"bannerin_wine_dinput8.dll");
        g_mock_last = mock ? (void *)GetProcAddress(mock, "MockLastDevice") : NULL;
        CHECK(g_mock_last != NULL, "the stand-in's MockLastDevice");
        if (g_mock_last) {
            if (!strcmp(mode, "v7")) test_v7(d7);
            else test_v8(d8);
        }
    }
    step(999);
    printf("%s: %d failure(s)\n", mode, g_fail);
    return g_fail ? 1 : 0;
}
