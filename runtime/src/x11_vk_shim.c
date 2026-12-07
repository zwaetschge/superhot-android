/*
 * x11_vk_shim.c - Native Vulkan passthrough + lightweight X11/Xrandr/XI2/udev shim
 *                 for Unity 2020.3.24f1 Linux Player (-force-vulkan).
 *
 * Works identically on Android (ANativeWindow + VK_KHR_android_surface) and headless
 * Linux host (Xvfb + Mesa Lavapipe).
 */
#define _GNU_SOURCE
#include "sh_rt.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ============================================================================
 * Shared window & input state (fed by Android SurfaceView/Touch/Gamepad or host)
 * ============================================================================ */
static void *g_native_window = NULL;
static int   g_win_w = 1280;
static int   g_win_h = 720;
static unsigned long g_next_xid = 0x1000;
static unsigned long g_main_win = 0;
static unsigned long g_xev_serial = 1;

static uint32_t x11_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

typedef struct {
    int type; /* 2=KeyPress, 3=KeyRelease, 4=ButtonPress, 5=ButtonRelease, 6=MotionNotify, 7=EnterNotify, 9=FocusIn, 12=Expose, 19=MapNotify, 22=ConfigureNotify, 35=GenericEvent(XI_RawMotion) */
    int a, b, c, d;
    uint32_t time_ms;
} FakeXEvent;

typedef struct {
    uint8_t  raw_ev[96]; /* XIRawEvent */
    uint8_t  mask[4];
    double   vals[2];
    double   raw_vals[2];
    uint32_t cookie;
} FakeXIRawSlot;

#define XI_RAW_SLOTS 64
static FakeXIRawSlot g_xi_slots[XI_RAW_SLOTS];
static uint32_t      g_xi_cookie_seq = 1;
#define XI2_EXT_OPCODE 130

#define XEV_CAP 512
static FakeXEvent g_xev[XEV_CAP];
static int g_xev_head = 0, g_xev_tail = 0;
static pthread_mutex_t g_xev_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_mouse_x = 640, g_mouse_y = 360;
static float g_mouse_rem_x = 0.0f, g_mouse_rem_y = 0.0f;
static unsigned g_mouse_mask = 0;
static uint8_t g_keymap[32];

void sh_set_native_window(void *anative_window, int width, int height)
{
    g_native_window = anative_window;
    if (width > 0) g_win_w = width;
    if (height > 0) g_win_h = height;
    sh_log("[WSI] native window=%p size=%dx%d", anative_window, g_win_w, g_win_h);
}

static void push_xev(int type, int a, int b, int c, int d)
{
    pthread_mutex_lock(&g_xev_mu);
    int next = (g_xev_tail + 1) % XEV_CAP;
    if (next != g_xev_head) {
        g_xev[g_xev_tail].type = type;
        g_xev[g_xev_tail].a = a;
        g_xev[g_xev_tail].b = b;
        g_xev[g_xev_tail].c = c;
        g_xev[g_xev_tail].d = d;
        g_xev[g_xev_tail].time_ms = x11_now_ms();
        g_xev_tail = next;
    }
    pthread_mutex_unlock(&g_xev_mu);
}

void sh_push_key(int xkeysym, int scancode, int pressed)
{
    int kc = (scancode > 0 && scancode < 256) ? scancode : (xkeysym & 0xff);
    if (kc >= 0 && kc < 256) {
        if (pressed) g_keymap[kc >> 3] |= (uint8_t)(1u << (kc & 7));
        else         g_keymap[kc >> 3] &= (uint8_t)~(1u << (kc & 7));
    }
    push_xev(pressed ? 2 : 3, kc, xkeysym, 0, 0);
}

void sh_push_mouse_move(int x, int y, float rel_dx, float rel_dy)
{
    g_mouse_x = x;
    g_mouse_y = y;
    push_xev(6, x, y, (int)(rel_dx * 100.0f), (int)(rel_dy * 100.0f));
}

void sh_push_mouse_delta(float dx, float dy)
{
    /* Emit XI2 XI_RawMotion (GenericEvent=35) for native relative FPS mouse look */
    int idx = (int)(dx * 1000.0f);
    int idy = (int)(dy * 1000.0f);
    if (idx != 0 || idy != 0) {
        push_xev(35, 0, 0, idx, idy);
    }
    /* Also update core X11 pointer coordinates for non-relative cursor screens */
    g_mouse_rem_x += dx;
    g_mouse_rem_y += dy;
    int ix = (int)g_mouse_rem_x;
    int iy = (int)g_mouse_rem_y;
    if (ix == 0 && iy == 0) return;
    g_mouse_rem_x -= (float)ix;
    g_mouse_rem_y -= (float)iy;
    int nx = g_mouse_x + ix;
    int ny = g_mouse_y + iy;
    if (nx < 0) nx = 0;
    if (nx >= g_win_w) nx = g_win_w - 1;
    if (ny < 0) ny = 0;
    if (ny >= g_win_h) ny = g_win_h - 1;
    g_mouse_x = nx;
    g_mouse_y = ny;
    push_xev(6, nx, ny, ix * 100, iy * 100);
}

void sh_push_mouse_button(int btn, int pressed)
{
    unsigned bit = (btn == 1) ? 0x100u : (btn == 3) ? 0x400u : (btn == 2) ? 0x200u : 0;
    if (pressed) g_mouse_mask |= bit; else g_mouse_mask &= ~bit;
    push_xev(pressed ? 4 : 5, btn, g_mouse_x, g_mouse_y, 0);
}

/* ============================================================================
 * Virtual Linux evdev Xbox 360 Gamepad + libudev hotplug shim
 * Exposes /dev/input/event99 ("Microsoft X-Box 360 pad", 045e:028e) to Unity
 * 2020.3's SDL2 joystick backend -> InControl.Xbox360LinuxProfile natively.
 * ============================================================================ */
#define SH_EVDEV_PATH    "/dev/input/event99"
#define SH_EVDEV_SYSPATH "/sys/devices/virtual/input/input99/event99"
#define SH_EVDEV_DEVNUM  ((uint64_t)((13u << 8) | 99u))

#define SH_EV_SYN 0x00
#define SH_EV_KEY 0x01
#define SH_EV_ABS 0x03

#define SH_ABS_X     0x00
#define SH_ABS_Y     0x01
#define SH_ABS_Z     0x02
#define SH_ABS_RX    0x03
#define SH_ABS_RY    0x04
#define SH_ABS_RZ    0x05
#define SH_ABS_HAT0X 0x10
#define SH_ABS_HAT0Y 0x11

/* Standard Linux xpad Xbox 360 button codes (indices 0..10) */
static const uint16_t g_pad_btn_codes[11] = {
    0x130, /* 0: BTN_SOUTH  (A)     */
    0x131, /* 1: BTN_EAST   (B)     */
    0x133, /* 2: BTN_NORTH  (X)     */
    0x134, /* 3: BTN_WEST   (Y)     */
    0x136, /* 4: BTN_TL     (LB)    */
    0x137, /* 5: BTN_TR     (RB)    */
    0x13a, /* 6: BTN_SELECT (Back)  */
    0x13b, /* 7: BTN_START  (Start) */
    0x13c, /* 8: BTN_MODE   (Guide) */
    0x13d, /* 9: BTN_THUMBL (LS)    */
    0x13e, /* 10: BTN_THUMBR (RS)   */
};

typedef struct {
    int64_t  tv_sec;
    int64_t  tv_usec;
    uint16_t type;
    uint16_t code;
    int32_t  value;
} ShInputEvent;
_Static_assert(sizeof(ShInputEvent) == 24, "ShInputEvent must be 24 bytes");

typedef struct {
    uint16_t bustype;
    uint16_t vendor;
    uint16_t product;
    uint16_t version;
} ShInputId;
_Static_assert(sizeof(ShInputId) == 8, "ShInputId must be 8 bytes");

typedef struct {
    int32_t value;
    int32_t minimum;
    int32_t maximum;
    int32_t fuzz;
    int32_t flat;
    int32_t resolution;
} ShInputAbsInfo;
_Static_assert(sizeof(ShInputAbsInfo) == 24, "ShInputAbsInfo must be 24 bytes");

#define SH_EVDEV_MAX_FDS 8
typedef struct {
    int rfd;
    int wfd;
} ShEvdevPipe;

static pthread_mutex_t g_pad_mu = PTHREAD_MUTEX_INITIALIZER;
static int             g_pad_connected = 0;
static uint32_t        g_pad_buttons = 0; /* bits 0..10 buttons, 11..14 dpad U/D/L/R */
static int32_t         g_pad_axes[8] = { 0, 0, 0, 0, 0, 0, 0, 0 }; /* LX,LY,LT,RX,RY,RT,HX,HY */
static ShEvdevPipe     g_evdev_fds[SH_EVDEV_MAX_FDS] = {
    {-1,-1}, {-1,-1}, {-1,-1}, {-1,-1}, {-1,-1}, {-1,-1}, {-1,-1}, {-1,-1}
};

/* udev netlink monitor pipe for hotplug add/remove notifications */
static int g_udev_pipe[2] = { -1, -1 };
static int g_udev_events[16]; /* +1 = add, -1 = remove */
static int g_udev_ev_head = 0, g_udev_ev_tail = 0;

