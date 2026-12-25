// SPDX-License-Identifier: AGPL-3.0-only
// Platform layer for the Switch 2 homebrew environment (libounce + kaiHEN/hbmenu):
// EGL/OpenGL ES 2 through Mesa over OunceVK, libnx pad/touch input, audout audio.
// Same interface as platform_sdl.c; no SDL2 dependency.

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <switch.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#include "host.h"

static void audio_stop(void);

static EGLDisplay g_display = EGL_NO_DISPLAY;
static EGLSurface g_surface = EGL_NO_SURFACE;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static int win_w, win_h;

// ---------------------------------------------------------------- key map (DOM key/code/keyCode)
typedef struct {
    const char *key, *code;
    int key_code;
} keymap;

static const keymap keys[] = {
    {" ", "Space", 32},          {"Enter", "Enter", 13},
    {"Backspace", "Backspace", 8}, {"Escape", "Escape", 27},
    {"Tab", "Tab", 9},           {"ArrowUp", "ArrowUp", 38},
    {"ArrowDown", "ArrowDown", 40}, {"ArrowLeft", "ArrowLeft", 37},
    {"ArrowRight", "ArrowRight", 39}, {"Shift", "ShiftLeft", 16},
    {"Control", "ControlLeft", 17}, {"Alt", "AltLeft", 18},
    {"Delete", "Delete", 46},    {"Home", "Home", 36},
    {"End", "End", 35},          {"PageUp", "PageUp", 33},
    {"PageDown", "PageDown", 34}, {"-", "Minus", 189},
    {"=", "Equal", 187},         {",", "Comma", 188},
    {".", "Period", 190},        {"/", "Slash", 191},
    {";", "Semicolon", 186},     {"'", "Quote", 222},
    {"[", "BracketLeft", 219},   {"]", "BracketRight", 221},
    {"\\", "Backslash", 220},   {"`", "Backquote", 192},
};

static char letter_key[26][2], letter_code[26][5], digit_key[10][2], digit_code[10][7], fkey[12][4];

static bool map_key_name(const char *name, plat_event *ev) {
    if (strlen(name) == 1 && ((name[0] >= 'a' && name[0] <= 'z') || (name[0] >= 'A' && name[0] <= 'Z'))) {
        int i = (name[0] >= 'a' ? name[0] - 'a' : name[0] - 'A');
        ev->key = letter_key[i];
        ev->code = letter_code[i];
        ev->key_code = 'A' + i;
        return true;
    }
    if (strlen(name) == 1 && name[0] >= '0' && name[0] <= '9') {
        int i = name[0] - '0';
        ev->key = digit_key[i];
        ev->code = digit_code[i];
        ev->key_code = '0' + i;
        return true;
    }
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
        if (!strcmp(keys[i].code, name) || !strcmp(keys[i].key, name)) {
            ev->key = keys[i].key;
            ev->code = keys[i].code;
            ev->key_code = keys[i].key_code;
            return true;
        }
    }
    for (int i = 0; i < 12; i++) {
        if (!strcmp(fkey[i], name)) {
            ev->key = ev->code = fkey[i];
            ev->key_code = 112 + i;
            return true;
        }
    }
    return false;
}

static plat_event injected[32];
static int n_injected;

void plat_inject_key(const char *name, bool down) {
    if (n_injected >= 32) return;
    plat_event ev = {0};
    ev.type = down ? PEV_KEY_DOWN : PEV_KEY_UP;
    if (!map_key_name(name, &ev)) {
        host_log("[input] unknown key name: %s", name);
        return;
    }
    injected[n_injected++] = ev;
}

void plat_inject_pointer(plat_event_type type, float x, float y) {
    if (n_injected >= 32) return;
    injected[n_injected++] = (plat_event){.type = type, .x = x, .y = y};
}

// ---------------------------------------------------------------- input
static PadState pads[4];
static bool touch_ready;
static bool touch_active;
static float touch_x, touch_y;

static bool egl_try_config(int stencil, EGLConfig *config) {
    EGLint attributes[32];
    int n = 0;
    attributes[n++] = EGL_RENDERABLE_TYPE; attributes[n++] = EGL_OPENGL_ES2_BIT;
    attributes[n++] = EGL_SURFACE_TYPE;    attributes[n++] = EGL_WINDOW_BIT;
    attributes[n++] = EGL_RED_SIZE;        attributes[n++] = 8;
    attributes[n++] = EGL_GREEN_SIZE;      attributes[n++] = 8;
    attributes[n++] = EGL_BLUE_SIZE;       attributes[n++] = 8;
    attributes[n++] = EGL_ALPHA_SIZE;      attributes[n++] = 8;
    if (stencil) { attributes[n++] = EGL_STENCIL_SIZE; attributes[n++] = 8; }
    attributes[n++] = EGL_DEPTH_SIZE;      attributes[n++] = 0;
    attributes[n++] = EGL_NONE;
    EGLint count = 0;
    if (!eglChooseConfig(g_display, attributes, config, 1, &count) || count < 1) return false;
    return true;
}

