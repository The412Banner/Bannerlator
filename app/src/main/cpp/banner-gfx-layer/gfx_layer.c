/*
 * Bannerlator graphics tag: tells the HUD which graphics API a game draws with.
 *
 * An implicit Vulkan layer in the game's own process, on when BANNER_GFX_LAYER=1 (the app sets it for
 * every launch; BANNER_GFX_LAYER_DISABLE=1 turns it off). It works with any Wine build, as it sits
 * between Wine and the Vulkan driver:
 *   - vkCreateInstance: what the program says about itself in VkApplicationInfo. DXVK says "DXVK" (from
 *     2.4 on, applicationVersion bit 0 = its D3D9 part), vkd3d says "vkd3d", WineD3D's Vulkan renderer
 *     says "Damavand", Mesa's OpenGL on Vulkan says "mesa zink"; anything else is a Vulkan program.
 *   - vkCreate{Xlib,Xcb,Wayland}SurfaceKHR: which window a surface belongs to.
 *   - vkCreateSwapchainKHR: the program now presents into that window, so the window gets the name:
 *     on X11 the _BANNER_GFX_API property (STRING), on Wayland banner_desktop_v1.set_api for the
 *     surface. The app's X server and compositor hand it to the HUD.
 * Tokens: dxvk-d3d8, dxvk-d3d9, dxvk-d3d11, dxvk (before 2.4), vkd3d, vulkan, opengl, and for WineD3D
 * wined3d-ddraw / -d3d8 / -d3d9 / -d3d11 or wined3d (its D3D part is read from the modules the process
 * has loaded; when that is not one clear answer it stays "wined3d").
 * Only the calls named above pass through this layer; every other Vulkan call goes straight to the
 * next layer or the driver, so nothing changes per frame.
 */
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))

/* ---- loader <-> layer interface (vk_layer.h, not in the NDK) ------------------------------------ */

typedef PFN_vkVoidFunction (VKAPI_PTR *PFN_GetPhysicalDeviceProcAddr)(VkInstance, const char *);

#define LAYER_LINK_INFO 0

struct layer_instance_link {
    struct layer_instance_link *pNext;
    PFN_vkGetInstanceProcAddr pfnNextGetInstanceProcAddr;
    PFN_GetPhysicalDeviceProcAddr pfnNextGetPhysicalDeviceProcAddr;
};
struct layer_instance_create_info {
    VkStructureType sType;              /* VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO */
    const void *pNext;
    int function;
    union { struct layer_instance_link *pLayerInfo; void *other[2]; } u;
};
struct layer_device_link {
    struct layer_device_link *pNext;
    PFN_vkGetInstanceProcAddr pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr pfnNextGetDeviceProcAddr;
};
struct layer_device_create_info {
    VkStructureType sType;              /* VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO */
    const void *pNext;
    int function;
    union { struct layer_device_link *pLayerInfo; void *other; } u;
};
struct negotiate_layer_interface {
    int sType;                          /* 1 = LAYER_NEGOTIATE_INTERFACE_STRUCT */
    void *pNext;
    uint32_t loaderLayerInterfaceVersion;
    PFN_vkGetInstanceProcAddr pfnGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr pfnGetDeviceProcAddr;
    PFN_GetPhysicalDeviceProcAddr pfnGetPhysicalDeviceProcAddr;
};

/* ---- window-system surface create infos (vulkan_xlib.h / _xcb.h / _wayland.h need X/Wayland headers) */

#define STYPE_XLIB_SURFACE    1000004000
#define STYPE_XCB_SURFACE     1000005000
#define STYPE_WAYLAND_SURFACE 1000006000

struct xlib_surface_info { VkStructureType sType; const void *pNext; VkFlags flags; void *dpy; unsigned long window; };
struct xcb_surface_info { VkStructureType sType; const void *pNext; VkFlags flags; void *connection; uint32_t window; };
struct wayland_surface_info { VkStructureType sType; const void *pNext; VkFlags flags; void *display; void *surface; };

typedef VkResult (VKAPI_PTR *PFN_create_surface)(VkInstance, const void *, const VkAllocationCallbacks *, VkSurfaceKHR *);

/* ---- what we keep ----------------------------------------------------------------------------- */

enum { KIND_XLIB = 1, KIND_XCB, KIND_WAYLAND };

