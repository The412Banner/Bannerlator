/*
 * The stand-in for Wine's DirectInput in the BANNERIN-DInput CI test (never shipped). A CI runner's
 * Wine has no BANNERIN pad, so the test points the DLLs at this instead (BANNERIN_DINPUT_WINE8 /
 * BANNERIN_DINPUT_WINE7): an IDirectInput8 (-DDINPUT_MOCK_V8=1, as bannerin_wine_dinput8.dll) or
 * IDirectInput7 (=0, as bannerin_wine_dinput.dll) with two devices:
 *
 *   - a keyboard (GUID_SysKeyboard): not a HID device, must reach the test unwrapped;
 *   - the slot-0 pad as Wine's DirectInput lists winebus' mapped gamepad: axes X Y RX RY Z RZ, one
 *     POV, 14 buttons, VID/PID 1234:5678 (the generic pad of slot 0), a device path carrying the
 *     evdev layer's serial "&000000000000&", the logical ranges of proton-wine's hid.c.
 *
 * The pad keeps Wine's rules for what the wrapper relies on (dlls/dinput/device.c): Acquire needs a
 * data format, GetDeviceState / GetDeviceData / Poll check acquisition and sizes and return Wine's
 * codes, properties are stored per object and read back by GetProperty, the cooperative level is
 * checked and kept, GetCapabilities / GetObjectInfo answer like Wine's, and the force-feedback
 * calls answer like Wine's for winexinput's &IG_ device, which has no PID collection (no
 * DIDC_FORCEFEEDBACK: CreateEffect / GetForceFeedbackState / SendForceFeedbackCommand
 * DIERR_UNSUPPORTED, GetEffectInfo DIERR_DEVICENOTREG, no effects listed, DIPROP_FFGAIN kept,
 * DIPROP_AUTOCENTER / DIPROP_FFLOAD DIERR_UNSUPPORTED). With MOCK_PAD_FF=1 in the environment when
 * a pad is created it reports DIDC_FORCEFEEDBACK instead (the "override" case, where Wine's device
 * has its own force feedback) and its CreateEffect returns E_ABORT, so the test can tell that the
 * call reached it. Its own state is a marker
 * (every byte 0x5A, buffered data one event at offset 0xFFFF0000): whatever the test reads from it
 * came from "Wine", not from the slot file. MockLastDevice() returns the last device it created, so
 * the test can tell a wrapped device from Wine's own.
 */
#define WIN32_LEAN_AND_MEAN
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <initguid.h>
#include <dinput.h>
#include <stddef.h>
#include <string.h>

/* one source for both stand-ins: each leaves the other one's methods unused */
#pragma GCC diagnostic ignored "-Wunused-function"

#ifndef DINPUT_MOCK_V8
#define DINPUT_MOCK_V8 1
#endif

DEFINE_GUID(MOCK_PAD_INSTANCE, 0x8badf00d, 0x1234, 0x5678, 0x90, 0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67);
/* dinputd.h IID_IDirectInputPIDDriver: joystick_hid.c's guidFFDriver for a device with force feedback */
DEFINE_GUID(MOCK_PID_DRIVER, 0xeec6993a, 0xb3fd, 0x11d2, 0xa9, 0x16, 0x00, 0xc0, 0x4f, 0xb9, 0x86, 0x38);

#define MOCK_STATE_BYTE 0x5a
#define MOCK_EVENT_OFS 0xffff0000u
#define FP(f) ((const void *)(f))

/* ---- the device ------------------------------------------------------------------------------ */

typedef struct dev_vtbl {
    HRESULT(WINAPI *QueryInterface)(void *, REFIID, void **);
    ULONG(WINAPI *AddRef)(void *);
    ULONG(WINAPI *Release)(void *);
    HRESULT(WINAPI *GetCapabilities)(void *, DIDEVCAPS *);
    HRESULT(WINAPI *EnumObjects)(void *, void *, void *, DWORD);
    HRESULT(WINAPI *GetProperty)(void *, REFGUID, DIPROPHEADER *);
    HRESULT(WINAPI *SetProperty)(void *, REFGUID, const DIPROPHEADER *);
    HRESULT(WINAPI *Acquire)(void *);
    HRESULT(WINAPI *Unacquire)(void *);
    HRESULT(WINAPI *GetDeviceState)(void *, DWORD, void *);
    HRESULT(WINAPI *GetDeviceData)(void *, DWORD, DIDEVICEOBJECTDATA *, DWORD *, DWORD);
    HRESULT(WINAPI *SetDataFormat)(void *, const DIDATAFORMAT *);
    HRESULT(WINAPI *SetEventNotification)(void *, HANDLE);
    HRESULT(WINAPI *SetCooperativeLevel)(void *, HWND, DWORD);
    HRESULT(WINAPI *GetObjectInfo)(void *, void *, DWORD, DWORD);
    HRESULT(WINAPI *GetDeviceInfo)(void *, void *);
    HRESULT(WINAPI *RunControlPanel)(void *, HWND, DWORD);
    HRESULT(WINAPI *Initialize)(void *, HINSTANCE, DWORD, REFGUID);
    HRESULT(WINAPI *CreateEffect)(void *, REFGUID, const void *, void **, void *);
    HRESULT(WINAPI *EnumEffects)(void *, void *, void *, DWORD);
    HRESULT(WINAPI *GetEffectInfo)(void *, void *, REFGUID);
    HRESULT(WINAPI *GetForceFeedbackState)(void *, DWORD *);
    HRESULT(WINAPI *SendForceFeedbackCommand)(void *, DWORD);
    HRESULT(WINAPI *EnumCreatedEffectObjects)(void *, void *, void *, DWORD);
    HRESULT(WINAPI *Escape)(void *, void *);
    HRESULT(WINAPI *Poll)(void *);
    HRESULT(WINAPI *SendDeviceData)(void *, DWORD, const void *, DWORD *, DWORD);
    HRESULT(WINAPI *EnumEffectsInFile)(void *, const void *, void *, void *, DWORD);
    HRESULT(WINAPI *WriteEffectToFile)(void *, const void *, DWORD, void *, DWORD);
    HRESULT(WINAPI *BuildActionMap)(void *, void *, const void *, DWORD);
    HRESULT(WINAPI *SetActionMap)(void *, void *, const void *, DWORD);
    HRESULT(WINAPI *GetImageInfo)(void *, void *);
} dev_vtbl;