bool plat_init(int w, int h) {
    win_w = w > 0 ? w : 1280;
    win_h = h > 0 ? h : 720;
    for (int i = 0; i < 26; i++) {
        letter_key[i][0] = 'a' + i;
        snprintf(letter_code[i], sizeof letter_code[i], "Key%c", 'A' + i);
    }
    for (int i = 0; i < 10; i++) {
        digit_key[i][0] = '0' + i;
        snprintf(digit_code[i], sizeof digit_code[i], "Digit%d", i);
    }
    for (int i = 0; i < 12; i++) snprintf(fkey[i], sizeof fkey[i], "F%d", i + 1);

    padConfigureInput(4, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pads[0]);
    padInitialize(&pads[1], HidNpadIdType_No2);
    padInitialize(&pads[2], HidNpadIdType_No3);
    padInitialize(&pads[3], HidNpadIdType_No4);
    for (int i = 0; i < 4; i++) padUpdate(&pads[i]);

    // Touch screen service activation (same call nx2-flow uses; aborts in some applet contexts).
    const u64 aruid = appletGetAppletResourceUserId();
    touch_ready = R_SUCCEEDED(serviceDispatchIn(hidGetServiceSession(), 11, aruid, .in_send_pid = true));

    // Mesa shader cache on the SD card.
    char cache[600];
    snprintf(cache, sizeof cache, "%s/cache", g_cfg.app_dir ? g_cfg.app_dir : "sdmc:/switch/pokerogue-nx2");
    mkdir(cache, 0777);
    snprintf(cache, sizeof cache, "%s/cache/mesa", g_cfg.app_dir ? g_cfg.app_dir : "sdmc:/switch/pokerogue-nx2");
    mkdir(cache, 0777);
    setenv("MESA_SHADER_CACHE_DIR", cache, 1);

    g_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_display == EGL_NO_DISPLAY) { host_log("[gpu] EGL display unavailable"); return false; }
    EGLint major = 0, minor = 0;
    if (!eglInitialize(g_display, &major, &minor)) { host_log("[gpu] EGL init failed (%#x)", eglGetError()); return false; }
    host_log("[gpu] EGL %d.%d: %s, %s", major, minor, eglQueryString(g_display, EGL_VENDOR), eglQueryString(g_display, EGL_VERSION));
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLConfig config;
    if (!egl_try_config(1, &config) && !egl_try_config(0, &config)) {
        host_log("[gpu] no compatible EGL config (%#x)", eglGetError());
        return false;
    }
    nwindowSetDimensions(nwindowGetDefault(), win_w, win_h);
    g_surface = eglCreateWindowSurface(g_display, config, (EGLNativeWindowType)(uintptr_t)nwindowGetDefault(), NULL);
    if (g_surface == EGL_NO_SURFACE) { host_log("[gpu] EGL window surface failed (%#x)", eglGetError()); return false; }
    const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    g_ctx = eglCreateContext(g_display, config, EGL_NO_CONTEXT, ctx_attr);
    if (g_ctx == EGL_NO_CONTEXT || !eglMakeCurrent(g_display, g_surface, g_surface, g_ctx)) {
        host_log("[gpu] EGL context failed (%#x)", eglGetError());
        return false;
    }
    eglSwapInterval(g_display, 1);
    host_log("GL: %s | %s | %s", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VENDOR));
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    if (!renderer || strstr(renderer, "llvmpipe") || strstr(renderer, "softpipe") || strstr(renderer, "Software")) {
        host_log("[gpu] Hardware GPU renderer required; refusing software rendering");
        return false;
    }
    host_log("[gpu] Switch 2 EGL/GLES path active: %s", renderer);
    return true;
}

void plat_shutdown(void) {
    audio_stop();
    if (g_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(g_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_display, g_ctx);
        if (g_surface != EGL_NO_SURFACE) eglDestroySurface(g_display, g_surface);
        eglTerminate(g_display);
        g_ctx = EGL_NO_CONTEXT;
        g_surface = EGL_NO_SURFACE;
        g_display = EGL_NO_DISPLAY;
    }
}