struct inst {
    struct inst *next;
    void *key;                          /* loader dispatch pointer, shared by the instance's physical devices */
    VkInstance handle;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkDestroyInstance destroy;
    PFN_create_surface xlib, xcb, wayland;
    PFN_vkDestroySurfaceKHR destroy_surface;
    char token[24];
    char engine[48];
    uint32_t engine_version;
};
struct dev {
    struct dev *next;
    void *key;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkDestroyDevice destroy;
    PFN_vkCreateSwapchainKHR create_swapchain;
    char token[24];
    char engine[48];
    uint32_t engine_version;
};
struct surf {
    struct surf *next;
    VkSurfaceKHR handle;
    int kind;
    void *conn;                         /* Display*, xcb_connection_t* or wl_display* */
    uint64_t window;                    /* X11 window */
    void *wl_surface;
    char tagged[24];                    /* last name put on this window */
    char tagged_base[24];               /* the instance's name it came from */
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_tag_lock = PTHREAD_MUTEX_INITIALIZER;   /* the window-system calls below */
static struct inst *g_insts;
static struct dev *g_devs;
static struct surf *g_surfs;

static inline void *dispatch_key(const void *handle) { return *(void *const *)handle; }

static struct inst *find_inst(void *key) {
    for (struct inst *i = g_insts; i; i = i->next) if (i->key == key) return i;
    return NULL;
}
static struct dev *find_dev(void *key) {
    for (struct dev *d = g_devs; d; d = d->next) if (d->key == key) return d;
    return NULL;
}
static struct surf *find_surf(VkSurfaceKHR h) {
    for (struct surf *s = g_surfs; s; s = s->next) if (s->handle == h) return s;
    return NULL;
}

static void copy_str(char *dst, size_t n, const char *src) {
    snprintf(dst, n, "%s", src ? src : "");
}

/* ---- naming ----------------------------------------------------------------------------------- */

static void name_api(const VkApplicationInfo *ai, char *token, size_t n) {
    const char *engine = ai && ai->pEngineName ? ai->pEngineName : "";
    if (!strcmp(engine, "DXVK")) {
        uint32_t v = ai->engineVersion, major = (v >> 22) & 0x7f, minor = (v >> 12) & 0x3ff;
        if (major > 2 || (major == 2 && minor >= 4))
            copy_str(token, n, (ai->applicationVersion & 1) ? "dxvk-d3d9" : "dxvk-d3d11");
        else
            copy_str(token, n, "dxvk");
    } else if (!strcmp(engine, "vkd3d")) {
        copy_str(token, n, "vkd3d");
    } else if (!strcmp(engine, "Damavand")) {
        copy_str(token, n, "wined3d");
    } else if (!strcmp(engine, "mesa zink")) {
        copy_str(token, n, "opengl");
    } else {
        copy_str(token, n, "vulkan");
    }
}

/* Which of the given Windows modules the process has loaded. Wine maps PE images without their file
 * names in /proc/self/maps, so every readable mapping is checked for a PE header at its start and the
 * module named by its export directory; reads go through /proc/self/mem, so a mapping that cannot be
 * read just fails the read. Runs only when a swapchain needs it (see refine). */
enum { M_WINED3D = 1, M_DDRAW = 2, M_D3D8 = 4, M_D3D9 = 8, M_D3D10 = 16, M_D3D11 = 32 };
static const struct { const char *name; unsigned bit; } g_mods[] = {
    { "wined3d.dll", M_WINED3D }, { "ddraw.dll", M_DDRAW }, { "d3d8.dll", M_D3D8 },
    { "d3d9.dll", M_D3D9 }, { "d3d10.dll", M_D3D10 }, { "d3d10_1.dll", M_D3D10 },
    { "d3d10core.dll", M_D3D10 }, { "d3d11.dll", M_D3D11 },
};
static unsigned module_bit(const char *name) {
    for (size_t i = 0; i < sizeof(g_mods) / sizeof(g_mods[0]); i++)
        if (!strcasecmp(name, g_mods[i].name)) return g_mods[i].bit;
    return 0;
}
static int mem_read(int fd, uint64_t addr, void *buf, size_t n) {
    return pread64(fd, buf, n, (off64_t)addr) == (ssize_t)n;
}
/* The export name of a PE image mapped at base, or "" when there is none. */
static void pe_export_name(int fd, uint64_t base, uint64_t size, char *out, size_t n) {
    out[0] = 0;
    unsigned char dos[64];
    if (size < 0x400 || !mem_read(fd, base, dos, sizeof(dos)) || dos[0] != 'M' || dos[1] != 'Z') return;
    uint32_t lfanew;
    memcpy(&lfanew, dos + 0x3c, 4);
    if (lfanew < 64 || lfanew > 0x1000) return;
    unsigned char nt[4 + 20 + 2];
    if (!mem_read(fd, base + lfanew, nt, sizeof(nt)) || memcmp(nt, "PE\0\0", 4)) return;
    uint16_t magic;
    memcpy(&magic, nt + 24, 2);
    uint64_t dirs = base + lfanew + 24 + (magic == 0x20b ? 112 : magic == 0x10b ? 96 : 0);
    if (dirs == base + lfanew + 24) return;
    uint32_t exp[2];
    if (!mem_read(fd, dirs, exp, sizeof(exp)) || !exp[0] || exp[0] > 0x10000000) return;
    uint32_t name_rva;
    if (!mem_read(fd, base + exp[0] + 12, &name_rva, 4) || !name_rva || name_rva > 0x10000000) return;
    char name[40];
    if (!mem_read(fd, base + name_rva, name, sizeof(name) - 1)) return;
    name[sizeof(name) - 1] = 0;
    snprintf(out, n, "%s", name);
}
static unsigned loaded_modules(void) {
    unsigned found = 0;
    FILE *f = fopen("/proc/self/maps", "re");
    if (!f) return 0;
    FILE *mem = fopen("/proc/self/mem", "re");
    int fd = mem ? fileno(mem) : -1;
    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        unsigned long long start, end;
        char perms[8];
        int path_at = 0;
        if (sscanf(line, "%llx-%llx %7s %*s %*s %*s %n", &start, &end, perms, &path_at) != 3 || perms[0] != 'r')
            continue;
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        const char *path = path_at > 0 ? line + path_at : "";
        if (path[0] == '/') {
            /* a module mapped from its file by name (other Wine builds); files are not read */
            const char *base = strrchr(path, '/');
            found |= module_bit(base + 1);
            continue;
        }
        /* only anonymous memory can hold a PE image Wine copied in (not [stack], [vdso], ...) */
        if (path[0] && strncmp(path, "[anon:", 6)) continue;
        if (fd >= 0) {
            char name[40];
            pe_export_name(fd, start, end - start, name, sizeof(name));
            if (name[0]) found |= module_bit(name);
        }
    }
    if (mem) fclose(mem);
    fclose(f);
    return found;
}