static void udev_pipe_ensure_locked(void)
{
    if (g_udev_pipe[0] >= 0) return;
    if (pipe(g_udev_pipe) == 0) {
        fcntl(g_udev_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(g_udev_pipe[1], F_SETFL, O_NONBLOCK);
        fcntl(g_udev_pipe[0], F_SETFD, FD_CLOEXEC);
        fcntl(g_udev_pipe[1], F_SETFD, FD_CLOEXEC);
    }
}

static void udev_notify_locked(int action)
{
    if (g_udev_pipe[1] < 0) return;
    int next = (g_udev_ev_tail + 1) % 16;
    if (next != g_udev_ev_head) {
        g_udev_events[g_udev_ev_tail] = action;
        g_udev_ev_tail = next;
        char b = (action > 0) ? '+' : '-';
        ssize_t wr = write(g_udev_pipe[1], &b, 1);
        (void)wr;
    }
}

static void evdev_emit_batch_locked(const ShInputEvent *evs, int count)
{
    if (count <= 0) return;
    size_t bytes = (size_t)count * sizeof(ShInputEvent);
    for (int i = 0; i < SH_EVDEV_MAX_FDS; i++) {
        if (g_evdev_fds[i].wfd >= 0) {
            ssize_t wr = write(g_evdev_fds[i].wfd, evs, bytes);
            (void)wr;
        }
    }
}

static int32_t clamp_stick(float v)
{
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    int32_t s = (int32_t)(v * 32767.0f);
    if (s > 32767) s = 32767;
    if (s < -32768) s = -32768;
    return s;
}

static int32_t clamp_trigger(float v)
{
    if (v < 0.0f) v = 0.0f;
    if (v > 1.0f) v = 1.0f;
    int32_t t = (int32_t)(v * 255.0f + 0.5f);
    if (t > 255) t = 255;
    if (t < 0) t = 0;
    return t;
}

void sh_set_pad_connected(int connected)
{
    int want = connected ? 1 : 0;
    pthread_mutex_lock(&g_pad_mu);
    if (g_pad_connected != want) {
        g_pad_connected = want;
        if (!want) {
            g_pad_buttons = 0;
            memset(g_pad_axes, 0, sizeof(g_pad_axes));
        }
        sh_log("[PAD] virtual Xbox 360 evdev gamepad %s (%s)",
               want ? "CONNECTED" : "DISCONNECTED", SH_EVDEV_PATH);
        udev_notify_locked(want ? 1 : -1);
    }
    pthread_mutex_unlock(&g_pad_mu);
}

void sh_set_pad_state(uint32_t buttons, float lx, float ly, float rx, float ry, float lt, float rt)
{
    pthread_mutex_lock(&g_pad_mu);
    if (!g_pad_connected) {
        g_pad_connected = 1;
        sh_log("[PAD] virtual Xbox 360 evdev gamepad auto-connected on input (%s)", SH_EVDEV_PATH);
        udev_notify_locked(1);
    }

    int32_t new_axes[8];
    new_axes[0] = clamp_stick(lx);
    new_axes[1] = clamp_stick(ly);
    new_axes[2] = clamp_trigger(lt);
    new_axes[3] = clamp_stick(rx);
    new_axes[4] = clamp_stick(ry);
    new_axes[5] = clamp_trigger(rt);
    new_axes[6] = ((buttons & (1u << 14)) ? 1 : 0) - ((buttons & (1u << 13)) ? 1 : 0);
    new_axes[7] = ((buttons & (1u << 12)) ? 1 : 0) - ((buttons & (1u << 11)) ? 1 : 0);

    static const uint16_t abs_codes[8] = {
        SH_ABS_X, SH_ABS_Y, SH_ABS_Z, SH_ABS_RX, SH_ABS_RY, SH_ABS_RZ, SH_ABS_HAT0X, SH_ABS_HAT0Y
    };

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t sec = (int64_t)ts.tv_sec;
    int64_t usec = (int64_t)(ts.tv_nsec / 1000);

    ShInputEvent batch[24];
    int n = 0;

    uint32_t diff_btn = (g_pad_buttons ^ buttons) & 0x7FFu;
    for (int i = 0; i < 11; i++) {
        if (diff_btn & (1u << i)) {
            batch[n].tv_sec = sec;
            batch[n].tv_usec = usec;
            batch[n].type = SH_EV_KEY;
            batch[n].code = g_pad_btn_codes[i];
            batch[n].value = (buttons & (1u << i)) ? 1 : 0;
            n++;
        }
    }
    for (int i = 0; i < 8; i++) {
        if (new_axes[i] != g_pad_axes[i]) {
            batch[n].tv_sec = sec;
            batch[n].tv_usec = usec;
            batch[n].type = SH_EV_ABS;
            batch[n].code = abs_codes[i];
            batch[n].value = new_axes[i];
            n++;
        }
    }

    g_pad_buttons = buttons;
    memcpy(g_pad_axes, new_axes, sizeof(g_pad_axes));

    if (n > 0) {
        batch[n].tv_sec = sec;
        batch[n].tv_usec = usec;
        batch[n].type = SH_EV_SYN;
        batch[n].code = 0;
        batch[n].value = 0;
        n++;
        evdev_emit_batch_locked(batch, n);
    }
    pthread_mutex_unlock(&g_pad_mu);
}

int sh_evdev_is_path(const char *path)
{
    if (!path) return 0;
    return strcmp(path, SH_EVDEV_PATH) == 0;
}

int sh_evdev_is_fd(int fd)
{
    if (fd < 0) return 0;
    int found = 0;
    pthread_mutex_lock(&g_pad_mu);
    for (int i = 0; i < SH_EVDEV_MAX_FDS; i++) {
        if (g_evdev_fds[i].rfd == fd) { found = 1; break; }
    }
    pthread_mutex_unlock(&g_pad_mu);
    return found;
}

void sh_evdev_fill_stat(void *x64_stat_dst)
{
    uint8_t *x = (uint8_t *)x64_stat_dst;
    memset(x, 0, 144);
    *(uint64_t *)(x + 0)  = 6;                  /* st_dev */
    *(uint64_t *)(x + 8)  = 99099;              /* st_ino */
    *(uint64_t *)(x + 16) = 1;                  /* st_nlink */
    *(uint32_t *)(x + 24) = S_IFCHR | 0666;     /* st_mode */
    *(uint64_t *)(x + 40) = SH_EVDEV_DEVNUM;    /* st_rdev = makedev(13, 99) */
    *(int64_t  *)(x + 56) = 4096;               /* st_blksize */
}

int sh_evdev_open(void)
{
    pthread_mutex_lock(&g_pad_mu);
    if (!g_pad_connected) {
        pthread_mutex_unlock(&g_pad_mu);
        errno = ENOENT;
        return -1;
    }
    int slot = -1;
    for (int i = 0; i < SH_EVDEV_MAX_FDS; i++) {
        if (g_evdev_fds[i].rfd < 0) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_pad_mu);
        errno = EMFILE;
        return -1;
    }
    int pfd[2];
    if (pipe(pfd) != 0) {
        pthread_mutex_unlock(&g_pad_mu);
        return -1;
    }
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    fcntl(pfd[1], F_SETFL, O_NONBLOCK);
    fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    g_evdev_fds[slot].rfd = pfd[0];
    g_evdev_fds[slot].wfd = pfd[1];
    pthread_mutex_unlock(&g_pad_mu);
    sh_log("[PAD] guest opened %s -> virtual evdev fd=%d", SH_EVDEV_PATH, pfd[0]);
    return pfd[0];
}

int sh_evdev_close(int fd)
{
    int rfd = -1, wfd = -1;
    pthread_mutex_lock(&g_pad_mu);
    for (int i = 0; i < SH_EVDEV_MAX_FDS; i++) {
        if (g_evdev_fds[i].rfd == fd) {
            rfd = g_evdev_fds[i].rfd;
            wfd = g_evdev_fds[i].wfd;
            g_evdev_fds[i].rfd = -1;
            g_evdev_fds[i].wfd = -1;
            break;
        }
    }
    pthread_mutex_unlock(&g_pad_mu);
    if (wfd >= 0) close(wfd);
    if (rfd >= 0) return close(rfd);
    return close(fd);
}

static void evdev_set_bit(uint8_t *buf, size_t len, unsigned bit)
{
    size_t byte = bit >> 3;
    if (byte < len) buf[byte] |= (uint8_t)(1u << (bit & 7u));
}