bool plat_poll_event(plat_event *ev) {
    if (!appletMainLoop()) { memset(ev, 0, sizeof *ev); ev->type = PEV_QUIT; return true; }
    if (n_injected) {
        *ev = injected[0];
        memmove(injected, injected + 1, --n_injected * sizeof *injected);
        return true;
    }
    HidTouchScreenState ts;
    if (touch_ready && hidGetTouchScreenStates(&ts, 1) && ts.count > 0) {
        float x = (float)ts.touches[0].x * (float)win_w / 1280.0f;
        float y = (float)ts.touches[0].y * (float)win_h / 720.0f;
        if (x < 0) x = 0;
        if (y < 0) y = 0;
        if (x > win_w - 1) x = (float)(win_w - 1);
        if (y > win_h - 1) y = (float)(win_h - 1);
        if (!touch_active || x != touch_x || y != touch_y) {
            memset(ev, 0, sizeof *ev);
            ev->type = touch_active ? PEV_POINTER_MOVE : PEV_POINTER_DOWN;
            ev->x = touch_x = x;
            ev->y = touch_y = y;
            ev->pointer_id = 0;
            touch_active = true;
            return true;
        }
    } else if (touch_active) {
        memset(ev, 0, sizeof *ev);
        ev->type = PEV_POINTER_UP;
        ev->x = touch_x;
        ev->y = touch_y;
        ev->pointer_id = 0;
        touch_active = false;
        return true;
    }
    return false;
}

int plat_gamepads(plat_gamepad *out, int max) {
    static const char *ids[4] = {"Switch 2 Controller 1", "Switch 2 Controller 2", "Switch 2 Controller 3", "Switch 2 Controller 4"};
    int n = 0;
    for (int i = 0; i < 4 && n < max; i++) {
        padUpdate(&pads[i]);
        if (!padIsConnected(&pads[i])) continue;
        plat_gamepad *p = &out[n];
        memset(p, 0, sizeof *p);
        p->connected = true;
        p->id = ids[i];
        const u64 b = padGetButtons(&pads[i]);
        // W3C "standard" layout with Nintendo's printed letters: A confirms, B cancels.
        p->buttons[0] = (b & HidNpadButton_A) ? 1.0f : 0.0f;
        p->buttons[1] = (b & HidNpadButton_B) ? 1.0f : 0.0f;
        p->buttons[2] = (b & HidNpadButton_X) ? 1.0f : 0.0f;
        p->buttons[3] = (b & HidNpadButton_Y) ? 1.0f : 0.0f;
        p->buttons[4] = (b & HidNpadButton_L) ? 1.0f : 0.0f;
        p->buttons[5] = (b & HidNpadButton_R) ? 1.0f : 0.0f;
        p->buttons[6] = (b & HidNpadButton_ZL) ? 1.0f : 0.0f;
        p->buttons[7] = (b & HidNpadButton_ZR) ? 1.0f : 0.0f;
        p->buttons[8] = (b & HidNpadButton_Minus) ? 1.0f : 0.0f;
        p->buttons[9] = (b & HidNpadButton_Plus) ? 1.0f : 0.0f;
        p->buttons[10] = (b & HidNpadButton_StickL) ? 1.0f : 0.0f;
        p->buttons[11] = (b & HidNpadButton_StickR) ? 1.0f : 0.0f;
        p->buttons[12] = (b & HidNpadButton_Up) ? 1.0f : 0.0f;
        p->buttons[13] = (b & HidNpadButton_Down) ? 1.0f : 0.0f;
        p->buttons[14] = (b & HidNpadButton_Left) ? 1.0f : 0.0f;
        p->buttons[15] = (b & HidNpadButton_Right) ? 1.0f : 0.0f;
        p->buttons[16] = 0.0f;
        const HidAnalogStickState l = padGetStickPos(&pads[i], 0), r = padGetStickPos(&pads[i], 1);
        p->axes[0] = (float)l.x / 32767.0f;
        p->axes[1] = -(float)l.y / 32767.0f;
        p->axes[2] = (float)r.x / 32767.0f;
        p->axes[3] = -(float)r.y / 32767.0f;
        n++;
    }
    return n;
}

void plat_swap(void) { if (g_display != EGL_NO_DISPLAY && g_surface != EGL_NO_SURFACE) eglSwapBuffers(g_display, g_surface); }

void plat_set_frame_interval(int vblanks) {
    if (g_display != EGL_NO_DISPLAY) eglSwapInterval(g_display, vblanks < 1 ? 1 : vblanks);
}

void plat_gpu_stats(double *avg_ms, double *max_ms, int *samples) { *avg_ms = *max_ms = 0, *samples = 0; }

void plat_drawable_size(int *w, int *h) { *w = win_w; *h = win_h; }

// ---------------------------------------------------------------- text entry (test stand-in)
static int ime_state;    // 0 none, 1 open, 2 answered, 3 cancelled
static char ime_text[1024];