/* "wined3d ddraw ..." for the log line: the modules refine() looked at. */
static void module_list(unsigned m, char *out, size_t n) {
    out[0] = 0;
    static const char *names[] = { "wined3d", "ddraw", "d3d8", "d3d9", "d3d10", "d3d11" };
    for (int i = 0; i < 6; i++)
        if (m & (1u << i)) snprintf(out + strlen(out), n - strlen(out), "%s%s", out[0] ? " " : "", names[i]);
    if (!out[0]) snprintf(out, n, "none");
}

/* The name for a swapchain: the instance's, made more exact from the loaded modules where needed.
 * *mods gets the modules seen, or ~0u when none were looked at. */
static void refine(const char *base, char *token, size_t n, unsigned *mods) {
    copy_str(token, n, base);
    *mods = ~0u;
    int wined3d = !strcmp(base, "wined3d"), gl = !strcmp(base, "opengl"), d9 = !strcmp(base, "dxvk-d3d9");
    if (!wined3d && !gl && !d9) return;
    unsigned m = loaded_modules();
    *mods = m;
    if (d9) {
        /* DXVK's D3D8 draws through its D3D9 part */
        if (m & M_D3D8) copy_str(token, n, "dxvk-d3d8");
        return;
    }
    /* OpenGL through Zink with wined3d.dll loaded is WineD3D's OpenGL renderer */
    if (gl && !(m & M_WINED3D)) return;
    unsigned front = m & (M_DDRAW | M_D3D8 | M_D3D9 | M_D3D10 | M_D3D11);
    if (front == M_DDRAW) copy_str(token, n, "wined3d-ddraw");
    else if (front == M_D3D8 || front == (M_D3D8 | M_D3D9)) copy_str(token, n, "wined3d-d3d8");
    else if (front == M_D3D9) copy_str(token, n, "wined3d-d3d9");
    else if (front && !(front & ~(M_D3D10 | M_D3D11))) copy_str(token, n, "wined3d-d3d11");
    else copy_str(token, n, "wined3d");
}

/* ---- telling the window ----------------------------------------------------------------------- */

static void *lib_handle(const char *a, const char *b) {
    void *h = dlopen(a, RTLD_NOW | RTLD_NOLOAD);
    if (!h && b) h = dlopen(b, RTLD_NOW | RTLD_NOLOAD);
    return h;
}