typedef struct obj {
    GUID type;
    DWORD ofs, dwtype, flags;
    WORD page, usage;
    LONG lmin, lmax;
    LONG rmin, rmax;
    DWORD deadzone, saturation;
    UINT_PTR app_data;
    const WCHAR *name;
} obj;

typedef struct dev {
    const dev_vtbl *vw;
    const dev_vtbl *va;
    LONG ref;
    int pad;
    int ff;          /* reports DIDC_FORCEFEEDBACK (MOCK_PAD_FF=1) */
    int exclusive;   /* the cooperative level asked for DISCL_EXCLUSIVE */
    DWORD ffgain, autocenter;
    int acquired;
    DWORD format_size;
    DWORD buffersize;
    HANDLE event;
    obj objs[21];
    int nobj;
} dev;

static void *g_last_device;

__declspec(dllexport) void *WINAPI MockLastDevice(void) { return g_last_device; }

static dev *dw(void *p) { return (dev *)p; }
static dev *da(void *p) { return (dev *)((char *)p - offsetof(dev, va)); }

static HRESULT dev_qi(dev *d, REFIID iid, void **out) {
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirectInputDeviceW) || IsEqualGUID(iid, &IID_IDirectInputDevice2W) ||
        IsEqualGUID(iid, &IID_IDirectInputDevice7W) || IsEqualGUID(iid, &IID_IDirectInputDevice8W)) {
        InterlockedIncrement(&d->ref);
        *out = &d->vw;
        return S_OK;
    }
    if (IsEqualGUID(iid, &IID_IDirectInputDeviceA) || IsEqualGUID(iid, &IID_IDirectInputDevice2A) ||
        IsEqualGUID(iid, &IID_IDirectInputDevice7A) || IsEqualGUID(iid, &IID_IDirectInputDevice8A)) {
        InterlockedIncrement(&d->ref);
        *out = &d->va;
        return S_OK;
    }
    return E_NOINTERFACE;
}

static ULONG dev_release(dev *d) {
    LONG n = InterlockedDecrement(&d->ref);
    if (!n) HeapFree(GetProcessHeap(), 0, d);
    return (ULONG)n;
}

static obj *find_obj(dev *d, const DIPROPHEADER *h) {
    for (int i = 0; i < d->nobj; i++) {
        if (h->dwHow == DIPH_BYID && (d->objs[i].dwtype & 0xffffff) == (h->dwObj & 0xffffff)) return &d->objs[i];
        if (h->dwHow == DIPH_BYOFFSET && d->objs[i].ofs == h->dwObj) return &d->objs[i];
    }
    return NULL;
}

/* Wine's check_property for the device-wide force-feedback properties (device.c:812-1003) */
static int ff_prop(UINT_PTR id) {
    return id == (UINT_PTR)DIPROP_FFGAIN || id == (UINT_PTR)DIPROP_AUTOCENTER || id == (UINT_PTR)DIPROP_FFLOAD;
}

static HRESULT ff_prop_header(const DIPROPHEADER *h) {
    if (h->dwSize != sizeof(DIPROPDWORD)) return DIERR_INVALIDPARAM;
    if (h->dwHow != DIPH_DEVICE) return DIERR_UNSUPPORTED;
    if (h->dwObj) return DIERR_INVALIDPARAM;
    return DI_OK;
}

static HRESULT dev_getprop(dev *d, REFGUID g, DIPROPHEADER *h) {
    if (!h || h->dwHeaderSize != sizeof(DIPROPHEADER)) return DIERR_INVALIDPARAM;
    UINT_PTR id = (UINT_PTR)g;
    if (id >= 0x10000) return DI_OK;
    if (ff_prop(id)) {
        HRESULT hr = ff_prop_header(h);
        if (FAILED(hr)) return hr;
        DIPROPDWORD *v = (DIPROPDWORD *)h;
        if (id == (UINT_PTR)DIPROP_FFGAIN) { v->dwData = d->ffgain; return DI_OK; }
        if (!d->ff) return DIERR_UNSUPPORTED;
        if (id == (UINT_PTR)DIPROP_AUTOCENTER) { v->dwData = d->autocenter; return DI_OK; }
        if (!(d->acquired && d->exclusive)) return DIERR_NOTEXCLUSIVEACQUIRED;
        v->dwData = 0;
        return DI_OK;
    }
    if (id == (UINT_PTR)DIPROP_BUFFERSIZE) { ((DIPROPDWORD *)h)->dwData = d->buffersize; return DI_OK; }
    if (id == (UINT_PTR)DIPROP_GUIDANDPATH) {
        if (!d->pad) return DIERR_UNSUPPORTED;
        DIPROPGUIDANDPATH *p = (DIPROPGUIDANDPATH *)h;
        lstrcpyW(p->wszPath, L"\\\\?\\hid#vid_1234&pid_5678&ig_00#1&000000000000&0&0&1#{4d1e55b2-f16f-11cf-88cb-001111000030}");
        return DI_OK;
    }
    if (h->dwHow == DIPH_DEVICE) return DIERR_UNSUPPORTED;
    obj *o = find_obj(d, h);
    if (!o) return DIERR_NOTFOUND;
    if (id == (UINT_PTR)DIPROP_RANGE) { ((DIPROPRANGE *)h)->lMin = o->rmin; ((DIPROPRANGE *)h)->lMax = o->rmax; return DI_OK; }
    if (id == (UINT_PTR)DIPROP_LOGICALRANGE) {
        if (!DINPUT_MOCK_V8) return DIERR_UNSUPPORTED;
        ((DIPROPRANGE *)h)->lMin = o->lmin; ((DIPROPRANGE *)h)->lMax = o->lmax; return DI_OK;
    }
    if (id == (UINT_PTR)DIPROP_DEADZONE) { ((DIPROPDWORD *)h)->dwData = o->deadzone; return DI_OK; }
    if (id == (UINT_PTR)DIPROP_SATURATION) { ((DIPROPDWORD *)h)->dwData = o->saturation; return DI_OK; }
    if (id == (UINT_PTR)DIPROP_APPDATA) { ((DIPROPPOINTER *)h)->uData = o->app_data; return DI_OK; }
    return DIERR_UNSUPPORTED;
}

