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
 *   real    Wine's real builtin DirectInput, renamed next to the DLLs (the app's layout): the
 *           keyboard through dinput8.dll and dinput.dll, created, acquired and read.
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <initguid.h>
#include <dinput.h>
#include <stdio.h>
#include <string.h>

DEFINE_GUID(MOCK_PAD_INSTANCE, 0x8badf00d, 0x1234, 0x5678, 0x90, 0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67);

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