static int tag_xlib(void *dpy, unsigned long window, const char *token) {
    static void *h;
    static unsigned long (*intern)(void *, const char *, int);
    static int (*change)(void *, unsigned long, unsigned long, unsigned long, int, int, const unsigned char *, int);
    static int (*flush)(void *);
    if (!h) {
        h = lib_handle("libX11.so.6", "libX11.so");
        if (!h) return 0;
        intern = (unsigned long (*)(void *, const char *, int))dlsym(h, "XInternAtom");
        change = (int (*)(void *, unsigned long, unsigned long, unsigned long, int, int, const unsigned char *, int))dlsym(h, "XChangeProperty");
        flush = (int (*)(void *))dlsym(h, "XFlush");
    }
    if (!intern || !change || !flush || !dpy || !window) return 0;
    unsigned long atom = intern(dpy, "_BANNER_GFX_API", 0);
    if (!atom) return 0;
    change(dpy, window, atom, 31 /* XA_STRING */, 8, 0 /* PropModeReplace */,
           (const unsigned char *)token, (int)strlen(token));
    flush(dpy);
    return 1;
}

typedef struct { unsigned int sequence; } xcb_cookie;
struct xcb_atom_reply { uint8_t response_type, pad0; uint16_t sequence; uint32_t length; uint32_t atom; };

static int tag_xcb(void *conn, uint32_t window, const char *token) {
    static void *h;
    static xcb_cookie (*intern)(void *, uint8_t, uint16_t, const char *);
    static struct xcb_atom_reply *(*intern_reply)(void *, xcb_cookie, void **);
    static xcb_cookie (*change)(void *, uint8_t, uint32_t, uint32_t, uint32_t, uint8_t, uint32_t, const void *);
    static int (*flush)(void *);
    if (!h) {
        h = lib_handle("libxcb.so.1", "libxcb.so");
        if (!h) return 0;
        intern = (xcb_cookie (*)(void *, uint8_t, uint16_t, const char *))dlsym(h, "xcb_intern_atom");
        intern_reply = (struct xcb_atom_reply *(*)(void *, xcb_cookie, void **))dlsym(h, "xcb_intern_atom_reply");
        change = (xcb_cookie (*)(void *, uint8_t, uint32_t, uint32_t, uint32_t, uint8_t, uint32_t, const void *))dlsym(h, "xcb_change_property");
        flush = (int (*)(void *))dlsym(h, "xcb_flush");
    }
    if (!intern || !intern_reply || !change || !flush || !conn || !window) return 0;
    static const char name[] = "_BANNER_GFX_API";
    struct xcb_atom_reply *r = intern_reply(conn, intern(conn, 0, sizeof(name) - 1, name), NULL);
    if (!r) return 0;
    uint32_t atom = r->atom;
    free(r);
    if (!atom) return 0;
    change(conn, 0 /* replace */, window, atom, 31 /* STRING */, 8, (uint32_t)strlen(token), token);
    flush(conn);
    return 1;
}

/* banner_desktop_v1 (the app's compositor, version 2 has set_api), the same messages as its XML */
struct wl_message_ { const char *name; const char *signature; const void **types; };
struct wl_interface_ { const char *name; int version; int method_count; const struct wl_message_ *methods; int event_count; const struct wl_message_ *events; };
static const void *bd_types[8];
static const struct wl_message_ bd_requests[] = {
    { "destroy", "", bd_types + 0 },
    { "set_desktop", "o", bd_types + 1 },
    { "set_window", "ouii", bd_types + 2 },
    { "set_zorder", "a", bd_types + 0 },
    { "set_api", "2os", bd_types + 6 },
};
static const struct wl_interface_ bd_interface = { "banner_desktop_v1", 2, 5, bd_requests, 0, NULL };
#define BD_SET_API 4

struct wl_fns {
    void *(*create_queue)(void *);
    void *(*create_wrapper)(void *);
    void (*wrapper_destroy)(void *);
    void (*set_queue)(void *, void *);
    void *(*marshal_constructor)(void *, uint32_t, const void *, ...);
    void *(*marshal_constructor_versioned)(void *, uint32_t, const void *, uint32_t, ...);
    int (*add_listener)(void *, void (**)(void), void *);
    int (*roundtrip_queue)(void *, void *);
    void (*marshal)(void *, uint32_t, ...);
    int (*flush)(void *);
    void (*proxy_destroy)(void *);
    const void *registry_interface;
    const void *surface_interface;
};