static HRESULT dev_setprop(dev *d, REFGUID g, const DIPROPHEADER *h) {
    if (!h || h->dwHeaderSize != sizeof(DIPROPHEADER)) return DIERR_INVALIDPARAM;
    UINT_PTR id = (UINT_PTR)g;
    if (id >= 0x10000) return DI_OK;
    if (ff_prop(id)) {
        HRESULT hr = ff_prop_header(h);
        if (FAILED(hr)) return hr;
        DWORD v = ((const DIPROPDWORD *)h)->dwData;
        if (id == (UINT_PTR)DIPROP_AUTOCENTER && d->acquired) return DIERR_ACQUIRED;
        if (id == (UINT_PTR)DIPROP_FFLOAD) return DIERR_READONLY;
        if (id == (UINT_PTR)DIPROP_FFGAIN && v > 10000) return DIERR_INVALIDPARAM;
        if (id == (UINT_PTR)DIPROP_AUTOCENTER && v > 1) return DIERR_INVALIDPARAM;
        if (id == (UINT_PTR)DIPROP_AUTOCENTER) {
            if (!d->ff) return DIERR_UNSUPPORTED;
            d->autocenter = v;
            return DI_OK;
        }
        d->ffgain = v;
        return DI_OK;
    }
    if (id == (UINT_PTR)DIPROP_BUFFERSIZE) {
        if (d->acquired) return DIERR_ACQUIRED;
        d->buffersize = ((const DIPROPDWORD *)h)->dwData;
        return DI_OK;
    }
    for (int i = 0; i < d->nobj; i++) {
        obj *o = &d->objs[i];
        int axis = (o->dwtype & DIDFT_AXIS) != 0;
        int hit = h->dwHow == DIPH_DEVICE || (h->dwHow == DIPH_BYID && (o->dwtype & 0xffffff) == (h->dwObj & 0xffffff)) ||
                  (h->dwHow == DIPH_BYOFFSET && o->ofs == h->dwObj);
        if (!hit) continue;
        if (id == (UINT_PTR)DIPROP_RANGE && axis) { o->rmin = ((const DIPROPRANGE *)h)->lMin; o->rmax = ((const DIPROPRANGE *)h)->lMax; }
        if (id == (UINT_PTR)DIPROP_DEADZONE && axis) o->deadzone = ((const DIPROPDWORD *)h)->dwData;
        if (id == (UINT_PTR)DIPROP_SATURATION && axis) o->saturation = ((const DIPROPDWORD *)h)->dwData;
        if (id == (UINT_PTR)DIPROP_APPDATA) o->app_data = ((const DIPROPPOINTER *)h)->uData;
    }
    return DI_OK;
}

static HRESULT dev_info_w(dev *d, DIDEVICEINSTANCEW *i) {
    if (!i || i->dwSize != sizeof(DIDEVICEINSTANCEW)) return DIERR_INVALIDPARAM;
    memset((char *)i + 4, 0, sizeof(*i) - 4);
    if (d->pad) {
        i->guidInstance = MOCK_PAD_INSTANCE;
        i->guidProduct = (GUID){MAKELONG(0x1234, 0x5678), 0, 0, {0, 0, 'P', 'I', 'D', 'V', 'I', 'D'}};
        i->dwDevType = DINPUT_MOCK_V8 ? (DI8DEVTYPE_GAMEPAD | (DI8DEVTYPEGAMEPAD_STANDARD << 8) | DIDEVTYPE_HID)
                                      : (DIDEVTYPE_JOYSTICK | (DIDEVTYPEJOYSTICK_GAMEPAD << 8) | DIDEVTYPE_HID);
        lstrcpyW(i->tszInstanceName, L"Generic HID Gamepad 0");
        lstrcpyW(i->tszProductName, L"Generic HID Gamepad 0");
        if (d->ff) i->guidFFDriver = MOCK_PID_DRIVER;
        i->wUsagePage = 1;
        i->wUsage = 5;
    } else {
        i->guidInstance = GUID_SysKeyboard;
        i->guidProduct = GUID_SysKeyboard;
        i->dwDevType = DINPUT_MOCK_V8 ? (DI8DEVTYPE_KEYBOARD | (DI8DEVTYPEKEYBOARD_PCENH << 8)) : DIDEVTYPE_KEYBOARD;
        lstrcpyW(i->tszInstanceName, L"Keyboard");
        lstrcpyW(i->tszProductName, L"Wine Keyboard");
    }
    return DI_OK;
}