bool plat_ime_open(const char *title, const char *initial, int max_len, bool password) {
    (void)initial;
    host_log("[ime] open \"%s\" (max %d%s)", title, max_len, password ? ", password" : "");
    ime_state = 1;
    return true;
}

void plat_ime_answer(const char *text) {
    if (ime_state != 1) return;
    if (text) {
        snprintf(ime_text, sizeof ime_text, "%s", text);
        ime_state = 2;
    } else {
        ime_state = 3;
    }
}

int plat_ime_poll(char *out, size_t n) {
    if (ime_state == 2) {
        snprintf(out, n, "%s", ime_text);
        ime_state = 0;
        return 1;
    }
    if (ime_state == 3) {
        ime_state = 0;
        return -1;
    }
    return 0;
}

void plat_keep_awake(void) {
    static bool done;
    if (!done) {
        appletSetAutoSleepDisabled(true);
        done = true;
    }
}

long long plat_free_space(const char *path) {
    struct statvfs v;
    return statvfs(path, &v) == 0 ? (long long)v.f_bavail * (long long)v.f_frsize : -1;
}

// ---------------------------------------------------------------- audio (audout, 48 kHz stereo s16)
#define AUDIO_FRAMES 1024
#define AUDIO_BYTES (AUDIO_FRAMES * 2 * 2)
#define AUDIO_BUFFERS 4

static void (*audio_mix_fn)(int16_t *, int);
static bool audio_running;
static pthread_t audio_thread_id;
static AudioOutBuffer audio_buffers[AUDIO_BUFFERS];
static void *audio_bufs_mem[AUDIO_BUFFERS];

static void *audio_thread(void *arg) {
    (void)arg;
    while (audio_running) {
        AudioOutBuffer *released = NULL;
        u32 count = 0;
        const Result rc = audoutWaitPlayFinish(&released, &count, 100000000ULL);
        if (R_FAILED(rc) || !released || count == 0) continue;
        if (!audio_running) break;
        audio_mix_fn((int16_t *)released->buffer, AUDIO_FRAMES);
        audoutAppendAudioOutBuffer(released);
    }
    return NULL;
}

bool plat_audio_start(int rate, void (*mix)(int16_t *out, int frames)) {
    audio_mix_fn = mix;
    if (audio_running) return true;
    Result rc = audoutInitialize();
    if (R_SUCCEEDED(rc)) rc = audoutStartAudioOut();
    if (R_FAILED(rc)) {
        host_log("[audio] audout init failed (%#x)", rc);
        if (R_SUCCEEDED(rc)) audoutExit();
        return false;
    }
    const u32 dev_rate = audoutGetSampleRate();
    host_log("[audio] audout output: %u Hz (mixer %d Hz)", (unsigned)dev_rate, rate);
    for (int k = 0; k < AUDIO_BUFFERS; k++) {
        audio_bufs_mem[k] = aligned_alloc(0x1000, AUDIO_BYTES);
        if (!audio_bufs_mem[k]) { host_log("[audio] out of memory"); audoutStopAudioOut(); audoutExit(); return false; }
        memset(audio_bufs_mem[k], 0, AUDIO_BYTES);
        memset(&audio_buffers[k], 0, sizeof audio_buffers[k]);
        audio_buffers[k].buffer = audio_bufs_mem[k];
        audio_buffers[k].buffer_size = AUDIO_BYTES;
        audio_buffers[k].data_size = AUDIO_BYTES;
        audoutAppendAudioOutBuffer(&audio_buffers[k]);
    }
    audio_running = true;
    if (pthread_create(&audio_thread_id, NULL, audio_thread, NULL) != 0) {
        audio_running = false;
        host_log("[audio] pthread_create failed");
        audoutStopAudioOut();
        audoutExit();
        return false;
    }
    return true;
}

static void audio_stop(void) {
    if (!audio_running) return;
    audio_running = false;
    // audoutWaitPlayFinish returns within its 100 ms timeout.
    pthread_join(audio_thread_id, NULL);
    audoutStopAudioOut();
    audoutExit();
    for (int k = 0; k < AUDIO_BUFFERS; k++) {
        free(audio_bufs_mem[k]);
        audio_bufs_mem[k] = NULL;
    }
}

void plat_thread_setup(const char *name, int core, int priority) { (void)name, (void)core, (void)priority; }

void plat_relaunch(int argc, char **argv) {
    (void)argc;
    (void)argv;
    audio_stop();
    if (!envHasNextLoad() || R_FAILED(envSetNextLoad("sdmc:/switch/pokerogue-nx2/pokerogue-nx2.nro", ""))) {
        host_log("[app] envSetNextLoad unavailable: exiting to hbmenu");
    }
    exit(0);
}