struct reg_ctx { uint32_t name, version; };
static void reg_global(void *data, void *registry, uint32_t name, const char *interface, uint32_t version) {
    (void)registry;
    struct reg_ctx *c = data;
    if (!strcmp(interface, "banner_desktop_v1")) { c->name = name; c->version = version; }
}
static void reg_global_remove(void *data, void *registry, uint32_t name) { (void)data; (void)registry; (void)name; }
static void (*reg_listener[2])(void) = { (void (*)(void))reg_global, (void (*)(void))reg_global_remove };

struct wl_conn { struct wl_conn *next; void *display; void *desktop; };
static struct wl_conn *g_wl_conns;

static struct wl_fns *wl_fns(void) {
    static struct wl_fns f;
    static int tried, ok;
    if (tried) return ok ? &f : NULL;
    tried = 1;
    void *h = lib_handle("libwayland-client.so.0", "libwayland-client.so");
    if (!h) return NULL;
#define SYM(field, name) *(void **)&f.field = dlsym(h, name)
    SYM(create_queue, "wl_display_create_queue");
    SYM(create_wrapper, "wl_proxy_create_wrapper");
    SYM(wrapper_destroy, "wl_proxy_wrapper_destroy");
    SYM(set_queue, "wl_proxy_set_queue");
    SYM(marshal_constructor, "wl_proxy_marshal_constructor");
    SYM(marshal_constructor_versioned, "wl_proxy_marshal_constructor_versioned");
    SYM(add_listener, "wl_proxy_add_listener");
    SYM(roundtrip_queue, "wl_display_roundtrip_queue");
    SYM(marshal, "wl_proxy_marshal");
    SYM(flush, "wl_display_flush");
    SYM(proxy_destroy, "wl_proxy_destroy");
#undef SYM
    f.registry_interface = dlsym(h, "wl_registry_interface");
    f.surface_interface = dlsym(h, "wl_surface_interface");
    ok = f.create_queue && f.create_wrapper && f.wrapper_destroy && f.set_queue && f.marshal_constructor &&
         f.marshal_constructor_versioned && f.add_listener && f.roundtrip_queue && f.marshal && f.flush &&
         f.proxy_destroy && f.registry_interface && f.surface_interface;
    if (ok) bd_types[1] = bd_types[2] = bd_types[6] = f.surface_interface;
    return ok ? &f : NULL;
}

/* Our own banner_desktop_v1 on the program's connection, bound once on a private event queue. */
static void *wl_desktop(struct wl_fns *f, void *display) {
    for (struct wl_conn *c = g_wl_conns; c; c = c->next) if (c->display == display) return c->desktop;
    void *desktop = NULL;
    void *queue = f->create_queue(display);
    void *wrapper = queue ? f->create_wrapper(display) : NULL;
    if (wrapper) {
        f->set_queue(wrapper, queue);
        void *registry = f->marshal_constructor(wrapper, 1 /* wl_display.get_registry */, f->registry_interface, NULL);
        f->wrapper_destroy(wrapper);
        if (registry) {
            struct reg_ctx ctx = { 0, 0 };
            f->add_listener(registry, reg_listener, &ctx);
            f->roundtrip_queue(display, queue);
            if (ctx.name && ctx.version >= 2)
                desktop = f->marshal_constructor_versioned(registry, 0 /* wl_registry.bind */, &bd_interface, 2,
                                                           ctx.name, bd_interface.name, 2, NULL);
            f->proxy_destroy(registry);
        }
    }
    /* The queue stays: the bound object lives on it for the rest of the process. */
    struct wl_conn *c = calloc(1, sizeof(*c));
    if (c) { c->display = display; c->desktop = desktop; c->next = g_wl_conns; g_wl_conns = c; }
    return desktop;
}

static int tag_wayland(void *display, void *surface, const char *token) {
    struct wl_fns *f = wl_fns();
    if (!f || !display || !surface) return 0;
    void *desktop = wl_desktop(f, display);
    if (desktop) {
        f->marshal(desktop, BD_SET_API, surface, token);
        f->flush(display);
    }
    return desktop != NULL;
}

/* ---- hooks ------------------------------------------------------------------------------------ */

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL gfx_GetInstanceProcAddr(VkInstance instance, const char *name);
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL gfx_GetDeviceProcAddr(VkDevice device, const char *name);