static HRESULT dev_enum_w(dev *d, LPDIENUMDEVICEOBJECTSCALLBACKW cb, void *ctx, DWORD flags) {
    if (!cb) return DIERR_INVALIDPARAM;
    /* Wine's dinput_device_EnumObjects takes no other flags (DIDFT_FFACTUATOR, ... -> invalid) */
    if (flags & ~(DIDFT_AXIS | DIDFT_POV | DIDFT_BUTTON | DIDFT_NODATA | DIDFT_COLLECTION)) return DIERR_INVALIDPARAM;
    DWORD passes[] = {DIDFT_AXIS, DIDFT_POV, DIDFT_BUTTON};
    for (int p = 0; p < 3; p++) {
        if (flags != DIDFT_ALL && !(flags & passes[p])) continue;
        for (int i = 0; i < d->nobj; i++) {
            obj *o = &d->objs[i];
            if (!(DIDFT_GETTYPE(o->dwtype) & passes[p])) continue;
            DIDEVICEOBJECTINSTANCEW inst;
            memset(&inst, 0, sizeof(inst));
            inst.dwSize = sizeof(inst);
            inst.guidType = o->type;
            inst.dwOfs = o->ofs;
            inst.dwType = o->dwtype;
            inst.dwFlags = o->flags;
            lstrcpyW(inst.tszName, o->name);
            inst.wUsagePage = o->page;
            inst.wUsage = o->usage;
            if (!cb(&inst, ctx)) return DI_OK;
        }
    }
    return DI_OK;
}

static void fill_obj(const obj *o, DIDEVICEOBJECTINSTANCEW *inst, DWORD size) {
    memset(inst, 0, size);
    inst->dwSize = size;
    inst->guidType = o->type;
    inst->dwOfs = o->ofs;
    inst->dwType = o->dwtype;
    inst->dwFlags = o->flags;
    lstrcpyW(inst->tszName, o->name);
    if (size == sizeof(DIDEVICEOBJECTINSTANCEW)) {
        inst->wUsagePage = o->page;
        inst->wUsage = o->usage;
    }
}

/* device.c dinput_device_GetObjectInfo (W) */
static HRESULT dev_objinfo_w(dev *d, DIDEVICEOBJECTINSTANCEW *inst, DWORD obj_, DWORD how) {
    if (!inst) return E_POINTER;
    if (inst->dwSize != sizeof(DIDEVICEOBJECTINSTANCE_DX3W) && inst->dwSize != sizeof(DIDEVICEOBJECTINSTANCEW)) return DIERR_INVALIDPARAM;
    if (how == DIPH_DEVICE || how > DIPH_BYUSAGE) return DIERR_INVALIDPARAM;
    for (int i = 0; i < d->nobj; i++) {
        obj *o = &d->objs[i];
        int hit = (how == DIPH_BYID && (o->dwtype & 0xffffff) == (obj_ & 0xffffff)) || (how == DIPH_BYOFFSET && o->ofs == obj_) ||
                  (how == DIPH_BYUSAGE && HIWORD(obj_) == o->page && LOWORD(obj_) == o->usage);
        if (hit) {
            fill_obj(o, inst, inst->dwSize);
            return DI_OK;
        }
    }
    return DIERR_NOTFOUND;
}

/* device.c dinput_device_GetCapabilities */
static HRESULT dev_caps(dev *d, DIDEVCAPS *c) {
    if (!c) return E_POINTER;
    if (c->dwSize != sizeof(DIDEVCAPS_DX3) && c->dwSize != sizeof(DIDEVCAPS)) return DIERR_INVALIDPARAM;
    DWORD size = c->dwSize;
    memset(c, 0, size);
    c->dwSize = size;
    c->dwFlags = DIDC_ATTACHED | DIDC_EMULATED | (d->ff ? DIDC_FORCEFEEDBACK : 0);
    if (d->pad) {
        c->dwDevType = DINPUT_MOCK_V8 ? (DI8DEVTYPE_GAMEPAD | (DI8DEVTYPEGAMEPAD_STANDARD << 8) | DIDEVTYPE_HID)
                                      : (DIDEVTYPE_JOYSTICK | (DIDEVTYPEJOYSTICK_GAMEPAD << 8) | DIDEVTYPE_HID);
        c->dwAxes = 6;
        c->dwButtons = 14;
        c->dwPOVs = 1;
    }
    return DI_OK;
}

/* device.c dinput_device_SetCooperativeLevel (no window checks here) */
static HRESULT dev_coop(dev *d, DWORD f) {
    DWORD ex = f & (DISCL_EXCLUSIVE | DISCL_NONEXCLUSIVE), fb = f & (DISCL_FOREGROUND | DISCL_BACKGROUND);
    if (!ex || ex == (DISCL_EXCLUSIVE | DISCL_NONEXCLUSIVE) || !fb || fb == (DISCL_FOREGROUND | DISCL_BACKGROUND)) return DIERR_INVALIDPARAM;
    if (d->acquired) return DIERR_ACQUIRED;
    d->exclusive = (f & DISCL_EXCLUSIVE) != 0;
    return DI_OK;
}

static HRESULT dev_state(dev *d, DWORD size, void *data) {
    if (!data) return DIERR_INVALIDPARAM;
    if (!d->acquired) return DIERR_NOTACQUIRED;
    if (!d->format_size || size != d->format_size) return DIERR_INVALIDPARAM;
    memset(data, MOCK_STATE_BYTE, size);
    return DI_OK;
}

static HRESULT dev_data(dev *d, DWORD size, DIDEVICEOBJECTDATA *data, DWORD *count, DWORD flags) {
    if (!d->buffersize) return DIERR_NOTBUFFERED;
    if (!d->acquired) return DIERR_NOTACQUIRED;
    if (size < sizeof(DIDEVICEOBJECTDATA_DX3)) return DIERR_INVALIDPARAM;
    (void)flags;
    /* one marker event for every call that asks for data, none for a count-only call */
    if (data && *count) {
        memset(data, 0, size);
        data->dwOfs = MOCK_EVENT_OFS;
        data->dwData = 0x5a5a;
        *count = 1;
    } else {
        *count = 0;
    }
    return DI_OK;
}

static HRESULT dev_format(dev *d, const DIDATAFORMAT *f) {
    if (!f) return E_POINTER;
    if (f->dwSize != sizeof(DIDATAFORMAT) || f->dwObjSize != sizeof(DIOBJECTDATAFORMAT)) return DIERR_INVALIDPARAM;
    if (d->acquired) return DIERR_ACQUIRED;
    d->format_size = f->dwDataSize;
    return DI_OK;
}