int sh_evdev_ioctl(int fd, unsigned long req, void *arg)
{
    (void)fd;
    unsigned type = (unsigned)((req >> 8) & 0xffu);
    unsigned nr   = (unsigned)(req & 0xffu);
    size_t   len  = (size_t)((req >> 16) & 0x3fffu);

    if (type != 'E') {
        errno = ENOTTY;
        return -1;
    }

    if (nr == 0x01) { /* EVIOCGVERSION */
        if (arg) *(int32_t *)arg = 0x010001;
        return 0;
    }
    if (nr == 0x02) { /* EVIOCGID */
        if (arg) {
            ShInputId id = { 0x0003 /* BUS_USB */, 0x045e, 0x028e, 0x0110 };
            memcpy(arg, &id, sizeof(id));
        }
        return 0;
    }
    if (nr == 0x06) { /* EVIOCGNAME */
        static const char name[] = "Microsoft X-Box 360 pad";
        size_t n = sizeof(name);
        if (len < n) n = len;
        if (arg && n > 0) { memcpy(arg, name, n); ((char *)arg)[n - 1] = '\0'; }
        return (int)n;
    }
    if (nr == 0x07) { /* EVIOCGPHYS */
        static const char phys[] = "usb-android-0/input0";
        size_t n = sizeof(phys);
        if (len < n) n = len;
        if (arg && n > 0) { memcpy(arg, phys, n); ((char *)arg)[n - 1] = '\0'; }
        return (int)n;
    }
    if (nr == 0x08) { /* EVIOCGUNIQ */
        static const char uniq[] = "00000001";
        size_t n = sizeof(uniq);
        if (len < n) n = len;
        if (arg && n > 0) { memcpy(arg, uniq, n); ((char *)arg)[n - 1] = '\0'; }
        return (int)n;
    }
    if (nr == 0x09) { /* EVIOCGPROP */
        if (arg && len > 0) memset(arg, 0, len);
        return (int)len;
    }
    if (nr == 0x18) { /* EVIOCGKEY */
        if (arg && len > 0) {
            memset(arg, 0, len);
            pthread_mutex_lock(&g_pad_mu);
            uint32_t btns = g_pad_buttons;
            pthread_mutex_unlock(&g_pad_mu);
            for (int i = 0; i < 11; i++) {
                if (btns & (1u << i)) evdev_set_bit((uint8_t *)arg, len, g_pad_btn_codes[i]);
            }
        }
        return (int)len;
    }
    if (nr >= 0x20 && nr < 0x40) { /* EVIOCGBIT(ev, len) */
        unsigned ev = nr - 0x20u;
        if (arg && len > 0) {
            uint8_t *b = (uint8_t *)arg;
            memset(b, 0, len);
            if (ev == 0) {
                evdev_set_bit(b, len, SH_EV_SYN);
                evdev_set_bit(b, len, SH_EV_KEY);
                evdev_set_bit(b, len, SH_EV_ABS);
            } else if (ev == SH_EV_KEY) {
                for (int i = 0; i < 11; i++) evdev_set_bit(b, len, g_pad_btn_codes[i]);
            } else if (ev == SH_EV_ABS) {
                evdev_set_bit(b, len, SH_ABS_X);
                evdev_set_bit(b, len, SH_ABS_Y);
                evdev_set_bit(b, len, SH_ABS_Z);
                evdev_set_bit(b, len, SH_ABS_RX);
                evdev_set_bit(b, len, SH_ABS_RY);
                evdev_set_bit(b, len, SH_ABS_RZ);
                evdev_set_bit(b, len, SH_ABS_HAT0X);
                evdev_set_bit(b, len, SH_ABS_HAT0Y);
            }
        }
        return (int)len;
    }
    if (nr >= 0x40 && nr < 0x80) { /* EVIOCGABS(abs) */
        unsigned abs = nr - 0x40u;
        if (arg) {
            ShInputAbsInfo info;
            memset(&info, 0, sizeof(info));
            pthread_mutex_lock(&g_pad_mu);
            switch (abs) {
                case SH_ABS_X:  info.value = g_pad_axes[0]; info.minimum = -32768; info.maximum = 32767; info.fuzz = 16; info.flat = 128; break;
                case SH_ABS_Y:  info.value = g_pad_axes[1]; info.minimum = -32768; info.maximum = 32767; info.fuzz = 16; info.flat = 128; break;
                case SH_ABS_Z:  info.value = g_pad_axes[2]; info.minimum = 0;      info.maximum = 255;   break;
                case SH_ABS_RX: info.value = g_pad_axes[3]; info.minimum = -32768; info.maximum = 32767; info.fuzz = 16; info.flat = 128; break;
                case SH_ABS_RY: info.value = g_pad_axes[4]; info.minimum = -32768; info.maximum = 32767; info.fuzz = 16; info.flat = 128; break;
                case SH_ABS_RZ: info.value = g_pad_axes[5]; info.minimum = 0;      info.maximum = 255;   break;
                case SH_ABS_HAT0X: info.value = g_pad_axes[6]; info.minimum = -1;  info.maximum = 1;     break;
                case SH_ABS_HAT0Y: info.value = g_pad_axes[7]; info.minimum = -1;  info.maximum = 1;     break;
                default: break;
            }
            pthread_mutex_unlock(&g_pad_mu);
            memcpy(arg, &info, sizeof(info));
        }
        return 0;
    }
    if (nr == 0x84) { /* EVIOCGEFFECTS */
        if (arg) *(int32_t *)arg = 0;
        return 0;
    }
    if (nr == 0x90 || nr == 0xa0) { /* EVIOCGRAB / EVIOCSCLOCKID */
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

/* ============================================================================
 * Native Vulkan passthrough + WSI shim
 * ============================================================================ */
static void *g_vk_dl = NULL;
typedef void *(*PFN_vkGetInstanceProcAddr_t)(void *, const char *);
typedef void *(*PFN_vkGetDeviceProcAddr_t)(void *, const char *);
static PFN_vkGetInstanceProcAddr_t g_vkGIPA = NULL;
static PFN_vkGetDeviceProcAddr_t   g_vkGDPA = NULL;

#ifdef __ANDROID__
extern void *sh_vk_load_driver(void);
extern const char *sh_vk_driver_summary(void);
#endif

static void vk_ensure_loaded(void)
{
    if (g_vk_dl) return;
#ifdef __ANDROID__
    g_vk_dl = sh_vk_load_driver();
    if (!g_vk_dl) g_vk_dl = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    sh_log("[VK] %s", sh_vk_driver_summary());
#else
    g_vk_dl = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g_vk_dl) g_vk_dl = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
#endif
    if (!g_vk_dl) {
        sh_log("[VK] dlopen libvulkan failed: %s", dlerror());
        return;
    }
    g_vkGIPA = (PFN_vkGetInstanceProcAddr_t)dlsym(g_vk_dl, "vkGetInstanceProcAddr");
    g_vkGDPA = (PFN_vkGetDeviceProcAddr_t)dlsym(g_vk_dl, "vkGetDeviceProcAddr");
    sh_log("[VK] loaded native Vulkan: dl=%p gipa=%p gdpa=%p", g_vk_dl, (void *)g_vkGIPA, (void *)g_vkGDPA);
}

/* Generic Vulkan forwarder (0..10 integer/pointer args -> return uint64) */
static int32_t shim_vk_generic(SeCpu *c)
{
    typedef uint64_t (*VkFn10)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                               uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    VkFn10 fn = (VkFn10)sh_thunk_ctx(c->rip);
    if (!fn) return sh_ret(c, 0);
    uint64_t r = fn(ARG0(c), ARG1(c), ARG2(c), ARG3(c), ARG4(c), ARG5(c),
                    SARG(c, 0), SARG(c, 1), SARG(c, 2), SARG(c, 3));
    return sh_ret(c, r);
}

/* Scalar-float Vulkan commands (explicit so AAPCS64 d0..d2 match SysV xmm0..xmm2) */
static int32_t shim_vkCmdSetLineWidth(SeCpu *c)
{
    typedef void (*Fn)(void *, float);
    Fn fn = (Fn)sh_thunk_ctx(c->rip);
    if (fn) fn((void *)(uintptr_t)ARG0(c), farg_f(c, 0));
    return sh_ret_void(c);
}

static int32_t shim_vkCmdSetDepthBias(SeCpu *c)
{
    typedef void (*Fn)(void *, float, float, float);
    Fn fn = (Fn)sh_thunk_ctx(c->rip);
    if (fn) fn((void *)(uintptr_t)ARG0(c), farg_f(c, 0), farg_f(c, 1), farg_f(c, 2));
    return sh_ret_void(c);
}

static int32_t shim_vkCmdSetDepthBounds(SeCpu *c)
{
    typedef void (*Fn)(void *, float, float);
    Fn fn = (Fn)sh_thunk_ctx(c->rip);
    if (fn) fn((void *)(uintptr_t)ARG0(c), farg_f(c, 0), farg_f(c, 1));
    return sh_ret_void(c);
}

/* VkExtensionProperties: char extensionName[256]; uint32_t specVersion; (260 bytes) */
typedef struct { char extensionName[256]; uint32_t specVersion; } VkExtProp;

static int32_t shim_vkEnumerateInstanceExtensionProperties(SeCpu *c)
{
    typedef int32_t (*Fn)(const char *, uint32_t *, VkExtProp *);
    Fn fn = (Fn)sh_thunk_ctx(c->rip);
    const char *layer = (const char *)(uintptr_t)ARG0(c);
    uint32_t *pCount = (uint32_t *)(uintptr_t)ARG1(c);
    VkExtProp *pProps = (VkExtProp *)(uintptr_t)ARG2(c);
    if (!fn || !pCount) return sh_ret(c, 0);
    int32_t r = fn(layer, pCount, pProps);
#ifdef __ANDROID__
    if (!layer && r >= 0 && pProps) {
        /* Rewrite VK_KHR_android_surface -> VK_KHR_xlib_surface so Unity Linux SDL2 sees it */
        for (uint32_t i = 0; i < *pCount; i++) {
            if (strcmp(pProps[i].extensionName, "VK_KHR_android_surface") == 0) {
                snprintf(pProps[i].extensionName, sizeof(pProps[i].extensionName), "VK_KHR_xlib_surface");
            }
        }
    }
#endif
    return sh_ret(c, (uint64_t)(int64_t)r);
}

typedef struct {
    uint32_t sType;
    const void *pNext;
    uint32_t flags;
    const void *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo_s;

static int32_t shim_vkCreateInstance(SeCpu *c)
{
    typedef int32_t (*Fn)(const VkInstanceCreateInfo_s *, const void *, void *);
    Fn fn = (Fn)sh_thunk_ctx(c->rip);
    const VkInstanceCreateInfo_s *ci = (const VkInstanceCreateInfo_s *)(uintptr_t)ARG0(c);
    const void *alloc = (const void *)(uintptr_t)ARG1(c);
    void *pInst = (void *)(uintptr_t)ARG2(c);
    if (!fn || !ci) return sh_ret(c, (uint64_t)-1);

    VkInstanceCreateInfo_s mod = *ci;
    const char *exts[64];
    uint32_t out = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount && out < 64; i++) {
        const char *e = ci->ppEnabledExtensionNames[i];
        if (!e) continue;
        if (strcmp(e, "VK_KHR_wayland_surface") == 0) continue; /* never needed */
#ifdef __ANDROID__
        if (strcmp(e, "VK_KHR_xlib_surface") == 0) {
            exts[out++] = "VK_KHR_android_surface";
            continue;
        }
#endif
        exts[out++] = e;
    }
    mod.enabledExtensionCount = out;
    mod.ppEnabledExtensionNames = exts;
    int32_t r = fn(&mod, alloc, pInst);
    sh_log("[VK] vkCreateInstance(exts=%u) -> %d (inst=%p)", out, r, pInst ? *(void **)pInst : NULL);
    return sh_ret(c, (uint64_t)(int64_t)r);
}

static int32_t shim_vkGetPhysicalDeviceProperties(SeCpu *c)
{
    typedef void (*Fn)(void *, void *);
    Fn fn = (Fn)sh_thunk_ctx(c->rip);
    void *pd = (void *)(uintptr_t)ARG0(c);
    uint32_t *props = (uint32_t *)(uintptr_t)ARG1(c);
    if (fn) fn(pd, props);
#ifndef __ANDROID__
    /* On headless Linux host (Lavapipe), Unity 2020.3 skips VK_PHYSICAL_DEVICE_TYPE_CPU (4).
     * Report it as INTEGRATED_GPU (1) so Lavapipe runs end-to-end! */
    if (props && props[4] == 4) props[4] = 1;
#endif
    return sh_ret_void(c);
}

static int32_t shim_vkGetPhysicalDeviceProperties2(SeCpu *c)
{
    typedef void (*Fn)(void *, void *);
    Fn fn = (Fn)sh_thunk_ctx(c->rip);
    void *pd = (void *)(uintptr_t)ARG0(c);
    uint8_t *props2 = (uint8_t *)(uintptr_t)ARG1(c);
    if (fn) fn(pd, props2);
#ifndef __ANDROID__
    /* VkPhysicalDeviceProperties2: sType(4) + pad(4) + pNext(8) + properties(VkPhysicalDeviceProperties) */
    if (props2) {
        uint32_t *props = (uint32_t *)(props2 + 16);
        if (props[4] == 4) props[4] = 1;
    }
#endif
    return sh_ret_void(c);
}

static int32_t shim_vkGetPhysicalDeviceXlibPresentationSupportKHR(SeCpu *c)
{
    (void)c;
    return sh_ret(c, 1); /* VK_TRUE */
}

#ifndef __ANDROID__
static void *g_host_x11_dl = NULL;
static void *g_host_dpy = NULL;
static unsigned long g_host_win = 0;

static void ensure_host_xlib_window(void)
{
    if (g_host_dpy) return;
    g_host_x11_dl = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
    if (!g_host_x11_dl) return;
    typedef void *(*OpenFn)(const char *);
    typedef unsigned long (*RootFn)(void *, int);
    typedef unsigned long (*CreateFn)(void *, unsigned long, int, int, unsigned, unsigned, unsigned, unsigned long, unsigned long);
    typedef int (*MapFn)(void *, unsigned long);
    typedef int (*FlushFn)(void *);
    OpenFn xopen = (OpenFn)dlsym(g_host_x11_dl, "XOpenDisplay");
    RootFn xroot = (RootFn)dlsym(g_host_x11_dl, "XRootWindow");
    CreateFn xcreate = (CreateFn)dlsym(g_host_x11_dl, "XCreateSimpleWindow");
    MapFn xmap = (MapFn)dlsym(g_host_x11_dl, "XMapWindow");
    FlushFn xflush = (FlushFn)dlsym(g_host_x11_dl, "XFlush");
    if (xopen && xroot && xcreate) {
        g_host_dpy = xopen(NULL);
        if (g_host_dpy) {
            unsigned long root = xroot(g_host_dpy, 0);
            g_host_win = xcreate(g_host_dpy, root, 0, 0, (unsigned)g_win_w, (unsigned)g_win_h, 0, 0, 0);
            if (xmap) xmap(g_host_dpy, g_host_win);
            if (xflush) xflush(g_host_dpy);
            sh_log("[WSI] created host Xvfb window dpy=%p win=0x%lx (%dx%d)", g_host_dpy, g_host_win, g_win_w, g_win_h);
        }
    }
}
#endif

static int32_t shim_vkCreateXlibSurfaceKHR(SeCpu *c)
{
    void *inst = (void *)(uintptr_t)ARG0(c);
    const uint8_t *xci_in = (const uint8_t *)(uintptr_t)ARG1(c);
    const void *alloc = (const void *)(uintptr_t)ARG2(c);
    void *pSurf = (void *)(uintptr_t)ARG3(c);
    if (xci_in) {
        unsigned long xwin = *(const unsigned long *)(xci_in + 32);
        if (xwin) {
            g_main_win = xwin;
            push_xev(9 /* FocusIn */, 0, 0, 0, 0);
            push_xev(7 /* EnterNotify */, g_mouse_x, g_mouse_y, 0, 0);
        }
    }
    vk_ensure_loaded();
#ifdef __ANDROID__
    typedef struct { uint32_t sType; const void *pNext; uint32_t flags; void *window; } VkAndroidSurfaceCreateInfoKHR_s;
    typedef int32_t (*Fn)(void *, const VkAndroidSurfaceCreateInfoKHR_s *, const void *, void *);
    Fn fn = g_vkGIPA ? (Fn)g_vkGIPA(inst, "vkCreateAndroidSurfaceKHR") : NULL;
    if (!fn || !g_native_window) {
        sh_log("[VK] vkCreateAndroidSurfaceKHR failed: fn=%p win=%p", (void *)fn, g_native_window);
        return sh_ret(c, (uint64_t)-1);
    }
    VkAndroidSurfaceCreateInfoKHR_s aci = { 1000008000u, NULL, 0, g_native_window };
    int32_t r = fn(inst, &aci, alloc, pSurf);
    sh_log("[VK] vkCreateXlibSurfaceKHR(xwin=0x%lx) -> vkCreateAndroidSurfaceKHR(win=%p) = %d",
           g_main_win, g_native_window, r);
    return sh_ret(c, (uint64_t)(int64_t)r);
#else
    typedef struct { uint32_t sType; const void *pNext; uint32_t flags; void *dpy; unsigned long window; } VkXlibSurfaceCreateInfoKHR_s;
    typedef int32_t (*Fn)(void *, const VkXlibSurfaceCreateInfoKHR_s *, const void *, void *);
    Fn fn = g_vkGIPA ? (Fn)g_vkGIPA(inst, "vkCreateXlibSurfaceKHR") : NULL;
    ensure_host_xlib_window();
    if (!fn || !g_host_dpy) return sh_ret(c, (uint64_t)-1);
    VkXlibSurfaceCreateInfoKHR_s xci = { 1000004000u, NULL, 0, g_host_dpy, g_host_win };
    int32_t r = fn(inst, &xci, alloc, pSurf);
    sh_log("[VK] vkCreateXlibSurfaceKHR(xwin=0x%lx, host Xvfb) = %d", g_main_win, r);
    return sh_ret(c, (uint64_t)(int64_t)r);
#endif
}

static uint64_t g_vk_presents = 0;
static uint64_t g_vk_pipes = 0;
static uint64_t g_vk_pipe_err = 0;
uint64_t sh_vk_present_count(void) { return g_vk_presents; }

static int32_t shim_vkCreateSwapchainKHR(SeCpu *c)
{
    typedef int32_t (*Fn)(void *, const void *, const void *, void *);
    Fn fn = (Fn)sh_thunk_ctx(c->rip);
    const uint32_t *ci = (const uint32_t *)(uintptr_t)ARG1(c);
    int32_t r = fn ? fn((void *)(uintptr_t)ARG0(c), ci, (const void *)(uintptr_t)ARG2(c), (void *)(uintptr_t)ARG3(c)) : -1;
    if (ci) {
        /* VkSwapchainCreateInfoKHR offsets (64-bit):
         * 0:sType, 8:pNext, 16:flags, 24:surface, 32:minImageCount, 36:imageFormat,
         * 40:imageColorSpace, 44:extent.w, 48:extent.h, 52:arrayLayers, 56:imageUsage,
         * 60:sharingMode, 64:qCount, 72:pQ, 80:preTransform, 84:compositeAlpha, 88:presentMode */
        sh_log("[VK] vkCreateSwapchainKHR fmt=%u cs=%u %ux%u usage=0x%x preT=0x%x alpha=0x%x pm=%u -> %d",
               ci[9], ci[10], ci[11], ci[12], ci[14], ci[20], ci[21], ci[22], r);
    }
    return sh_ret(c, (uint64_t)(int64_t)r);
}

static int32_t shim_vkCreateGraphicsPipelines(SeCpu *c)
{
    typedef int32_t (*Fn)(void *, uint64_t, uint32_t, const void *, const void *, void *);
    Fn fn = (Fn)sh_thunk_ctx(c->rip);
    uint32_t cnt = (uint32_t)ARG2(c);
    int32_t r = fn ? fn((void *)(uintptr_t)ARG0(c), ARG1(c), cnt, (const void *)(uintptr_t)ARG3(c),
                        (const void *)(uintptr_t)ARG4(c), (void *)(uintptr_t)ARG5(c)) : -1;
    g_vk_pipes += cnt;
    if (r != 0) {
        g_vk_pipe_err++;
        if (g_vk_pipe_err <= 10) sh_log("[VK] vkCreateGraphicsPipelines(cnt=%u) FAILED rc=%d", cnt, r);
    }
    return sh_ret(c, (uint64_t)(int64_t)r);
}

static int32_t shim_vkQueuePresentKHR(SeCpu *c)
{
    typedef int32_t (*Fn)(void *, const void *);
    Fn fn = (Fn)sh_thunk_ctx(c->rip);
    int32_t r = fn ? fn((void *)(uintptr_t)ARG0(c), (const void *)(uintptr_t)ARG1(c)) : 0;
    uint64_t n = ++g_vk_presents;
    if (n <= 5 || (n % 60) == 0) {
        uint64_t comp = 0, cached = 0;
        w64_jit_stats(&comp, &cached);
        sh_log("[VK] PRESENT #%llu (rc=%d, pipe=%llu/%llu jit=%llu+%llu)",
               (unsigned long long)n, r, (unsigned long long)g_vk_pipes,
               (unsigned long long)g_vk_pipe_err, (unsigned long long)comp, (unsigned long long)cached);
    }
    return sh_ret(c, (uint64_t)(int64_t)r);
}

static uint64_t wrap_vk_fn(const char *name, void *real_fn)
{
    if (!name) return 0;
    if (strcmp(name, "vkCreateXlibSurfaceKHR") == 0)
        return sh_register_thunk(name, shim_vkCreateXlibSurfaceKHR);
    if (strcmp(name, "vkGetPhysicalDeviceXlibPresentationSupportKHR") == 0)
        return sh_register_thunk(name, shim_vkGetPhysicalDeviceXlibPresentationSupportKHR);
    if (!real_fn) return 0;
    if (strcmp(name, "vkCreateInstance") == 0)
        return sh_register_thunk_with_ctx(name, shim_vkCreateInstance, real_fn);
    if (strcmp(name, "vkEnumerateInstanceExtensionProperties") == 0)
        return sh_register_thunk_with_ctx(name, shim_vkEnumerateInstanceExtensionProperties, real_fn);
    if (strcmp(name, "vkGetPhysicalDeviceProperties") == 0)
        return sh_register_thunk_with_ctx(name, shim_vkGetPhysicalDeviceProperties, real_fn);
    if (strcmp(name, "vkGetPhysicalDeviceProperties2") == 0 ||
        strcmp(name, "vkGetPhysicalDeviceProperties2KHR") == 0)
        return sh_register_thunk_with_ctx(name, shim_vkGetPhysicalDeviceProperties2, real_fn);
    if (strcmp(name, "vkCmdSetLineWidth") == 0)
        return sh_register_thunk_with_ctx(name, shim_vkCmdSetLineWidth, real_fn);
    if (strcmp(name, "vkCmdSetDepthBias") == 0)
        return sh_register_thunk_with_ctx(name, shim_vkCmdSetDepthBias, real_fn);
    if (strcmp(name, "vkCmdSetDepthBounds") == 0)
        return sh_register_thunk_with_ctx(name, shim_vkCmdSetDepthBounds, real_fn);
    if (strcmp(name, "vkCreateSwapchainKHR") == 0)
        return sh_register_thunk_with_ctx(name, shim_vkCreateSwapchainKHR, real_fn);
    if (strcmp(name, "vkCreateGraphicsPipelines") == 0)
        return sh_register_thunk_with_ctx(name, shim_vkCreateGraphicsPipelines, real_fn);
    if (strcmp(name, "vkQueuePresentKHR") == 0)
        return sh_register_thunk_with_ctx(name, shim_vkQueuePresentKHR, real_fn);
    return sh_register_thunk_with_ctx(name, shim_vk_generic, real_fn);
}

static int32_t shim_vkGetInstanceProcAddr(SeCpu *c)
{
    void *inst = (void *)(uintptr_t)ARG0(c);
    const char *name = (const char *)(uintptr_t)ARG1(c);
    vk_ensure_loaded();
    if (!name) return sh_ret(c, 0);
    if (strcmp(name, "vkGetInstanceProcAddr") == 0) return sh_ret(c, sh_vk_dlsym(name));
    if (strcmp(name, "vkGetDeviceProcAddr") == 0) return sh_ret(c, sh_vk_dlsym(name));
    if (strcmp(name, "vkCreateXlibSurfaceKHR") == 0 ||
        strcmp(name, "vkGetPhysicalDeviceXlibPresentationSupportKHR") == 0)
        return sh_ret(c, wrap_vk_fn(name, NULL));
    void *real_fn = g_vkGIPA ? g_vkGIPA(inst, name) : NULL;
    return sh_ret(c, wrap_vk_fn(name, real_fn));
}

static int32_t shim_vkGetDeviceProcAddr(SeCpu *c)
{
    void *dev = (void *)(uintptr_t)ARG0(c);
    const char *name = (const char *)(uintptr_t)ARG1(c);
    vk_ensure_loaded();
    if (!name || !g_vkGDPA) return sh_ret(c, 0);
    void *real_fn = g_vkGDPA(dev, name);
    return sh_ret(c, wrap_vk_fn(name, real_fn));
}

uint64_t sh_vk_dlsym(const char *name)
{
    vk_ensure_loaded();
    if (!name || !g_vk_dl) return 0;
    if (strcmp(name, "vkGetInstanceProcAddr") == 0)
        return sh_register_thunk(name, shim_vkGetInstanceProcAddr);
    if (strcmp(name, "vkGetDeviceProcAddr") == 0)
        return sh_register_thunk(name, shim_vkGetDeviceProcAddr);
    if (strcmp(name, "vkCreateXlibSurfaceKHR") == 0 ||
        strcmp(name, "vkGetPhysicalDeviceXlibPresentationSupportKHR") == 0)
        return wrap_vk_fn(name, NULL);
    void *sym = dlsym(g_vk_dl, name);
    return wrap_vk_fn(name, sym);
}

/* ============================================================================
 * Lightweight Fake X11 + Xrandr + XI2 + udev Shim (matches Unity 2020.3 SDL2)
 * ============================================================================ */
/* Xlib Display / Screen / Visual structs matching x86-64 X11/Xlib.h layouts */
typedef struct {
    void *ext_data;
    unsigned long visualid;
    int c_class;
    unsigned long red_mask, green_mask, blue_mask;
    int bits_per_rgb;
    int map_entries;
} FakeVisual;

typedef struct {
    void *ext_data;
    void *display;
    unsigned long root;
    int width, height;
    int mwidth, mheight;
    int ndepths;
    void *depths;
    int root_depth;
    FakeVisual *root_visual;
    void *default_gc;
    unsigned long cmap;
    unsigned long white_pixel, black_pixel;
    int max_maps, min_maps;
    int backing_store;
    int save_unders;
    long root_input_mask;
} FakeScreen;

typedef struct {
    uint8_t pad0[224];
    int32_t default_screen; /* offset 224 */
    int32_t nscreens;       /* offset 228 */
    FakeScreen *screens;    /* offset 232 */
    uint8_t pad1[16];
    int32_t min_keycode;    /* offset 256 */
    int32_t max_keycode;    /* offset 260 */
    uint8_t pad2[256];
} FakeDisplay;
_Static_assert(offsetof(FakeDisplay, default_screen) == 224, "Display.default_screen");
_Static_assert(offsetof(FakeDisplay, screens) == 232, "Display.screens");
_Static_assert(offsetof(FakeDisplay, min_keycode) == 256, "Display.min_keycode");
_Static_assert(offsetof(FakeScreen, root) == 16, "Screen.root");
_Static_assert(offsetof(FakeScreen, root_depth) == 56, "Screen.root_depth");
_Static_assert(offsetof(FakeScreen, root_visual) == 64, "Screen.root_visual");

static FakeVisual  g_visual;
static FakeScreen  g_screen;
static FakeDisplay g_display;
static int g_x11_inited = 0;

static void x11_init_structs(void)
{
    if (g_x11_inited) return;
    g_x11_inited = 1;
    memset(&g_visual, 0, sizeof(g_visual));
    g_visual.visualid = 0x21;
    g_visual.c_class = 4; /* TrueColor */
    g_visual.red_mask = 0xff0000;
    g_visual.green_mask = 0x00ff00;
    g_visual.blue_mask = 0x0000ff;
    g_visual.bits_per_rgb = 8;
    g_visual.map_entries = 256;

    memset(&g_screen, 0, sizeof(g_screen));
    g_screen.display = &g_display;
    g_screen.root = 0x100;
    g_screen.width = g_win_w;
    g_screen.height = g_win_h;
    g_screen.mwidth = g_win_w * 254 / 960;
    g_screen.mheight = g_win_h * 254 / 960;
    g_screen.root_depth = 24;
    g_screen.root_visual = &g_visual;
    g_screen.cmap = 0x20;
    g_screen.white_pixel = 0xffffff;
    g_screen.black_pixel = 0x000000;

    memset(&g_display, 0, sizeof(g_display));
    *(int32_t *)(g_display.pad0 + 16) = -1; /* fd = -1 (not stdin) */
    g_display.default_screen = 0;
    g_display.nscreens = 1;
    g_display.screens = &g_screen;
    g_display.min_keycode = 8;
    g_display.max_keycode = 255;
}

static int32_t shim_XOpenDisplay(SeCpu *c)
{
    x11_init_structs();
    g_screen.width = g_win_w;
    g_screen.height = g_win_h;
    sh_log("[X11] XOpenDisplay -> %p (%dx%d)", (void *)&g_display, g_win_w, g_win_h);
    return sh_ret(c, (uint64_t)(uintptr_t)&g_display);
}

static int32_t shim_XCreateWindow(SeCpu *c)
{
    unsigned long win = ++g_next_xid;
    if (!g_main_win) g_main_win = win;
    sh_log("[X11] XCreateWindow -> 0x%lx", win);
    return sh_ret(c, win);
}

static int32_t shim_XMapWindow(SeCpu *c)
{
    unsigned long win = (unsigned long)ARG1(c);
    if (win) g_main_win = win;
    sh_log("[X11] XMapWindow(0x%lx)", win);
    push_xev(19 /* MapNotify */, 0, 0, 0, 0);
    push_xev(22 /* ConfigureNotify */, g_win_w, g_win_h, 0, 0);
    push_xev(9  /* FocusIn */, 0, 0, 0, 0);
    push_xev(7  /* EnterNotify */, g_mouse_x, g_mouse_y, 0, 0);
    push_xev(12 /* Expose */, g_win_w, g_win_h, 0, 0);
    return sh_ret(c, 1);
}

static int32_t shim_XInternAtom(SeCpu *c)
{
    const char *name = (const char *)(uintptr_t)ARG1(c);
    uint32_t h = 5381;
    if (name) for (const unsigned char *p = (const unsigned char *)name; *p; p++) h = h * 33 + *p;
    return sh_ret(c, (h & 0xFFFFu) + 100u);
}

static int32_t shim_XGetVisualInfo(SeCpu *c)
{
    int *nitems = (int *)(uintptr_t)ARG3(c);
    /* XVisualInfo on x86-64: visual*(8), visualid(8), screen(4), depth(4), class(4), pad(4), r(8), g(8), b(8), cmap(4), bprgb(4) = 64 bytes */
    uint8_t *vi = calloc(1, 64);
    *(FakeVisual **)(vi + 0) = &g_visual;
    *(uint64_t *)(vi + 8) = 0x21;
    *(int32_t *)(vi + 16) = 0;
    *(int32_t *)(vi + 20) = 24;
    *(int32_t *)(vi + 24) = 4;
    *(uint64_t *)(vi + 32) = 0xff0000;
    *(uint64_t *)(vi + 40) = 0x00ff00;
    *(uint64_t *)(vi + 48) = 0x0000ff;
    *(int32_t *)(vi + 56) = 256;
    *(int32_t *)(vi + 60) = 8;
    if (nitems) *nitems = 1;
    return sh_ret(c, (uint64_t)(uintptr_t)vi);
}

static int32_t shim_XMatchVisualInfo(SeCpu *c)
{
    uint8_t *vi = (uint8_t *)(uintptr_t)ARG4(c);
    if (vi) {
        memset(vi, 0, 64);
        *(FakeVisual **)(vi + 0) = &g_visual;
        *(uint64_t *)(vi + 8) = 0x21;
        *(int32_t *)(vi + 16) = 0;
        *(int32_t *)(vi + 20) = 24;
        *(int32_t *)(vi + 24) = 4;
        *(uint64_t *)(vi + 32) = 0xff0000;
        *(uint64_t *)(vi + 40) = 0x00ff00;
        *(uint64_t *)(vi + 48) = 0x0000ff;
        *(int32_t *)(vi + 56) = 256;
        *(int32_t *)(vi + 60) = 8;
    }
    return sh_ret(c, 1);
}

static int32_t shim_XGetWindowAttributes(SeCpu *c)
{
    /* XWindowAttributes x86-64: x(0) y(4) w(8) h(12) border(16) depth(20) visual*(24) root(32) class(40)... map_state(80)=2(IsViewable) */
    uint8_t *a = (uint8_t *)(uintptr_t)ARG2(c);
    if (a) {
        memset(a, 0, 136);
        *(int32_t *)(a + 8)  = g_win_w;
        *(int32_t *)(a + 12) = g_win_h;
        *(int32_t *)(a + 20) = 24;
        *(FakeVisual **)(a + 24) = &g_visual;
        *(uint64_t *)(a + 32) = 0x100;
        *(int32_t *)(a + 40) = 1; /* InputOutput */
        *(int32_t *)(a + 92) = 2; /* IsViewable */
        *(FakeScreen **)(a + 128) = &g_screen;
    }
    return sh_ret(c, 1);
}

static int32_t shim_XQueryPointer(SeCpu *c)
{
    uint64_t *root_ret = (uint64_t *)(uintptr_t)ARG2(c);
    uint64_t *child_ret = (uint64_t *)(uintptr_t)ARG3(c);
    int *rx = (int *)(uintptr_t)ARG4(c);
    int *ry = (int *)(uintptr_t)ARG5(c);
    int *wx = (int *)(uintptr_t)SARG(c, 0);
    int *wy = (int *)(uintptr_t)SARG(c, 1);
    unsigned *mask = (unsigned *)(uintptr_t)SARG(c, 2);
    if (root_ret) *root_ret = 0x100;
    if (child_ret) *child_ret = g_main_win;
    if (rx) *rx = g_mouse_x;
    if (ry) *ry = g_mouse_y;
    if (wx) *wx = g_mouse_x;
    if (wy) *wy = g_mouse_y;
    if (mask) *mask = g_mouse_mask;
    return sh_ret(c, 1);
}

static int32_t shim_XQueryKeymap(SeCpu *c)
{
    uint8_t *out = (uint8_t *)(uintptr_t)ARG1(c);
    if (out) memcpy(out, g_keymap, 32);
    return sh_ret(c, 1);
}

static int32_t shim_XPending(SeCpu *c)
{
    pthread_mutex_lock(&g_xev_mu);
    int n = (g_xev_tail - g_xev_head + XEV_CAP) % XEV_CAP;
    pthread_mutex_unlock(&g_xev_mu);
    return sh_ret(c, (uint64_t)n);
}

static void fill_xevent(uint8_t *ev, const FakeXEvent *fe)
{
    memset(ev, 0, 192); /* sizeof(XEvent) == 192 on x86-64 */
    *(int32_t *)(ev + 0) = fe->type;
    *(uint64_t *)(ev + 8) = ++g_xev_serial;
    *(void **)(ev + 24) = &g_display;
    *(uint64_t *)(ev + 32) = g_main_win; /* window */
    *(uint64_t *)(ev + 40) = 0x100;  /* root */
    if (fe->type == 19) { /* MapNotify */
        *(uint64_t *)(ev + 32) = g_main_win; /* event */
        *(uint64_t *)(ev + 40) = g_main_win; /* window */
    } else if (fe->type == 22) { /* ConfigureNotify */
        *(uint64_t *)(ev + 32) = g_main_win; /* event */
        *(uint64_t *)(ev + 40) = g_main_win; /* window */
        *(int32_t *)(ev + 56) = fe->a; /* width */
        *(int32_t *)(ev + 60) = fe->b; /* height */
    } else if (fe->type == 9) { /* FocusIn */
        *(int32_t *)(ev + 40) = 0; /* NotifyNormal */
        *(int32_t *)(ev + 44) = 3; /* NotifyNonlinear */
    } else if (fe->type == 7) { /* EnterNotify (XCrossingEvent) */
        *(uint64_t *)(ev + 56) = fe->time_ms;
        *(int32_t *)(ev + 64) = fe->a;
        *(int32_t *)(ev + 68) = fe->b;
        *(int32_t *)(ev + 72) = fe->a;
        *(int32_t *)(ev + 76) = fe->b;
        *(int32_t *)(ev + 80) = 0; /* NotifyNormal */
        *(int32_t *)(ev + 84) = 3; /* NotifyNonlinear */
        *(int32_t *)(ev + 88) = 1; /* same_screen */
        *(int32_t *)(ev + 92) = 1; /* focus */
        *(uint32_t *)(ev + 96) = g_mouse_mask;
    } else if (fe->type == 12) { /* Expose */
        *(int32_t *)(ev + 48) = fe->a; /* width */
        *(int32_t *)(ev + 52) = fe->b; /* height */
    } else if (fe->type == 2 || fe->type == 3) { /* KeyPress / KeyRelease */
        *(uint64_t *)(ev + 56) = fe->time_ms; /* time */
        *(int32_t *)(ev + 64) = g_mouse_x;
        *(int32_t *)(ev + 68) = g_mouse_y;
        *(int32_t *)(ev + 72) = g_mouse_x;
        *(int32_t *)(ev + 76) = g_mouse_y;
        *(uint32_t *)(ev + 84) = (uint32_t)fe->a; /* keycode */
        *(int32_t *)(ev + 88) = 1; /* same_screen */
    } else if (fe->type == 4 || fe->type == 5) { /* ButtonPress / ButtonRelease */
        *(uint64_t *)(ev + 56) = fe->time_ms; /* time */
        *(int32_t *)(ev + 64) = fe->b; /* x */
        *(int32_t *)(ev + 68) = fe->c; /* y */
        *(int32_t *)(ev + 72) = fe->b; /* x_root */
        *(int32_t *)(ev + 76) = fe->c; /* y_root */
        *(uint32_t *)(ev + 80) = g_mouse_mask;
        *(uint32_t *)(ev + 84) = (uint32_t)fe->a; /* button */
        *(int32_t *)(ev + 88) = 1;
    } else if (fe->type == 6) { /* MotionNotify */
        *(uint64_t *)(ev + 56) = fe->time_ms; /* time */
        *(int32_t *)(ev + 64) = fe->a;
        *(int32_t *)(ev + 68) = fe->b;
        *(int32_t *)(ev + 72) = fe->a;
        *(int32_t *)(ev + 76) = fe->b;
        *(uint32_t *)(ev + 80) = g_mouse_mask;
        *(int32_t *)(ev + 88) = 1;
    } else if (fe->type == 35) { /* GenericEvent (XI_RawMotion) */
        uint32_t cookie = ++g_xi_cookie_seq;
        if (cookie == 0) cookie = ++g_xi_cookie_seq;
        FakeXIRawSlot *sl = &g_xi_slots[cookie % XI_RAW_SLOTS];
        memset(sl, 0, sizeof(*sl));
        sl->cookie = cookie;
        sl->mask[0] = 0x03; /* valuator bits 0 (X) and 1 (Y) */
        double dx = (double)fe->c / 1000.0;
        double dy = (double)fe->d / 1000.0;
        sl->vals[0] = dx; sl->vals[1] = dy;
        sl->raw_vals[0] = dx; sl->raw_vals[1] = dy;
        uint8_t *re = sl->raw_ev;
        *(int32_t *)(re + 0)  = 35;               /* GenericEvent */
        *(uint64_t *)(re + 8) = g_xev_serial;     /* serial */
        *(void **)(re + 24)   = &g_display;       /* display */
        *(int32_t *)(re + 32) = XI2_EXT_OPCODE;   /* extension */
        *(int32_t *)(re + 36) = 17;               /* XI_RawMotion */
        *(uint64_t *)(re + 40) = fe->time_ms;     /* time */
        *(int32_t *)(re + 48) = 2;                /* deviceid (master pointer) */
        *(int32_t *)(re + 52) = 2;                /* sourceid */
        *(int32_t *)(re + 64) = 1;                /* valuators.mask_len */
        *(uint8_t **)(re + 72) = sl->mask;        /* valuators.mask */
        *(double **)(re + 80)  = sl->vals;        /* valuators.values */
        *(double **)(re + 88)  = sl->raw_vals;    /* raw_values */

        *(int32_t *)(ev + 32) = XI2_EXT_OPCODE;   /* xcookie.extension */
        *(int32_t *)(ev + 36) = 17;               /* xcookie.evtype = XI_RawMotion */
        *(uint32_t *)(ev + 40) = cookie;          /* xcookie.cookie */
        *(void **)(ev + 48)   = NULL;             /* xcookie.data (filled by XGetEventData) */
    }
}

static int32_t shim_XNextEvent(SeCpu *c)
{
    uint8_t *ev = (uint8_t *)(uintptr_t)ARG1(c);
    pthread_mutex_lock(&g_xev_mu);
    if (g_xev_head != g_xev_tail) {
        FakeXEvent fe = g_xev[g_xev_head];
        g_xev_head = (g_xev_head + 1) % XEV_CAP;
        pthread_mutex_unlock(&g_xev_mu);
        if (ev) fill_xevent(ev, &fe);
        return sh_ret(c, 0);
    }
    pthread_mutex_unlock(&g_xev_mu);
    if (ev) memset(ev, 0, 192);
    return sh_ret(c, 0);
}

static int32_t shim_XCheckMaskEvent(SeCpu *c)
{
    (void)c;
    return sh_ret(c, 0);
}

static int32_t shim_XFree(SeCpu *c)
{
    void *p = (void *)(uintptr_t)ARG0(c);
    if (p && p != &g_display && p != &g_screen && p != &g_visual) free(p);
    return sh_ret(c, 1);
}

static int32_t shim_XAllocStruct(SeCpu *c)
{
    void *p = calloc(1, 256);
    return sh_ret(c, (uint64_t)(uintptr_t)p);
}

static int32_t shim_XDisplayWidth(SeCpu *c)  { return sh_ret(c, (uint64_t)g_win_w); }
static int32_t shim_XDisplayHeight(SeCpu *c) { return sh_ret(c, (uint64_t)g_win_h); }
static int32_t shim_XDisplayName(SeCpu *c)   { static const char d[] = ":0"; return sh_ret(c, (uint64_t)(uintptr_t)d); }
static int32_t shim_XListPixmapFormats(SeCpu *c)
{
    int *count_ret = (int *)(uintptr_t)ARG1(c);
    typedef struct { int depth, bpp, scanline_pad; } FakeXPixmapFmt;
    FakeXPixmapFmt *arr = calloc(2, sizeof(FakeXPixmapFmt));
    arr[0].depth = 24; arr[0].bpp = 32; arr[0].scanline_pad = 32;
    arr[1].depth = 32; arr[1].bpp = 32; arr[1].scanline_pad = 32;
    if (count_ret) *count_ret = 2;
    return sh_ret(c, (uint64_t)(uintptr_t)arr);
}

static int32_t shim_XStringListToTextProperty(SeCpu *c)
{
    void *tp = (void *)(uintptr_t)ARG2(c);
    if (tp) memset(tp, 0, 32);
    return sh_ret(c, 1);
}
static int32_t shim_Xutf8TextListToTextProperty(SeCpu *c)
{
    void *tp = (void *)(uintptr_t)ARG4(c);
    if (tp) memset(tp, 0, 32);
    return sh_ret(c, 0); /* Success = 0 */
}
static int32_t shim_XWarpPointer(SeCpu *c)
{
    /* XWarpPointer(dpy, src_w, dst_w, sx, sy, sw, sh, dest_x, dest_y) */
    g_mouse_x = (int)SARG(c, 1);
    g_mouse_y = (int)SARG(c, 2);
    push_xev(6, g_mouse_x, g_mouse_y, 0, 0);
    return sh_ret(c, 1);
}

/* Standard evdev X11 keycode <-> keysym table */
static const struct { int kc; int ks; } g_key_map[] = {
    { 9,  0xff1b }, /* Escape */
    { 10, '1' }, { 11, '2' }, { 12, '3' }, { 13, '4' }, { 14, '5' },
    { 15, '6' }, { 16, '7' }, { 17, '8' }, { 18, '9' }, { 19, '0' },
    { 20, '-' }, { 21, '=' },
    { 22, 0xff08 }, /* BackSpace */
    { 23, 0xff09 }, /* Tab */
    { 24, 'q' }, { 25, 'w' }, { 26, 'e' }, { 27, 'r' }, { 28, 't' },
    { 29, 'y' }, { 30, 'u' }, { 31, 'i' }, { 32, 'o' }, { 33, 'p' },
    { 34, '[' }, { 35, ']' },
    { 36, 0xff0d }, /* Return */
    { 37, 0xffe3 }, /* Control_L */
    { 38, 'a' }, { 39, 's' }, { 40, 'd' }, { 41, 'f' }, { 42, 'g' },
    { 43, 'h' }, { 44, 'j' }, { 45, 'k' }, { 46, 'l' }, { 47, ';' }, { 48, '\'' }, { 49, '`' },
    { 50, 0xffe1 }, /* Shift_L */
    { 51, '\\' },
    { 52, 'z' }, { 53, 'x' }, { 54, 'c' }, { 55, 'v' }, { 56, 'b' },
    { 57, 'n' }, { 58, 'm' }, { 59, ',' }, { 60, '.' }, { 61, '/' },
    { 62, 0xffe2 }, /* Shift_R */
    { 64, 0xffe9 }, /* Alt_L */
    { 65, ' ' },    /* space */
    { 67, 0xffbe }, { 68, 0xffbf }, { 69, 0xffc0 }, { 70, 0xffc1 }, /* F1-F4 */
    { 71, 0xffc2 }, { 72, 0xffc3 }, { 73, 0xffc4 }, { 74, 0xffc5 }, /* F5-F8 */
    { 75, 0xffc6 }, { 76, 0xffc7 }, { 95, 0xffc8 }, { 96, 0xffc9 }, /* F9-F12 */
    { 104, 0xff8d }, /* KP_Enter */
    { 105, 0xffe4 }, /* Control_R */
    { 108, 0xffea }, /* Alt_R */
    { 110, 0xff50 }, /* Home */
    { 111, 0xff52 }, /* Up */
    { 112, 0xff55 }, /* Page_Up */
    { 113, 0xff51 }, /* Left */
    { 114, 0xff53 }, /* Right */
    { 115, 0xff57 }, /* End */
    { 116, 0xff54 }, /* Down */
    { 117, 0xff56 }, /* Page_Down */
    { 119, 0xffff }, /* Delete */
    { 0, 0 }
};

static int x11_kc_to_ks(int kc)
{
    for (int i = 0; g_key_map[i].kc; i++)
        if (g_key_map[i].kc == kc) return g_key_map[i].ks;
    return 0;
}

static int x11_ks_to_char(int ks)
{
    if (ks >= 0x20 && ks < 0x7f) return ks;
    if (ks == 0xff0d || ks == 0xff8d) return '\r';
    if (ks == 0xff1b) return 0x1b;
    if (ks == 0xff09) return '\t';
    if (ks == 0xff08) return '\b';
    return 0;
}

static int32_t shim_XKeycodeToKeysym(SeCpu *c)
{
    return sh_ret(c, (uint64_t)x11_kc_to_ks((int)ARG1(c)));
}

static int32_t shim_XKeysymToKeycode(SeCpu *c)
{
    int ks = (int)ARG1(c);
    for (int i = 0; g_key_map[i].kc; i++)
        if (g_key_map[i].ks == ks) return sh_ret(c, (uint64_t)g_key_map[i].kc);
    return sh_ret(c, 0);
}

static int32_t shim_XLookupKeysym(SeCpu *c)
{
    const uint8_t *ev = (const uint8_t *)(uintptr_t)ARG0(c);
    int kc = ev ? (int)(*(const uint32_t *)(ev + 84)) : 0;
    return sh_ret(c, (uint64_t)x11_kc_to_ks(kc));
}

static int32_t shim_XLookupString(SeCpu *c)
{
    const uint8_t *ev = (const uint8_t *)(uintptr_t)ARG0(c);
    char *buf = (char *)(uintptr_t)ARG1(c);
    int bsz = (int)ARG2(c);
    uint64_t *ks_out = (uint64_t *)(uintptr_t)ARG3(c);
    int kc = ev ? (int)(*(const uint32_t *)(ev + 84)) : 0;
    int ks = x11_kc_to_ks(kc);
    int ch = x11_ks_to_char(ks);
    if (ks_out) *ks_out = (uint64_t)ks;
    if (buf && bsz > 0 && ch) { buf[0] = (char)ch; return sh_ret(c, 1); }
    return sh_ret(c, 0);
}

static int32_t shim_Xutf8LookupString(SeCpu *c)
{
    /* Xutf8LookupString(XIC ic, XKeyPressedEvent *ev, char *buf, int bsz, KeySym *ks_out, Status *status) */
    const uint8_t *ev = (const uint8_t *)(uintptr_t)ARG1(c);
    char *buf = (char *)(uintptr_t)ARG2(c);
    int bsz = (int)ARG3(c);
    uint64_t *ks_out = (uint64_t *)(uintptr_t)ARG4(c);
    int *status_out = (int *)(uintptr_t)ARG5(c);
    int kc = ev ? (int)(*(const uint32_t *)(ev + 84)) : 0;
    int ks = x11_kc_to_ks(kc);
    int ch = x11_ks_to_char(ks);
    if (ks_out) *ks_out = (uint64_t)ks;
    if (buf && bsz > 0 && ch) {
        buf[0] = (char)ch;
        if (status_out) *status_out = ks ? 4 /* XLookupBoth */ : 2 /* XLookupChars */;
        return sh_ret(c, 1);
    }
    if (status_out) *status_out = ks ? 3 /* XLookupKeySym */ : 1 /* XLookupNone */;
    return sh_ret(c, 0);
}

static int32_t shim_XGetModifierMapping(SeCpu *c)
{
    /* XModifierKeymap: { int max_keypermod; int pad; KeyCode *modifiermap; } */
    uint8_t *m = calloc(1, 16);
    return sh_ret(c, (uint64_t)(uintptr_t)m);
}

static int32_t shim_XFreeModifiermap(SeCpu *c)
{
    void *p = (void *)(uintptr_t)ARG0(c);
    if (p) free(p);
    return sh_ret(c, 0);
}

static int32_t shim_XRet0(SeCpu *c)          { return sh_ret(c, 0); }
static int32_t shim_XRet1(SeCpu *c)          { return sh_ret(c, 1); }

static int32_t shim_XDisplayKeycodes(SeCpu *c)
{
    int *mn = (int *)(uintptr_t)ARG1(c);
    int *mx = (int *)(uintptr_t)ARG2(c);
    if (mn) *mn = 8;
    if (mx) *mx = 255;
    return sh_ret(c, 1);
}

static int32_t shim_XGetInputFocus(SeCpu *c)
{
    uint64_t *focus = (uint64_t *)(uintptr_t)ARG1(c);
    int *revert = (int *)(uintptr_t)ARG2(c);
    if (focus) *focus = g_main_win;
    if (revert) *revert = 1;
    return sh_ret(c, 1);
}

static int32_t shim_XTranslateCoordinates(SeCpu *c)
{
    int *dx = (int *)(uintptr_t)ARG5(c);
    int *dy = (int *)(uintptr_t)SARG(c, 0);
    uint64_t *ch = (uint64_t *)(uintptr_t)SARG(c, 1);
    if (dx) *dx = (int)ARG3(c);
    if (dy) *dy = (int)ARG4(c);
    if (ch) *ch = 0;
    return sh_ret(c, 1);
}

static int32_t shim_XGetGeometry(SeCpu *c)
{
    uint64_t *root = (uint64_t *)(uintptr_t)ARG2(c);
    int *x = (int *)(uintptr_t)ARG3(c), *y = (int *)(uintptr_t)ARG4(c);
    unsigned *w = (unsigned *)(uintptr_t)ARG5(c), *h = (unsigned *)(uintptr_t)SARG(c, 0);
    unsigned *bw = (unsigned *)(uintptr_t)SARG(c, 1), *dep = (unsigned *)(uintptr_t)SARG(c, 2);
    if (root) *root = 0x100;
    if (x) *x = 0; if (y) *y = 0;
    if (w) *w = (unsigned)g_win_w; if (h) *h = (unsigned)g_win_h;
    if (bw) *bw = 0; if (dep) *dep = 24;
    return sh_ret(c, 1);
}

static int32_t shim_XGetWindowProperty(SeCpu *c)
{
    /* XGetWindowProperty(dpy, w, prop, off, len, del, req_type, &atype, &afmt, &nitems, &after, &prop_ret) */
    uint64_t *atype = (uint64_t *)(uintptr_t)SARG(c, 1);
    int *afmt = (int *)(uintptr_t)SARG(c, 2);
    unsigned long *nitems = (unsigned long *)(uintptr_t)SARG(c, 3);
    unsigned long *after = (unsigned long *)(uintptr_t)SARG(c, 4);
    unsigned char **prop = (unsigned char **)(uintptr_t)SARG(c, 5);
    if (atype) *atype = 0;
    if (afmt) *afmt = 0;
    if (nitems) *nitems = 0;
    if (after) *after = 0;
    if (prop) *prop = NULL;
    return sh_ret(c, 0); /* Success, empty */
}

static int32_t shim_XQueryExtension(SeCpu *c)
{
    const char *name = (const char *)(uintptr_t)ARG1(c);
    int *major = (int *)(uintptr_t)ARG2(c);
    int *ev = (int *)(uintptr_t)ARG3(c);
    int *err = (int *)(uintptr_t)ARG4(c);
    if (major) *major = 130;
    if (ev) *ev = 80;
    if (err) *err = 140;
    if (name && (strcmp(name, "RANDR") == 0 || strcmp(name, "XInputExtension") == 0 || strcmp(name, "Generic Event Extension") == 0))
        return sh_ret(c, 1);
    return sh_ret(c, 0);
}

static int32_t shim_XRRQueryVersion(SeCpu *c)
{
    int *maj = (int *)(uintptr_t)ARG1(c), *min = (int *)(uintptr_t)ARG2(c);
    if (maj) *maj = 1; if (min) *min = 3;
    return sh_ret(c, 0); /* Disable XRandR enumeration -> SDL2 uses clean DefaultScreen width/height! */
}

static int32_t shim_XIQueryVersion(SeCpu *c)
{
    int *maj = (int *)(uintptr_t)ARG1(c);
    int *min = (int *)(uintptr_t)ARG2(c);
    if (maj) *maj = 2;
    if (min) *min = 2;
    return sh_ret(c, 0); /* Success -> enables XI2 XI_RawMotion relative FPS look! */
}

static int32_t shim_XISelectEvents(SeCpu *c)
{
    (void)c;
    return sh_ret(c, 0); /* Success */
}

static int32_t shim_XIQueryDevice(SeCpu *c)
{
    int *ndevices = (int *)(uintptr_t)ARG2(c);
    /* XIDeviceInfo: 40 bytes on x86-64 */
    uint8_t *di = calloc(1, 40);
    static const char dev_name[] = "Virtual core pointer";
    *(int32_t *)(di + 0)  = 2; /* deviceid */
    *(const char **)(di + 8) = dev_name;
    *(int32_t *)(di + 16) = 1; /* XIMasterPointer */
    *(int32_t *)(di + 20) = 3; /* attachment */
    *(int32_t *)(di + 24) = 1; /* enabled */
    *(int32_t *)(di + 28) = 0; /* num_classes */
    *(void **)(di + 32)   = NULL;
    if (ndevices) *ndevices = 1;
    return sh_ret(c, (uint64_t)(uintptr_t)di);
}

static int32_t shim_XIFreeDeviceInfo(SeCpu *c)
{
    void *p = (void *)(uintptr_t)ARG0(c);
    if (p) free(p);
    return sh_ret(c, 0);
}

static int32_t shim_XGetEventData(SeCpu *c)
{
    uint8_t *xc = (uint8_t *)(uintptr_t)ARG1(c);
    if (!xc) return sh_ret(c, 0);
    int type = *(int32_t *)(xc + 0);
    int ext  = *(int32_t *)(xc + 32);
    uint32_t cookie = *(uint32_t *)(xc + 40);
    if (type == 35 && ext == XI2_EXT_OPCODE && cookie != 0) {
        FakeXIRawSlot *sl = &g_xi_slots[cookie % XI_RAW_SLOTS];
        if (sl->cookie == cookie) {
            *(void **)(xc + 48) = sl->raw_ev;
            return sh_ret(c, 1); /* True */
        }
    }
    return sh_ret(c, 0);
}

static int32_t shim_XFreeEventData(SeCpu *c)
{
    uint8_t *xc = (uint8_t *)(uintptr_t)ARG1(c);
    if (xc) *(void **)(xc + 48) = NULL;
    return sh_ret(c, 0);
}

uint64_t sh_x11_dlsym(const char *name)
{
    if (!name) return 0;
    if (strcmp(name, "XOpenDisplay") == 0) return sh_register_thunk(name, shim_XOpenDisplay);
    if (strcmp(name, "XCreateWindow") == 0 || strcmp(name, "XCreateSimpleWindow") == 0)
        return sh_register_thunk(name, shim_XCreateWindow);
    if (strcmp(name, "XInternAtom") == 0) return sh_register_thunk(name, shim_XInternAtom);
    if (strcmp(name, "XGetVisualInfo") == 0) return sh_register_thunk(name, shim_XGetVisualInfo);
    if (strcmp(name, "XMatchVisualInfo") == 0) return sh_register_thunk(name, shim_XMatchVisualInfo);
    if (strcmp(name, "XGetWindowAttributes") == 0) return sh_register_thunk(name, shim_XGetWindowAttributes);
    if (strcmp(name, "XQueryPointer") == 0) return sh_register_thunk(name, shim_XQueryPointer);
    if (strcmp(name, "XQueryKeymap") == 0) return sh_register_thunk(name, shim_XQueryKeymap);
    if (strcmp(name, "XPending") == 0 || strcmp(name, "XEventsQueued") == 0)
        return sh_register_thunk(name, shim_XPending);
    if (strcmp(name, "XNextEvent") == 0 || strcmp(name, "XPeekEvent") == 0)
        return sh_register_thunk(name, shim_XNextEvent);
    if (strcmp(name, "XCheckIfEvent") == 0 || strcmp(name, "XCheckMaskEvent") == 0 ||
        strcmp(name, "XCheckTypedEvent") == 0 || strcmp(name, "XCheckTypedWindowEvent") == 0)
        return sh_register_thunk(name, shim_XCheckMaskEvent);
    if (strcmp(name, "XFree") == 0) return sh_register_thunk(name, shim_XFree);
    if (strcmp(name, "XAllocSizeHints") == 0 || strcmp(name, "XAllocWMHints") == 0 ||
        strcmp(name, "XAllocClassHint") == 0)
        return sh_register_thunk(name, shim_XAllocStruct);
    if (strcmp(name, "XWarpPointer") == 0) return sh_register_thunk(name, shim_XWarpPointer);
    if (strcmp(name, "XKeycodeToKeysym") == 0 || strcmp(name, "XkbKeycodeToKeysym") == 0)
        return sh_register_thunk(name, shim_XKeycodeToKeysym);
    if (strcmp(name, "XKeysymToKeycode") == 0) return sh_register_thunk(name, shim_XKeysymToKeycode);
    if (strcmp(name, "XLookupKeysym") == 0) return sh_register_thunk(name, shim_XLookupKeysym);
    if (strcmp(name, "XLookupString") == 0) return sh_register_thunk(name, shim_XLookupString);
    if (strcmp(name, "Xutf8LookupString") == 0 || strcmp(name, "XmbLookupString") == 0)
        return sh_register_thunk(name, shim_Xutf8LookupString);
    if (strcmp(name, "XListPixmapFormats") == 0) return sh_register_thunk(name, shim_XListPixmapFormats);
    if (strcmp(name, "XDisplayWidth") == 0) return sh_register_thunk(name, shim_XDisplayWidth);
    if (strcmp(name, "XDisplayHeight") == 0) return sh_register_thunk(name, shim_XDisplayHeight);
    if (strcmp(name, "XDisplayName") == 0 || strcmp(name, "XDisplayString") == 0)
        return sh_register_thunk(name, shim_XDisplayName);
    if (strcmp(name, "XDisplayKeycodes") == 0) return sh_register_thunk(name, shim_XDisplayKeycodes);
    if (strcmp(name, "XGetModifierMapping") == 0) return sh_register_thunk(name, shim_XGetModifierMapping);
    if (strcmp(name, "XFreeModifiermap") == 0) return sh_register_thunk(name, shim_XFreeModifiermap);
    if (strcmp(name, "XGetInputFocus") == 0) return sh_register_thunk(name, shim_XGetInputFocus);
    if (strcmp(name, "XTranslateCoordinates") == 0) return sh_register_thunk(name, shim_XTranslateCoordinates);
    if (strcmp(name, "XGetGeometry") == 0) return sh_register_thunk(name, shim_XGetGeometry);
    if (strcmp(name, "XGetWindowProperty") == 0) return sh_register_thunk(name, shim_XGetWindowProperty);
    if (strcmp(name, "XQueryExtension") == 0) return sh_register_thunk(name, shim_XQueryExtension);
    if (strcmp(name, "XRRQueryVersion") == 0) return sh_register_thunk(name, shim_XRRQueryVersion);
    if (strcmp(name, "XIQueryVersion") == 0) return sh_register_thunk(name, shim_XIQueryVersion);
    if (strcmp(name, "XISelectEvents") == 0) return sh_register_thunk(name, shim_XISelectEvents);
    if (strcmp(name, "XIQueryDevice") == 0) return sh_register_thunk(name, shim_XIQueryDevice);
    if (strcmp(name, "XIFreeDeviceInfo") == 0) return sh_register_thunk(name, shim_XIFreeDeviceInfo);
    if (strcmp(name, "XGetEventData") == 0) return sh_register_thunk(name, shim_XGetEventData);
    if (strcmp(name, "XFreeEventData") == 0) return sh_register_thunk(name, shim_XFreeEventData);
    if (strcmp(name, "XStringListToTextProperty") == 0) return sh_register_thunk(name, shim_XStringListToTextProperty);
    if (strcmp(name, "Xutf8TextListToTextProperty") == 0 || strcmp(name, "XmbTextListToTextProperty") == 0)
        return sh_register_thunk(name, shim_Xutf8TextListToTextProperty);
    if (strcmp(name, "XMapWindow") == 0 || strcmp(name, "XMapRaised") == 0)
        return sh_register_thunk(name, shim_XMapWindow);
    if (strcmp(name, "XInitThreads") == 0 || strcmp(name, "XSetWMProtocols") == 0 ||
        strcmp(name, "XCreateColormap") == 0 || strcmp(name, "XSupportsLocale") == 0)
        return sh_register_thunk(name, shim_XRet1);
    return sh_register_thunk(name, shim_XRet0);
}

/* ============================================================================
 * Clean-room libudev shim for SDL2 Linux joystick enumeration & hotplug
 * ============================================================================ */
typedef struct {
    int match_input;
    int scanned;
} FakeUdevEnum;

typedef struct {
    const char *action; /* "add" or "remove" */
} FakeUdevDev;

static uint8_t g_fake_udev_ctx = 1;
static uint8_t g_fake_udev_mon = 1;
static uint8_t g_fake_udev_entry = 1;

static int32_t shim_udev_new(SeCpu *c)
{
    (void)c;
    return sh_ret(c, (uint64_t)(uintptr_t)&g_fake_udev_ctx);
}

static int32_t shim_udev_unref(SeCpu *c)
{
    (void)c;
    return sh_ret(c, 0);
}

static int32_t shim_udev_enumerate_new(SeCpu *c)
{
    FakeUdevEnum *e = (FakeUdevEnum *)calloc(1, sizeof(FakeUdevEnum));
    if (e) e->match_input = 1;
    return sh_ret(c, (uint64_t)(uintptr_t)e);
}

static int32_t shim_udev_enumerate_unref(SeCpu *c)
{
    FakeUdevEnum *e = (FakeUdevEnum *)(uintptr_t)ARG0(c);
    if (e) free(e);
    return sh_ret(c, 0);
}

static int32_t shim_udev_enumerate_add_match_subsystem(SeCpu *c)
{
    FakeUdevEnum *e = (FakeUdevEnum *)(uintptr_t)ARG0(c);
    const char *sub = (const char *)(uintptr_t)ARG1(c);
    if (e && sub && strcmp(sub, "input") != 0) e->match_input = 0;
    return sh_ret(c, 0);
}

static int32_t shim_udev_enumerate_add_match_property(SeCpu *c)
{
    FakeUdevEnum *e = (FakeUdevEnum *)(uintptr_t)ARG0(c);
    const char *prop = (const char *)(uintptr_t)ARG1(c);
    if (e && prop) {
        if (strcmp(prop, "ID_INPUT_JOYSTICK") != 0 && strcmp(prop, "ID_INPUT") != 0) {
            e->match_input = 0;
        }
    }
    return sh_ret(c, 0);
}

static int32_t shim_udev_enumerate_scan_devices(SeCpu *c)
{
    FakeUdevEnum *e = (FakeUdevEnum *)(uintptr_t)ARG0(c);
    if (e) e->scanned = 1;
    return sh_ret(c, 0);
}

static int32_t shim_udev_enumerate_get_list_entry(SeCpu *c)
{
    FakeUdevEnum *e = (FakeUdevEnum *)(uintptr_t)ARG0(c);
    int present = 0;
    pthread_mutex_lock(&g_pad_mu);
    present = g_pad_connected;
    /* Clear any queued initial "add" event if we are reporting it in the scan now */
    if (present && e && e->match_input) {
        while (g_udev_ev_head != g_udev_ev_tail && g_udev_events[g_udev_ev_head] > 0) {
            g_udev_ev_head = (g_udev_ev_head + 1) % 16;
            if (g_udev_pipe[0] >= 0) { char b; ssize_t rd = read(g_udev_pipe[0], &b, 1); (void)rd; }
        }
    }
    pthread_mutex_unlock(&g_pad_mu);
    if (e && e->match_input && present) {
        return sh_ret(c, (uint64_t)(uintptr_t)&g_fake_udev_entry);
    }
    return sh_ret(c, 0);
}

static int32_t shim_udev_list_entry_get_name(SeCpu *c)
{
    if (ARG0(c) == (uint64_t)(uintptr_t)&g_fake_udev_entry) {
        return sh_ret(c, (uint64_t)(uintptr_t)SH_EVDEV_SYSPATH);
    }
    return sh_ret(c, 0);
}

static int32_t shim_udev_list_entry_get_next(SeCpu *c)
{
    (void)c;
    return sh_ret(c, 0);
}

static FakeUdevDev *alloc_fake_udev_dev(const char *action)
{
    FakeUdevDev *d = (FakeUdevDev *)calloc(1, sizeof(FakeUdevDev));
    if (d) d->action = action;
    return d;
}

static int32_t shim_udev_device_new_from_syspath(SeCpu *c)
{
    const char *path = (const char *)(uintptr_t)ARG1(c);
    if (path && strcmp(path, SH_EVDEV_SYSPATH) == 0) {
        return sh_ret(c, (uint64_t)(uintptr_t)alloc_fake_udev_dev("add"));
    }
    return sh_ret(c, 0);
}

static int32_t shim_udev_device_new_from_devnum(SeCpu *c)
{
    char type = (char)ARG1(c);
    uint64_t devnum = ARG2(c);
    pthread_mutex_lock(&g_pad_mu);
    int present = g_pad_connected;
    pthread_mutex_unlock(&g_pad_mu);
    if (present && type == 'c' && devnum == SH_EVDEV_DEVNUM) {
        return sh_ret(c, (uint64_t)(uintptr_t)alloc_fake_udev_dev("add"));
    }
    return sh_ret(c, 0);
}

static int32_t shim_udev_device_unref(SeCpu *c)
{
    FakeUdevDev *d = (FakeUdevDev *)(uintptr_t)ARG0(c);
    if (d) free(d);
    return sh_ret(c, 0);
}

static int32_t shim_udev_device_get_devnode(SeCpu *c)
{
    if (!ARG0(c)) return sh_ret(c, 0);
    return sh_ret(c, (uint64_t)(uintptr_t)SH_EVDEV_PATH);
}

static int32_t shim_udev_device_get_subsystem(SeCpu *c)
{
    static const char sub[] = "input";
    if (!ARG0(c)) return sh_ret(c, 0);
    return sh_ret(c, (uint64_t)(uintptr_t)sub);
}

static int32_t shim_udev_device_get_action(SeCpu *c)
{
    FakeUdevDev *d = (FakeUdevDev *)(uintptr_t)ARG0(c);
    return sh_ret(c, (uint64_t)(uintptr_t)(d && d->action ? d->action : "add"));
}

static int32_t shim_udev_device_get_devnum(SeCpu *c)
{
    if (!ARG0(c)) return sh_ret(c, 0);
    return sh_ret(c, SH_EVDEV_DEVNUM);
}

static int32_t shim_udev_device_get_property_value(SeCpu *c)
{
    const char *key = (const char *)(uintptr_t)ARG1(c);
    if (!ARG0(c) || !key) return sh_ret(c, 0);
    if (strcmp(key, "ID_INPUT_JOYSTICK") == 0) return sh_ret(c, (uint64_t)(uintptr_t)"1");
    if (strcmp(key, "ID_INPUT") == 0)          return sh_ret(c, (uint64_t)(uintptr_t)"1");
    if (strcmp(key, "ID_VENDOR_ID") == 0)      return sh_ret(c, (uint64_t)(uintptr_t)"045e");
    if (strcmp(key, "ID_MODEL_ID") == 0)       return sh_ret(c, (uint64_t)(uintptr_t)"028e");
    if (strcmp(key, "ID_BUS") == 0)            return sh_ret(c, (uint64_t)(uintptr_t)"usb");
    if (strcmp(key, "DEVNAME") == 0)           return sh_ret(c, (uint64_t)(uintptr_t)SH_EVDEV_PATH);
    if (strcmp(key, "SUBSYSTEM") == 0)         return sh_ret(c, (uint64_t)(uintptr_t)"input");
    return sh_ret(c, 0);
}

static int32_t shim_udev_device_get_sysattr_value(SeCpu *c)
{
    const char *attr = (const char *)(uintptr_t)ARG1(c);
    if (!ARG0(c) || !attr) return sh_ret(c, 0);
    if (strcmp(attr, "name") == 0)       return sh_ret(c, (uint64_t)(uintptr_t)"Microsoft X-Box 360 pad");
    if (strcmp(attr, "id/vendor") == 0)  return sh_ret(c, (uint64_t)(uintptr_t)"045e");
    if (strcmp(attr, "id/product") == 0) return sh_ret(c, (uint64_t)(uintptr_t)"028e");
    if (strcmp(attr, "id/bustype") == 0) return sh_ret(c, (uint64_t)(uintptr_t)"0003");
    if (strcmp(attr, "id/version") == 0) return sh_ret(c, (uint64_t)(uintptr_t)"0110");
    return sh_ret(c, 0);
}

static int32_t shim_udev_monitor_new_from_netlink(SeCpu *c)
{
    (void)c;
    pthread_mutex_lock(&g_pad_mu);
    udev_pipe_ensure_locked();
    pthread_mutex_unlock(&g_pad_mu);
    return sh_ret(c, (uint64_t)(uintptr_t)&g_fake_udev_mon);
}

static int32_t shim_udev_monitor_get_fd(SeCpu *c)
{
    (void)c;
    pthread_mutex_lock(&g_pad_mu);
    udev_pipe_ensure_locked();
    int fd = g_udev_pipe[0];
    pthread_mutex_unlock(&g_pad_mu);
    return sh_ret(c, (uint64_t)(int64_t)fd);
}

static int32_t shim_udev_monitor_receive_device(SeCpu *c)
{
    (void)c;
    int action = 0;
    pthread_mutex_lock(&g_pad_mu);
    if (g_udev_pipe[0] >= 0) {
        char b;
        ssize_t rd = read(g_udev_pipe[0], &b, 1);
        (void)rd;
    }
    if (g_udev_ev_head != g_udev_ev_tail) {
        action = g_udev_events[g_udev_ev_head];
        g_udev_ev_head = (g_udev_ev_head + 1) % 16;
    }
    pthread_mutex_unlock(&g_pad_mu);
    if (action == 0) return sh_ret(c, 0);
    return sh_ret(c, (uint64_t)(uintptr_t)alloc_fake_udev_dev(action > 0 ? "add" : "remove"));
}

uint64_t sh_udev_dlsym(const char *name)
{
    if (!name) return 0;
    if (strcmp(name, "udev_new") == 0) return sh_register_thunk(name, shim_udev_new);
    if (strcmp(name, "udev_unref") == 0) return sh_register_thunk(name, shim_udev_unref);
    if (strcmp(name, "udev_enumerate_new") == 0) return sh_register_thunk(name, shim_udev_enumerate_new);
    if (strcmp(name, "udev_enumerate_unref") == 0) return sh_register_thunk(name, shim_udev_enumerate_unref);
    if (strcmp(name, "udev_enumerate_add_match_subsystem") == 0) return sh_register_thunk(name, shim_udev_enumerate_add_match_subsystem);
    if (strcmp(name, "udev_enumerate_add_match_property") == 0) return sh_register_thunk(name, shim_udev_enumerate_add_match_property);
    if (strcmp(name, "udev_enumerate_scan_devices") == 0) return sh_register_thunk(name, shim_udev_enumerate_scan_devices);
    if (strcmp(name, "udev_enumerate_get_list_entry") == 0) return sh_register_thunk(name, shim_udev_enumerate_get_list_entry);
    if (strcmp(name, "udev_list_entry_get_name") == 0) return sh_register_thunk(name, shim_udev_list_entry_get_name);
    if (strcmp(name, "udev_list_entry_get_next") == 0) return sh_register_thunk(name, shim_udev_list_entry_get_next);
    if (strcmp(name, "udev_device_new_from_syspath") == 0) return sh_register_thunk(name, shim_udev_device_new_from_syspath);
    if (strcmp(name, "udev_device_new_from_devnum") == 0) return sh_register_thunk(name, shim_udev_device_new_from_devnum);
    if (strcmp(name, "udev_device_unref") == 0) return sh_register_thunk(name, shim_udev_device_unref);
    if (strcmp(name, "udev_device_get_devnode") == 0) return sh_register_thunk(name, shim_udev_device_get_devnode);
    if (strcmp(name, "udev_device_get_subsystem") == 0) return sh_register_thunk(name, shim_udev_device_get_subsystem);
    if (strcmp(name, "udev_device_get_action") == 0) return sh_register_thunk(name, shim_udev_device_get_action);
    if (strcmp(name, "udev_device_get_devnum") == 0) return sh_register_thunk(name, shim_udev_device_get_devnum);
    if (strcmp(name, "udev_device_get_property_value") == 0) return sh_register_thunk(name, shim_udev_device_get_property_value);
    if (strcmp(name, "udev_device_get_sysattr_value") == 0) return sh_register_thunk(name, shim_udev_device_get_sysattr_value);
    if (strcmp(name, "udev_monitor_new_from_netlink") == 0) return sh_register_thunk(name, shim_udev_monitor_new_from_netlink);
    if (strcmp(name, "udev_monitor_get_fd") == 0) return sh_register_thunk(name, shim_udev_monitor_get_fd);
    if (strcmp(name, "udev_monitor_receive_device") == 0) return sh_register_thunk(name, shim_udev_monitor_receive_device);
    return sh_register_thunk(name, shim_XRet0);
}

/* ============================================================================
 * Minimal dummy libGL.so.1 / GLX shim: Unity 2020.3 passes SDL_WINDOW_OPENGL
 * to SDL_CreateWindow even in -force-vulkan mode. Returning a valid XVisualInfo
 * lets SDL_CreateWindow succeed so Unity creates the Vulkan swapchain cleanly.
 * ============================================================================ */
static int32_t shim_glXQueryVersion(SeCpu *c)
{
    int *maj = (int *)(uintptr_t)ARG1(c), *min = (int *)(uintptr_t)ARG2(c);
    if (maj) *maj = 1;
    if (min) *min = 4;
    return sh_ret(c, 1);
}

static int32_t shim_glXQueryExtensionsString(SeCpu *c)
{
    static const char exts[] = "GLX_ARB_create_context GLX_EXT_swap_control";
    return sh_ret(c, (uint64_t)(uintptr_t)exts);
}

static int32_t shim_glXChooseVisual(SeCpu *c)
{
    x11_init_structs();
    uint8_t *vi = calloc(1, 64);
    *(FakeVisual **)(vi + 0) = &g_visual;
    *(uint64_t *)(vi + 8) = 0x21;
    *(int32_t *)(vi + 16) = 0;
    *(int32_t *)(vi + 20) = 24;
    *(int32_t *)(vi + 24) = 4;
    *(uint64_t *)(vi + 32) = 0xff0000;
    *(uint64_t *)(vi + 40) = 0x00ff00;
    *(uint64_t *)(vi + 48) = 0x0000ff;
    *(int32_t *)(vi + 56) = 256;
    *(int32_t *)(vi + 60) = 8;
    return sh_ret(c, (uint64_t)(uintptr_t)vi);
}

static int32_t shim_glXChooseFBConfig(SeCpu *c)
{
    int *nelem = (int *)(uintptr_t)ARG3(c);
    void **arr = calloc(1, sizeof(void *));
    arr[0] = (void *)0x61FB0001ULL;
    if (nelem) *nelem = 1;
    return sh_ret(c, (uint64_t)(uintptr_t)arr);
}

static int32_t shim_glXGetFBConfigAttrib(SeCpu *c)
{
    int attr = (int)ARG2(c);
    int *val = (int *)(uintptr_t)ARG3(c);
    if (val) {
        if (attr == 0x800b) *val = 0x21;      /* GLX_VISUAL_ID */
        else if (attr == 0x8010) *val = 1;    /* GLX_DRAWABLE_TYPE */
        else if (attr == 0x8011) *val = 1;    /* GLX_RENDER_TYPE */
        else if (attr == 5) *val = 1;         /* GLX_DOUBLEBUFFER */
        else if (attr == 8 || attr == 9 || attr == 10 || attr == 11) *val = 8; /* RGBA sizes */
        else if (attr == 12) *val = 24;       /* GLX_DEPTH_SIZE */
        else if (attr == 13) *val = 8;        /* GLX_STENCIL_SIZE */
        else *val = 0;
    }
    return sh_ret(c, 0);
}

static int32_t shim_glXGetProcAddress(SeCpu *c)
{
    const char *name = (const char *)(uintptr_t)ARG0(c);
    return sh_ret(c, sh_glx_dlsym(name));
}

static int32_t shim_glXRetFake(SeCpu *c) { return sh_ret(c, 0x61C70001ULL); }
static int32_t shim_glXRet1(SeCpu *c)    { return sh_ret(c, 1); }
static int32_t shim_glXRet0(SeCpu *c)    { return sh_ret(c, 0); }

uint64_t sh_glx_dlsym(const char *name)
{
    if (!name) return 0;
    if (strcmp(name, "glXQueryVersion") == 0) return sh_register_thunk(name, shim_glXQueryVersion);
    if (strcmp(name, "glXQueryExtension") == 0 || strcmp(name, "glXMakeCurrent") == 0)
        return sh_register_thunk(name, shim_glXRet1);
    if (strcmp(name, "glXQueryExtensionsString") == 0 || strcmp(name, "glXGetClientString") == 0)
        return sh_register_thunk(name, shim_glXQueryExtensionsString);
    if (strcmp(name, "glXChooseVisual") == 0 || strcmp(name, "glXGetVisualFromFBConfig") == 0)
        return sh_register_thunk(name, shim_glXChooseVisual);
    if (strcmp(name, "glXChooseFBConfig") == 0 || strcmp(name, "glXGetFBConfigs") == 0)
        return sh_register_thunk(name, shim_glXChooseFBConfig);
    if (strcmp(name, "glXGetFBConfigAttrib") == 0 || strcmp(name, "glXGetConfig") == 0)
        return sh_register_thunk(name, shim_glXGetFBConfigAttrib);
    if (strcmp(name, "glXGetProcAddress") == 0 || strcmp(name, "glXGetProcAddressARB") == 0)
        return sh_register_thunk(name, shim_glXGetProcAddress);
    if (strcmp(name, "glXCreateContext") == 0 || strcmp(name, "glXCreateNewContext") == 0 ||
        strcmp(name, "glXCreateContextAttribsARB") == 0)
        return sh_register_thunk(name, shim_glXRetFake);
    return sh_register_thunk(name, shim_glXRet0);
}