static VKAPI_ATTR VkResult VKAPI_CALL gfx_CreateInstance(const VkInstanceCreateInfo *info,
                                                       const VkAllocationCallbacks *alloc, VkInstance *out) {
    struct layer_instance_create_info *link = (struct layer_instance_create_info *)info->pNext;
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && link->function == LAYER_LINK_INFO))
        link = (struct layer_instance_create_info *)link->pNext;
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr next = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)next(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(info, alloc, out);
    if (r != VK_SUCCESS) return r;

    struct inst *i = calloc(1, sizeof(*i));
    if (!i) return r;
    i->key = dispatch_key(*out);
    i->handle = *out;
    i->gipa = next;
    i->destroy = (PFN_vkDestroyInstance)next(*out, "vkDestroyInstance");
    i->xlib = (PFN_create_surface)next(*out, "vkCreateXlibSurfaceKHR");
    i->xcb = (PFN_create_surface)next(*out, "vkCreateXcbSurfaceKHR");
    i->wayland = (PFN_create_surface)next(*out, "vkCreateWaylandSurfaceKHR");
    i->destroy_surface = (PFN_vkDestroySurfaceKHR)next(*out, "vkDestroySurfaceKHR");
    const VkApplicationInfo *ai = info->pApplicationInfo;
    name_api(ai, i->token, sizeof(i->token));
    copy_str(i->engine, sizeof(i->engine), ai && ai->pEngineName ? ai->pEngineName : "");
    i->engine_version = ai ? ai->engineVersion : 0;
    pthread_mutex_lock(&g_lock);
    i->next = g_insts;
    g_insts = i;
    pthread_mutex_unlock(&g_lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL gfx_DestroyInstance(VkInstance instance, const VkAllocationCallbacks *alloc) {
    if (!instance) return;
    void *key = dispatch_key(instance);
    PFN_vkDestroyInstance destroy = NULL;
    pthread_mutex_lock(&g_lock);
    for (struct inst **p = &g_insts; *p; p = &(*p)->next) {
        if ((*p)->key == key) {
            struct inst *i = *p;
            destroy = i->destroy;
            *p = i->next;
            free(i);
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (destroy) destroy(instance, alloc);
}

static VkResult add_surface(VkInstance instance, int kind, const void *info, const VkAllocationCallbacks *alloc,
                            VkSurfaceKHR *out) {
    pthread_mutex_lock(&g_lock);
    struct inst *i = find_inst(dispatch_key(instance));
    PFN_create_surface create = !i ? NULL : kind == KIND_XLIB ? i->xlib : kind == KIND_XCB ? i->xcb : i->wayland;
    pthread_mutex_unlock(&g_lock);
    if (!create) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkResult r = create(instance, info, alloc, out);
    if (r != VK_SUCCESS) return r;
    struct surf *s = calloc(1, sizeof(*s));
    if (!s) return r;
    s->handle = *out;
    s->kind = kind;
    if (kind == KIND_XLIB) {
        const struct xlib_surface_info *x = info;
        s->conn = x->dpy;
        s->window = x->window;
    } else if (kind == KIND_XCB) {
        const struct xcb_surface_info *x = info;
        s->conn = x->connection;
        s->window = x->window;
    } else {
        const struct wayland_surface_info *w = info;
        s->conn = w->display;
        s->wl_surface = w->surface;
    }
    pthread_mutex_lock(&g_lock);
    s->next = g_surfs;
    g_surfs = s;
    pthread_mutex_unlock(&g_lock);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL gfx_CreateXlibSurfaceKHR(VkInstance instance, const void *info,
                                                             const VkAllocationCallbacks *alloc, VkSurfaceKHR *out) {
    return add_surface(instance, KIND_XLIB, info, alloc, out);
}
static VKAPI_ATTR VkResult VKAPI_CALL gfx_CreateXcbSurfaceKHR(VkInstance instance, const void *info,
                                                            const VkAllocationCallbacks *alloc, VkSurfaceKHR *out) {
    return add_surface(instance, KIND_XCB, info, alloc, out);
}
static VKAPI_ATTR VkResult VKAPI_CALL gfx_CreateWaylandSurfaceKHR(VkInstance instance, const void *info,
                                                                const VkAllocationCallbacks *alloc, VkSurfaceKHR *out) {
    return add_surface(instance, KIND_WAYLAND, info, alloc, out);
}

static VKAPI_ATTR void VKAPI_CALL gfx_DestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface,
                                                      const VkAllocationCallbacks *alloc) {
    PFN_vkDestroySurfaceKHR destroy = NULL;
    pthread_mutex_lock(&g_lock);
    struct inst *i = find_inst(dispatch_key(instance));
    if (i) destroy = i->destroy_surface;
    for (struct surf **p = &g_surfs; *p; p = &(*p)->next) {
        if ((*p)->handle == surface) {
            struct surf *s = *p;
            *p = s->next;
            free(s);
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (destroy) destroy(instance, surface, alloc);
}

static VKAPI_ATTR VkResult VKAPI_CALL gfx_CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                                                     const VkAllocationCallbacks *alloc, VkDevice *out) {
    struct layer_device_create_info *link = (struct layer_device_create_info *)info->pNext;
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && link->function == LAYER_LINK_INFO))
        link = (struct layer_device_create_info *)link->pNext;
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr next_gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    char token[24] = "", engine[48] = "";
    uint32_t engine_version = 0;
    VkInstance instance = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_lock);
    struct inst *i = find_inst(dispatch_key(physical));
    if (!i) i = g_insts;                /* newest instance */
    if (i) {
        instance = i->handle;
        copy_str(token, sizeof(token), i->token);
        copy_str(engine, sizeof(engine), i->engine);
        engine_version = i->engine_version;
    }
    pthread_mutex_unlock(&g_lock);

    PFN_vkCreateDevice create = (PFN_vkCreateDevice)next_gipa(instance, "vkCreateDevice");
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(physical, info, alloc, out);
    if (r != VK_SUCCESS) return r;

    struct dev *d = calloc(1, sizeof(*d));
    if (!d) return r;
    d->key = dispatch_key(*out);
    d->gdpa = next_gdpa;
    d->destroy = (PFN_vkDestroyDevice)next_gdpa(*out, "vkDestroyDevice");
    d->create_swapchain = (PFN_vkCreateSwapchainKHR)next_gdpa(*out, "vkCreateSwapchainKHR");
    copy_str(d->token, sizeof(d->token), token);
    copy_str(d->engine, sizeof(d->engine), engine);
    d->engine_version = engine_version;
    pthread_mutex_lock(&g_lock);
    d->next = g_devs;
    g_devs = d;
    pthread_mutex_unlock(&g_lock);
    return r;
}

static VKAPI_ATTR void VKAPI_CALL gfx_DestroyDevice(VkDevice device, const VkAllocationCallbacks *alloc) {
    if (!device) return;
    void *key = dispatch_key(device);
    PFN_vkDestroyDevice destroy = NULL;
    pthread_mutex_lock(&g_lock);
    for (struct dev **p = &g_devs; *p; p = &(*p)->next) {
        if ((*p)->key == key) {
            struct dev *d = *p;
            destroy = d->destroy;
            *p = d->next;
            free(d);
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (destroy) destroy(device, alloc);
}

static VKAPI_ATTR VkResult VKAPI_CALL gfx_CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *info,
                                                           const VkAllocationCallbacks *alloc, VkSwapchainKHR *out) {
    char base[24] = "", engine[48] = "";
    uint32_t engine_version = 0;
    PFN_vkCreateSwapchainKHR create = NULL;
    pthread_mutex_lock(&g_lock);
    struct dev *d = find_dev(dispatch_key(device));
    if (d) {
        create = d->create_swapchain;
        copy_str(base, sizeof(base), d->token);
        copy_str(engine, sizeof(engine), d->engine);
        engine_version = d->engine_version;
    }
    pthread_mutex_unlock(&g_lock);
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult r = create(device, info, alloc, out);
    if (r != VK_SUCCESS || !base[0] || !info) return r;

    /* What window this swapchain presents into, and whether it already carries this name. */
    int kind = 0;
    void *conn = NULL, *wl_surface = NULL;
    uint64_t window = 0;
    int same = 0;
    pthread_mutex_lock(&g_lock);
    struct surf *s = find_surf(info->surface);
    if (s) {
        kind = s->kind;
        conn = s->conn;
        window = s->window;
        wl_surface = s->wl_surface;
        same = !strcmp(s->tagged_base, base);
    }
    pthread_mutex_unlock(&g_lock);
    if (!kind || same) return r;

    char token[24], seen[64] = "";
    unsigned mods;
    refine(base, token, sizeof(token), &mods);
    if (mods != ~0u) {
        char list[48];
        module_list(mods, list, sizeof(list));
        snprintf(seen, sizeof(seen), ", modules: %s", list);
    }
    pthread_mutex_lock(&g_tag_lock);
    int ok = kind == KIND_XLIB ? tag_xlib(conn, (unsigned long)window, token)
           : kind == KIND_XCB ? tag_xcb(conn, (uint32_t)window, token)
           : tag_wayland(conn, wl_surface, token);
    pthread_mutex_unlock(&g_tag_lock);
    pthread_mutex_lock(&g_lock);
    s = find_surf(info->surface);
    if (s) {
        copy_str(s->tagged, sizeof(s->tagged), token);
        copy_str(s->tagged_base, sizeof(s->tagged_base), base);
    }
    pthread_mutex_unlock(&g_lock);
    if (kind == KIND_WAYLAND)
        fprintf(stderr, "BannerlatorGFX: %s (engine \"%s\" %u.%u%s) on a Wayland surface%s\n", token, engine,
                (engine_version >> 22) & 0x7f, (engine_version >> 12) & 0x3ff, seen, ok ? "" : ": not sent");
    else
        fprintf(stderr, "BannerlatorGFX: %s (engine \"%s\" %u.%u%s) on X11 window 0x%llx%s\n", token, engine,
                (engine_version >> 22) & 0x7f, (engine_version >> 12) & 0x3ff, seen, (unsigned long long)window,
                ok ? "" : ": not sent");
    return r;
}

/* ---- proc address ----------------------------------------------------------------------------- */

static PFN_vkVoidFunction device_hook(const char *name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)gfx_GetDeviceProcAddr;
    if (!strcmp(name, "vkDestroyDevice")) return (PFN_vkVoidFunction)gfx_DestroyDevice;
    if (!strcmp(name, "vkCreateSwapchainKHR")) return (PFN_vkVoidFunction)gfx_CreateSwapchainKHR;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL gfx_GetDeviceProcAddr(VkDevice device, const char *name) {
    if (!name) return NULL;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)gfx_GetDeviceProcAddr;
    PFN_vkGetDeviceProcAddr next = NULL;
    pthread_mutex_lock(&g_lock);
    struct dev *d = device ? find_dev(dispatch_key(device)) : NULL;
    if (d) next = d->gdpa;
    pthread_mutex_unlock(&g_lock);
    if (!next) return NULL;
    PFN_vkVoidFunction f = next(device, name);
    PFN_vkVoidFunction hook = device_hook(name);
    return f && hook ? hook : f;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL gfx_GetInstanceProcAddr(VkInstance instance, const char *name) {
    if (!name) return NULL;
    if (!strcmp(name, "vkGetInstanceProcAddr")) return (PFN_vkVoidFunction)gfx_GetInstanceProcAddr;
    if (!strcmp(name, "vkCreateInstance")) return (PFN_vkVoidFunction)gfx_CreateInstance;
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)gfx_CreateDevice;
    PFN_vkGetInstanceProcAddr next = NULL;
    pthread_mutex_lock(&g_lock);
    struct inst *i = instance ? find_inst(dispatch_key(instance)) : NULL;
    if (i) next = i->gipa;
    pthread_mutex_unlock(&g_lock);
    if (!next) return NULL;
    PFN_vkVoidFunction f = next(instance, name);
    if (!f) return NULL;
    if (!strcmp(name, "vkDestroyInstance")) return (PFN_vkVoidFunction)gfx_DestroyInstance;
    if (!strcmp(name, "vkCreateXlibSurfaceKHR")) return (PFN_vkVoidFunction)gfx_CreateXlibSurfaceKHR;
    if (!strcmp(name, "vkCreateXcbSurfaceKHR")) return (PFN_vkVoidFunction)gfx_CreateXcbSurfaceKHR;
    if (!strcmp(name, "vkCreateWaylandSurfaceKHR")) return (PFN_vkVoidFunction)gfx_CreateWaylandSurfaceKHR;
    if (!strcmp(name, "vkDestroySurfaceKHR")) return (PFN_vkVoidFunction)gfx_DestroySurfaceKHR;
    PFN_vkVoidFunction hook = device_hook(name);
    return hook ? hook : f;
}

EXPORT VKAPI_ATTR VkResult VKAPI_CALL banner_gfx_NegotiateLoaderLayerInterfaceVersion(struct negotiate_layer_interface *v) {
    if (!v || v->sType != 1) return VK_ERROR_INITIALIZATION_FAILED;
    if (v->loaderLayerInterfaceVersion > 2) v->loaderLayerInterfaceVersion = 2;
    if (v->loaderLayerInterfaceVersion < 2) return VK_ERROR_INITIALIZATION_FAILED;
    v->pfnGetInstanceProcAddr = gfx_GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = gfx_GetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