static HRESULT WINAPI qi_w(void *p, REFIID iid, void **out) { return dev_qi(dw(p), iid, out); }
static HRESULT WINAPI qi_a(void *p, REFIID iid, void **out) { return dev_qi(da(p), iid, out); }
static ULONG WINAPI ar_w(void *p) { return (ULONG)InterlockedIncrement(&dw(p)->ref); }
static ULONG WINAPI ar_a(void *p) { return (ULONG)InterlockedIncrement(&da(p)->ref); }
static ULONG WINAPI rel_w(void *p) { return dev_release(dw(p)); }
static ULONG WINAPI rel_a(void *p) { return dev_release(da(p)); }
static HRESULT WINAPI caps_w(void *p, DIDEVCAPS *c) { return dev_caps(dw(p), c); }
static HRESULT WINAPI caps_a(void *p, DIDEVCAPS *c) { return dev_caps(da(p), c); }
static HRESULT WINAPI enum_w(void *p, void *cb, void *ctx, DWORD f) { return dev_enum_w(dw(p), (LPDIENUMDEVICEOBJECTSCALLBACKW)cb, ctx, f); }
static HRESULT WINAPI enum_a(void *p, void *cb, void *ctx, DWORD f) { (void)p; (void)cb; (void)ctx; (void)f; return E_NOTIMPL; }
static HRESULT WINAPI gp_w(void *p, REFGUID g, DIPROPHEADER *h) { return dev_getprop(dw(p), g, h); }
static HRESULT WINAPI gp_a(void *p, REFGUID g, DIPROPHEADER *h) { return dev_getprop(da(p), g, h); }
static HRESULT WINAPI sp_w(void *p, REFGUID g, const DIPROPHEADER *h) { return dev_setprop(dw(p), g, h); }
static HRESULT WINAPI sp_a(void *p, REFGUID g, const DIPROPHEADER *h) { return dev_setprop(da(p), g, h); }
static HRESULT acq(dev *d) {
    if (!d->format_size) return DIERR_INVALIDPARAM;
    if (d->acquired) return DI_NOEFFECT;
    d->acquired = 1;
    return DI_OK;
}
static HRESULT unacq(dev *d) {
    if (!d->acquired) return DI_NOEFFECT;
    d->acquired = 0;
    return DI_OK;
}
static HRESULT WINAPI acq_w(void *p) { return acq(dw(p)); }
static HRESULT WINAPI acq_a(void *p) { return acq(da(p)); }
static HRESULT WINAPI unacq_w(void *p) { return unacq(dw(p)); }
static HRESULT WINAPI unacq_a(void *p) { return unacq(da(p)); }
static HRESULT WINAPI st_w(void *p, DWORD n, void *b) { return dev_state(dw(p), n, b); }
static HRESULT WINAPI st_a(void *p, DWORD n, void *b) { return dev_state(da(p), n, b); }
static HRESULT WINAPI dd_w(void *p, DWORD n, DIDEVICEOBJECTDATA *b, DWORD *c, DWORD f) { return dev_data(dw(p), n, b, c, f); }
static HRESULT WINAPI dd_a(void *p, DWORD n, DIDEVICEOBJECTDATA *b, DWORD *c, DWORD f) { return dev_data(da(p), n, b, c, f); }
static HRESULT WINAPI fmt_w(void *p, const DIDATAFORMAT *f) { return dev_format(dw(p), f); }
static HRESULT WINAPI fmt_a(void *p, const DIDATAFORMAT *f) { return dev_format(da(p), f); }
static HRESULT WINAPI ev_w(void *p, HANDLE h) { dw(p)->event = h; return DI_OK; }
static HRESULT WINAPI ev_a(void *p, HANDLE h) { da(p)->event = h; return DI_OK; }
static HRESULT WINAPI coop_w(void *p, HWND h, DWORD f) { (void)h; return dev_coop(dw(p), f); }
static HRESULT WINAPI coop_a(void *p, HWND h, DWORD f) { (void)h; return dev_coop(da(p), f); }
static HRESULT WINAPI oi_w(void *p, void *i, DWORD o, DWORD h) { return dev_objinfo_w(dw(p), (DIDEVICEOBJECTINSTANCEW *)i, o, h); }
static HRESULT WINAPI oi_a(void *p, void *i, DWORD o, DWORD h) { (void)p; (void)i; (void)o; (void)h; return E_NOTIMPL; }
static HRESULT WINAPI di_w(void *p, void *i) { return dev_info_w(dw(p), (DIDEVICEINSTANCEW *)i); }
static HRESULT WINAPI di_a(void *p, void *i) { (void)p; (void)i; return E_NOTIMPL; }
static HRESULT WINAPI cpl_any(void *p, HWND h, DWORD f) { (void)p; (void)h; (void)f; return DI_OK; }
static HRESULT WINAPI init_any(void *p, HINSTANCE h, DWORD v, REFGUID g) { (void)p; (void)h; (void)v; (void)g; return DI_OK; }
static HRESULT dev_ce(dev *d, void **o) {
    if (!o) return E_POINTER;
    *o = NULL;
    return d->ff ? E_ABORT : DIERR_UNSUPPORTED;
}
static HRESULT WINAPI ce_w(void *p, REFGUID g, const void *e, void **o, void *u) { (void)g; (void)e; (void)u; return dev_ce(dw(p), o); }
static HRESULT WINAPI ce_a(void *p, REFGUID g, const void *e, void **o, void *u) { (void)g; (void)e; (void)u; return dev_ce(da(p), o); }
static HRESULT WINAPI ee_any(void *p, void *cb, void *ctx, DWORD t) { (void)p; (void)cb; (void)ctx; (void)t; return DI_OK; }
static HRESULT WINAPI ei_any(void *p, void *i, REFGUID g) { (void)p; (void)i; (void)g; return DIERR_DEVICENOTREG; }
static HRESULT WINAPI ffs_any(void *p, DWORD *o) { (void)p; if (o) *o = 0; return DIERR_UNSUPPORTED; }
static HRESULT WINAPI ffc_any(void *p, DWORD c) { (void)p; (void)c; return DIERR_UNSUPPORTED; }
static HRESULT WINAPI ece_any(void *p, void *cb, void *ctx, DWORD f) { (void)p; (void)cb; (void)ctx; (void)f; return DI_OK; }
static HRESULT WINAPI esc_any(void *p, void *e) { (void)p; (void)e; return DI_OK; }
static HRESULT poll_(dev *d) { return d->acquired ? DI_NOEFFECT : DIERR_NOTACQUIRED; }
static HRESULT WINAPI poll_w(void *p) { return poll_(dw(p)); }
static HRESULT WINAPI poll_a(void *p) { return poll_(da(p)); }
static HRESULT WINAPI sdd_any(void *p, DWORD n, const void *b, DWORD *c, DWORD f) { (void)p; (void)n; (void)b; (void)c; (void)f; return DI_OK; }
static HRESULT WINAPI eif_any(void *p, const void *n, void *cb, void *ctx, DWORD f) { (void)p; (void)n; (void)cb; (void)ctx; (void)f; return DI_OK; }
static HRESULT WINAPI wef_any(void *p, const void *n, DWORD c, void *e, DWORD f) { (void)p; (void)n; (void)c; (void)e; (void)f; return DI_OK; }
static HRESULT WINAPI bam_any(void *p, void *f, const void *u, DWORD fl) { (void)p; (void)f; (void)u; (void)fl; return DI_NOEFFECT; }
static HRESULT WINAPI sam_any(void *p, void *f, const void *u, DWORD fl) { (void)p; (void)f; (void)u; (void)fl; return DI_NOEFFECT; }
static HRESULT WINAPI gii_any(void *p, void *h) { (void)p; (void)h; return DI_OK; }

static const dev_vtbl VT_W = {qi_w, ar_w, rel_w, caps_w, enum_w, gp_w, sp_w, acq_w, unacq_w, st_w, dd_w, fmt_w, ev_w, coop_w, oi_w,
                              di_w, cpl_any, init_any, ce_w, ee_any, ei_any, ffs_any, ffc_any, ece_any, esc_any, poll_w, sdd_any,
                              eif_any, wef_any, bam_any, sam_any, gii_any};
static const dev_vtbl VT_A = {qi_a, ar_a, rel_a, caps_a, enum_a, gp_a, sp_a, acq_a, unacq_a, st_a, dd_a, fmt_a, ev_a, coop_a, oi_a,
                              di_a, cpl_any, init_any, ce_a, ee_any, ei_any, ffs_any, ffc_any, ece_any, esc_any, poll_a, sdd_any,
                              eif_any, wef_any, bam_any, sam_any, gii_any};

static void add_obj(dev *d, const GUID *g, DWORD ofs, DWORD type, WORD page, WORD usage, LONG lmin, LONG lmax, LONG rmax, const WCHAR *name) {
    obj *o = &d->objs[d->nobj++];
    memset(o, 0, sizeof(*o));
    o->type = *g;
    o->ofs = ofs;
    o->dwtype = type;
    o->flags = (type & DIDFT_AXIS) ? DIDOI_ASPECTPOSITION : 0;
    o->page = page;
    o->usage = usage;
    o->lmin = lmin;
    o->lmax = lmax;
    o->rmin = 0;
    o->rmax = rmax;
    o->saturation = 10000;
    o->app_data = (UINT_PTR)-1;
    o->name = name;
}

static void *new_device(int pad) {
    dev *d = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(dev));
    d->vw = &VT_W;
    d->va = &VT_A;
    d->ref = 1;
    d->pad = pad;
    d->ffgain = 10000;
    d->autocenter = DIPROPAUTOCENTER_ON;
    if (pad) {
        char v[8];
        d->ff = GetEnvironmentVariableA("MOCK_PAD_FF", v, sizeof v) == 1 && v[0] == '1';
        /* Wine's order for winebus' gamepad: the value caps in descriptor order, then the buttons */
        add_obj(d, &GUID_XAxis, 0, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(0), 1, 0x30, -32768, 32767, 65535, L"X Axis");
        add_obj(d, &GUID_YAxis, 4, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(1), 1, 0x31, -32768, 32767, 65535, L"Y Axis");
        add_obj(d, &GUID_RxAxis, 8, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(3), 1, 0x33, -32768, 32767, 65535, L"X Rotation");
        add_obj(d, &GUID_RyAxis, 12, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(4), 1, 0x34, -32768, 32767, 65535, L"Y Rotation");
        add_obj(d, &GUID_ZAxis, 16, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(2), 1, 0x32, 0, 32767, 65535, L"Z Axis");
        add_obj(d, &GUID_RzAxis, 20, DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE(5), 1, 0x35, 0, 32767, 65535, L"Z Rotation");
        add_obj(d, &GUID_POV, 24, DIDFT_POV | DIDFT_MAKEINSTANCE(0), 1, 0x39, 1, 8, 31500, L"Hat Switch");
        static const WCHAR *names[14] = {L"Button 0", L"Button 1", L"Button 2", L"Button 3", L"Button 4", L"Button 5", L"Button 6",
                                         L"Button 7", L"Button 8", L"Button 9", L"Button 10", L"Button 11", L"Button 12", L"Button 13"};
        for (int b = 0; b < 14; b++)
            add_obj(d, &GUID_Button, 28 + b, DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE(b), 9, (WORD)(b + 1), 0, 1, 0, names[b]);
    }
    g_last_device = &d->vw;
    return &d->vw;
}

/* ---- IDirectInput -------------------------------------------------------------------------- */

typedef struct di {
    const void *vw;
    const void *va;
    LONG ref;
    DWORD version;
} di;

static di *iw(void *p) { return (di *)p; }
static di *ia(void *p) { return (di *)((char *)p - offsetof(di, va)); }

static HRESULT di_qi(di *d, REFIID iid, void **out) {
    *out = NULL;
#if DINPUT_MOCK_V8
    if (IsEqualGUID(iid, &IID_IDirectInput8A)) *out = &d->va;
    else if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirectInput8W)) *out = &d->vw;
#else
    if (IsEqualGUID(iid, &IID_IDirectInputA) || IsEqualGUID(iid, &IID_IDirectInput2A) || IsEqualGUID(iid, &IID_IDirectInput7A)) *out = &d->va;
    else if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IDirectInputW) || IsEqualGUID(iid, &IID_IDirectInput2W) ||
             IsEqualGUID(iid, &IID_IDirectInput7W)) *out = &d->vw;
#endif
    if (!*out) return E_NOINTERFACE;
    InterlockedIncrement(&d->ref);
    return S_OK;
}

static ULONG di_release(di *d) {
    LONG n = InterlockedDecrement(&d->ref);
    if (!n) HeapFree(GetProcessHeap(), 0, d);
    return (ULONG)n;
}

static HRESULT di_create(di *d, REFGUID g, void **out, int ansi) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!d->version) return DIERR_NOTINITIALIZED;
    int pad;
    if (IsEqualGUID(g, &GUID_SysKeyboard)) pad = 0;
    else if (IsEqualGUID(g, &MOCK_PAD_INSTANCE)) pad = 1;
    else return DIERR_DEVICENOTREG;
    void *w = new_device(pad);
    if (ansi) {
        *out = &dw(w)->va;
        g_last_device = *out;
    } else {
        *out = w;
    }
    return DI_OK;
}

/* Wine's EnumDevices: with DIEDFL_FORCEFEEDBACK only devices with a guidFFDriver (dinput.c try_enum_device) */
static HRESULT di_enum(di *d, DWORD type, LPDIENUMDEVICESCALLBACKW cb, void *ctx, DWORD flags) {
    (void)type;
    if (!cb) return DIERR_INVALIDPARAM;
    if (!d->version) return DIERR_NOTINITIALIZED;
    for (int pad = 0; pad < 2; pad++) {
        dev tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.pad = pad;
        if (pad) {
            char v[8];
            tmp.ff = GetEnvironmentVariableA("MOCK_PAD_FF", v, sizeof v) == 1 && v[0] == '1';
        }
        DIDEVICEINSTANCEW i;
        i.dwSize = sizeof(i);
        dev_info_w(&tmp, &i);
        if ((flags & DIEDFL_FORCEFEEDBACK) && !IsEqualGUID(&i.guidFFDriver, &MOCK_PID_DRIVER)) continue; /* GUID_NULL otherwise */
        if (!cb(&i, ctx)) break;
    }
    return DI_OK;
}

static HRESULT di_init(di *d, HINSTANCE h, DWORD v) {
    if (!h) return DIERR_INVALIDPARAM;
    if (!v) return DIERR_NOTINITIALIZED;
    if (!d->version) d->version = v;
    return DI_OK;
}

typedef BOOL(WINAPI *sem_cb_t)(const DIDEVICEINSTANCEW *, void *, DWORD, DWORD, void *);

static HRESULT WINAPI d_qi_w(void *p, REFIID i, void **o) { return di_qi(iw(p), i, o); }
static HRESULT WINAPI d_qi_a(void *p, REFIID i, void **o) { return di_qi(ia(p), i, o); }
static ULONG WINAPI d_ar_w(void *p) { return (ULONG)InterlockedIncrement(&iw(p)->ref); }
static ULONG WINAPI d_ar_a(void *p) { return (ULONG)InterlockedIncrement(&ia(p)->ref); }
static ULONG WINAPI d_rel_w(void *p) { return di_release(iw(p)); }
static ULONG WINAPI d_rel_a(void *p) { return di_release(ia(p)); }
static HRESULT WINAPI d_cd_w(void *p, REFGUID g, void **o, void *u) { (void)u; return di_create(iw(p), g, o, 0); }
static HRESULT WINAPI d_cd_a(void *p, REFGUID g, void **o, void *u) { (void)u; return di_create(ia(p), g, o, 1); }
static HRESULT WINAPI d_ed_w(void *p, DWORD t, void *cb, void *ctx, DWORD f) { return di_enum(iw(p), t, (LPDIENUMDEVICESCALLBACKW)cb, ctx, f); }
static HRESULT WINAPI d_ed_a(void *p, DWORD t, void *cb, void *ctx, DWORD f) { (void)p; (void)t; (void)cb; (void)ctx; (void)f; return E_NOTIMPL; }
static HRESULT WINAPI d_st_any(void *p, REFGUID g) { (void)p; return IsEqualGUID(g, &MOCK_PAD_INSTANCE) ? DI_OK : DI_NOTATTACHED; }
static HRESULT WINAPI d_cpl_any(void *p, HWND h, DWORD f) { (void)p; (void)h; (void)f; return DI_OK; }
static HRESULT WINAPI d_init_w(void *p, HINSTANCE h, DWORD v) { return di_init(iw(p), h, v); }
static HRESULT WINAPI d_init_a(void *p, HINSTANCE h, DWORD v) { return di_init(ia(p), h, v); }
static HRESULT WINAPI d_fd_any(void *p, REFGUID g, const void *n, GUID *o) { (void)p; (void)g; (void)n; (void)o; return DIERR_DEVICENOTREG; }
static HRESULT di_createex(di *d, REFGUID g, REFIID iid, void **out, int ansi_default) {
    void *dev_w = NULL;
    HRESULT hr = di_create(d, g, &dev_w, 0);
    if (FAILED(hr)) return hr;
    (void)ansi_default;
    hr = dev_qi(dw(dev_w), iid, out);
    dev_release(dw(dev_w));
    if (SUCCEEDED(hr)) g_last_device = *out;
    return hr;
}
static HRESULT WINAPI d_cdx_w(void *p, REFGUID g, REFIID i, void **o, void *u) { (void)u; return di_createex(iw(p), g, i, o, 0); }
static HRESULT WINAPI d_cdx_a(void *p, REFGUID g, REFIID i, void **o, void *u) { (void)u; return di_createex(ia(p), g, i, o, 1); }
static HRESULT WINAPI d_sem_w(void *p, const void *u, void *f, void *cb, void *ctx, DWORD fl) {
    (void)u; (void)f; (void)fl;
    di *d = iw(p);
    void *pad = NULL;
    HRESULT hr = di_create(d, &MOCK_PAD_INSTANCE, &pad, 0);
    if (FAILED(hr)) return hr;
    dev tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.pad = 1;
    DIDEVICEINSTANCEW i;
    i.dwSize = sizeof(i);
    dev_info_w(&tmp, &i);
    ((sem_cb_t)cb)(&i, pad, 0, 0, ctx);
    dev_release(dw(pad));
    return DI_OK;
}
static HRESULT WINAPI d_sem_a(void *p, const void *u, void *f, void *cb, void *ctx, DWORD fl) { (void)p; (void)u; (void)f; (void)cb; (void)ctx; (void)fl; return E_NOTIMPL; }
static HRESULT WINAPI d_cfg_any(void *p, void *cb, void *pa, DWORD f, void *ctx) { (void)p; (void)cb; (void)pa; (void)f; (void)ctx; return E_NOTIMPL; }

#if DINPUT_MOCK_V8
static const void *const DVT_W[] = {FP(d_qi_w), FP(d_ar_w), FP(d_rel_w), FP(d_cd_w), FP(d_ed_w), FP(d_st_any), FP(d_cpl_any), FP(d_init_w), FP(d_fd_any), FP(d_sem_w), FP(d_cfg_any)};
static const void *const DVT_A[] = {FP(d_qi_a), FP(d_ar_a), FP(d_rel_a), FP(d_cd_a), FP(d_ed_a), FP(d_st_any), FP(d_cpl_any), FP(d_init_a), FP(d_fd_any), FP(d_sem_a), FP(d_cfg_any)};
#else
static const void *const DVT_W[] = {FP(d_qi_w), FP(d_ar_w), FP(d_rel_w), FP(d_cd_w), FP(d_ed_w), FP(d_st_any), FP(d_cpl_any), FP(d_init_w), FP(d_fd_any), FP(d_cdx_w)};
static const void *const DVT_A[] = {FP(d_qi_a), FP(d_ar_a), FP(d_rel_a), FP(d_cd_a), FP(d_ed_a), FP(d_st_any), FP(d_cpl_any), FP(d_init_a), FP(d_fd_any), FP(d_cdx_a)};
#endif

static di *new_di(void) {
    di *d = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(di));
    d->vw = DVT_W;
    d->va = DVT_A;
    d->ref = 1;
    return d;
}

static HRESULT create(HINSTANCE h, DWORD v, REFIID iid, void **out, IUnknown *outer) {
    /* Wine's interface checks first (dinput.c DirectInput8Create / DirectInputCreateEx) */
#if DINPUT_MOCK_V8
    if (!out) return E_POINTER;
    if (!IsEqualGUID(iid, &IID_IDirectInput8A) && !IsEqualGUID(iid, &IID_IDirectInput8W) && !IsEqualGUID(iid, &IID_IUnknown)) {
        *out = NULL;
        return DIERR_NOINTERFACE;
    }
#else
    if (!IsEqualGUID(iid, &IID_IDirectInputA) && !IsEqualGUID(iid, &IID_IDirectInputW) && !IsEqualGUID(iid, &IID_IDirectInput2A) &&
        !IsEqualGUID(iid, &IID_IDirectInput2W) && !IsEqualGUID(iid, &IID_IDirectInput7A) && !IsEqualGUID(iid, &IID_IDirectInput7W))
        return DIERR_NOINTERFACE;
#endif
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    di *d = new_di();
    HRESULT hr = di_init(d, h, v);
    if (SUCCEEDED(hr)) hr = di_qi(d, iid, out);
    di_release(d);
    return hr;
}

#if DINPUT_MOCK_V8
HRESULT WINAPI DirectInput8Create(HINSTANCE h, DWORD v, REFIID iid, void **out, IUnknown *outer) { return create(h, v, iid, out, outer); }
#else
HRESULT WINAPI DirectInputCreateEx(HINSTANCE h, DWORD v, REFIID iid, void **out, IUnknown *outer) { return create(h, v, iid, out, outer); }
#endif

/* ---- COM: the class factory -------------------------------------------------------------------- */

static HRESULT WINAPI cf_qi(void *p, REFIID iid, void **out) {
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IClassFactory)) { *out = p; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI cf_ar(void *p) { (void)p; return 2; }
static ULONG WINAPI cf_rel(void *p) { (void)p; return 1; }
static HRESULT WINAPI cf_ci(void *p, IUnknown *outer, REFIID iid, void **out) {
    (void)p;
    if (outer) return CLASS_E_NOAGGREGATION;
    di *d = new_di();
    HRESULT hr = di_qi(d, iid, out);
    di_release(d);
    return hr;
}
static HRESULT WINAPI cf_lock(void *p, BOOL l) { (void)p; (void)l; return S_OK; }
static const void *const CF_VT[] = {FP(cf_qi), FP(cf_ar), FP(cf_rel), FP(cf_ci), FP(cf_lock)};
static const void *const *g_cf = CF_VT;

HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **out) {
#if DINPUT_MOCK_V8
    if (!IsEqualGUID(clsid, &CLSID_DirectInput8)) return CLASS_E_CLASSNOTAVAILABLE;
#else
    if (!IsEqualGUID(clsid, &CLSID_DirectInput)) return CLASS_E_CLASSNOTAVAILABLE;
#endif
    return cf_qi(&g_cf, iid, out);
}
