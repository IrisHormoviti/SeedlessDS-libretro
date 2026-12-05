#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <dirent.h>

#include <libretro.h>
#include "libretro_internal.h"
#include "libretro_core_options.h"
#include "dlp_ui.h"
#include "memory/dlp_client.h"
#include "network.h"
#ifdef SEEDLESS_GLES_COMPUTE
#include "compute.h"
#endif

#include "seedlessds/nds.h"
#include "seedlessds/control.h"
#include "seedlessds/platform.h"
#include "frontend/frontend.h"

/* Internal core symbols (not in public headers). */
void recon_present_set_mode(unsigned mode);
extern unsigned recon_present_flips;
extern unsigned recon_present_seen;
#if defined(SEEDLESS_JIT_PROFILE)
void jit_profile_reset(void);
void jit_profile_read(uint64_t *blocks, uint64_t *analysis_us);
void jit_dispatch_profile_read_ways(uint64_t *primary_misses,
                                    uint64_t *secondary_way0_hits,
                                    uint64_t *secondary_way1_hits);
void jit_transfer_profile_read(uint64_t *ldm_calls, uint64_t *ldm_hits,
                               uint64_t *gxfifo_stm_calls,
                               uint64_t *gxfifo_stm_hits);
void jit_warm_cache_profile_read(uint64_t *loaded, uint64_t *signature_skips,
                                 uint64_t *already_compiled, uint64_t *candidates,
                                 uint64_t *compiled_blocks,
                                 uint64_t *native_blocks_restored);
#endif
#define RECON_PRESENT_PREDICATE 1u
#define RECON_PRESENT_NO_UPLOAD 4u

#define CORE_NAME "SeedlessDS"
#define CORE_VERSION "0.1.0"

static retro_log_printf_t log_cb;
static retro_environment_t environ_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_t audio_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;

static nds_t *g_nds;
static nds_platform_t g_network_platform;
static pthread_t g_emu_thread;
static pthread_mutex_t g_save_ram_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_save_ram_cond = PTHREAD_COND_INITIALIZER;
static void *g_save_ram_data;
static size_t g_save_ram_size;
static int g_save_ram_ready;
static int g_frontend_started;
static int g_load_finished;
/* Shared with emu thread — must be volatile or the wait loop is optimized
 * into an infinite sched_yield (black screen, menu unresponsive). */
static volatile int g_emu_running;
static volatile int g_emu_started;
static char g_rom_path[4096];
static int g_dlp_menu_active;
static int g_dlp_has_boot_rom;
static const uint8_t *g_dlp_boot_rom;
static size_t g_dlp_boot_rom_size;
static uint8_t g_dlp_mb_param[DLP_MBPARAM_SIZE];
static char g_system_dir[4096];
static char g_save_dir[4096];
static uint64_t g_config_bits;
static bool g_libretro_supports_option_categories;
/* Virtual stylus for devices without a touchscreen: right stick moves,
 * R3 presses. Coordinates are on the lower DS screen (0..W-1, 0..H-1). */
static float g_stylus_x = (float)(SEEDLESS_SCREEN_W / 2);
static float g_stylus_y = (float)(SEEDLESS_SCREEN_H / 2);
static int g_stylus_touching;
/* The crosshair is a virtual-stylus aid. A real touchscreen press already
 * shows the stylus, so drawing it there only obscures the game. */
static int g_cursor_from_stick;
extern void jit_native_cache_set_root(const char *path);
void seedless_libretro_native_cache_report(const char *status,
    uint32_t blocks, uint32_t dependencies, uint32_t itcm_variants, int error)
{
    const char *profile = getenv("SEEDLESS_JIT_STATS");
    if (profile && strcmp(profile, "1") == 0) {
        fprintf(stderr,
            CORE_NAME ": native JIT cache save: %s blocks=%u deps=%u itcm=%u errno=%d\n",
            status, blocks, dependencies, itcm_variants, error);
    } else if (log_cb) {
        log_cb(RETRO_LOG_INFO,
            CORE_NAME ": native JIT cache save: %s blocks=%u deps=%u itcm=%u errno=%d\n",
            status, blocks, dependencies, itcm_variants, error);
    }
}

/* Called by the core after cart backup mounting has fully initialized RAM. */
void seedless_libretro_publish_save_ram(void *data, size_t size)
{
    pthread_mutex_lock(&g_save_ram_mutex);
    g_save_ram_data = data;
    g_save_ram_size = data ? size : 0;
    g_save_ram_ready = 1;
    pthread_cond_broadcast(&g_save_ram_cond);
    pthread_mutex_unlock(&g_save_ram_mutex);
}

/* Keep emulation paused until the frontend has had its post-load SRAM import
 * opportunity. The first retro_run call happens after that import. */
void seedless_libretro_wait_for_frontend(void)
{
    pthread_mutex_lock(&g_save_ram_mutex);
    while (!g_frontend_started && !g_load_finished)
        pthread_cond_wait(&g_save_ram_cond, &g_save_ram_mutex);
    pthread_mutex_unlock(&g_save_ram_mutex);
}

static int wait_for_save_ram_ready(void)
{
    int ready;
    pthread_mutex_lock(&g_save_ram_mutex);
    while (!g_save_ram_ready && !g_load_finished)
        pthread_cond_wait(&g_save_ram_cond, &g_save_ram_mutex);
    ready = g_save_ram_ready && !g_load_finished;
    pthread_mutex_unlock(&g_save_ram_mutex);
    return ready;
}

static void wake_save_ram_waiters(void)
{
    pthread_mutex_lock(&g_save_ram_mutex);
    g_frontend_started = 1;
    pthread_cond_broadcast(&g_save_ram_cond);
    pthread_mutex_unlock(&g_save_ram_mutex);
}
#define STYLUS_DEADZONE 0x1800
#define STYLUS_SPEED_PX 4.5f
#define ANALOG_DPAD_DEADZONE 0x1800

static uint32_t *g_frame;
static size_t g_frame_pixels;
/* The internal resolution requested by `seedlessds_resolution`: 1 presents the
 * reduced 256×192 screens, 2..8 present the engine's full-resolution pages. */
static unsigned g_scale = 1;
static int16_t g_audio_tmp[SEEDLESS_AUDIO_RATE]; /* stereo frames * 2 */

/* Optional frontend profiling and uncapped emulation controls. These are
 * deliberately environment-only so normal libretro behavior is unchanged. */
static int g_pace_profile_enabled;
static uint32_t g_pace_flip_us;
static uint32_t g_pace_video_us;
static uint32_t g_pace_audio_us;

static uint64_t pace_profile_now_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return 0;
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

static uint32_t pace_profile_elapsed_us(uint64_t start)
{
    uint64_t end = pace_profile_now_ns();
    uint64_t elapsed = end >= start ? (end - start) / 1000ull : 0;
    return elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
}

#if defined(SEEDLESS_JIT_PROFILE)
static void report_jit_profile(void)
{
    const char *enabled = getenv("SEEDLESS_JIT_STATS");
    uint64_t blocks = 0, analysis_us = 0, misses = 0, secondary_way0 = 0, secondary_way1 = 0;
    uint64_t ldm_calls = 0, ldm_hits = 0, gx_calls = 0, gx_hits = 0;
    uint64_t warm_loaded = 0, signature_skips = 0, already_compiled = 0;
    uint64_t candidates = 0, warm_compiled = 0, native_restored = 0;

    if (!enabled || strcmp(enabled, "1") != 0)
        return;
    jit_profile_read(&blocks, &analysis_us);
    jit_dispatch_profile_read_ways(&misses, &secondary_way0, &secondary_way1);
    jit_transfer_profile_read(&ldm_calls, &ldm_hits, &gx_calls, &gx_hits);
    jit_warm_cache_profile_read(&warm_loaded, &signature_skips,
        &already_compiled, &candidates, &warm_compiled, &native_restored);
    fprintf(stderr,
        "SeedlessDS JIT profile: blocks=%llu analysis_us=%llu dispatch_primary_miss=%llu secondary_way0=%llu secondary_way1=%llu ldm=%llu/%llu gxfifo_stm=%llu/%llu warm_loaded=%llu warm_candidates=%llu warm_compiled=%llu native_restored=%llu signature_skips=%llu already_compiled=%llu\n",
        (unsigned long long)blocks, (unsigned long long)analysis_us,
        (unsigned long long)misses, (unsigned long long)secondary_way0,
        (unsigned long long)secondary_way1,
        (unsigned long long)ldm_hits, (unsigned long long)ldm_calls,
        (unsigned long long)gx_hits, (unsigned long long)gx_calls,
        (unsigned long long)warm_loaded, (unsigned long long)candidates,
        (unsigned long long)warm_compiled, (unsigned long long)native_restored,
        (unsigned long long)signature_skips,
        (unsigned long long)already_compiled);
}
#endif

#if defined(SEEDLESS_COMPUTE_PROFILE) && defined(SEEDLESS_GLES_COMPUTE)
static void report_compute_profile(void)
{
    const char *enabled = getenv("SEEDLESS_COMPUTE_STATS");
    compute_profile_t profile;
    if (!enabled || strcmp(enabled, "1") != 0)
        return;

    compute_profile_read(&profile);
    if (profile.draws == 0)
        return;

    double scale = 1.0 / (double)profile.draws / 1000.0;
    double gpu_scale = profile.gpu_timed_draws
        ? 1.0 / (double)profile.gpu_timed_draws / 1000.0 : 0.0;
    fprintf(stderr,
        "SeedlessDS compute profile: draws=%llu upload_us=%.2f submit_us=%.2f "
        "map_wait_us=%.2f copy_us=%.2f gpu_us=%.2f gpu_timed=%llu "
        "gpu_disjoint=%llu\n",
        (unsigned long long)profile.draws,
        profile.upload_ns * scale, profile.submit_ns * scale,
        profile.map_wait_ns * scale, profile.copy_ns * scale,
        profile.gpu_ns * gpu_scale,
        (unsigned long long)profile.gpu_timed_draws,
        (unsigned long long)profile.gpu_disjoint_draws);
}
#endif

__attribute__((visibility("default")))
void seedlessds_pace_timing(uint32_t *flip, uint32_t *video, uint32_t *audio)
{
    if (flip) *flip = g_pace_profile_enabled ? g_pace_flip_us : 0;
    if (video) *video = g_pace_profile_enabled ? g_pace_video_us : 0;
    if (audio) *audio = g_pace_profile_enabled ? g_pace_audio_us : 0;
}

__attribute__((visibility("default")))
int seedlessds_wireless_active(void)
{
    return seedless_network_wireless_active();
}

/* Frontend extension: set the emulated lid. A frontend maps a host sleep
 * to it, so games get their sleep behaviour and wake on the lid-open IRQ. */
__attribute__((visibility("default")))
void seedlessds_hinge(int closed)
{
    nds_hinge(FRONTEND->machine, closed);
}

static void log_fallback(enum retro_log_level level, const char *fmt, ...)
{
    va_list ap;
    (void)level;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static void mkdir_p(const char *path)
{
    char tmp[4096];
    size_t len = strlen(path);
    char *p;

    if (len == 0 || len >= sizeof tmp)
        return;
    memcpy(tmp, path, len + 1);
    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void install_system_file(const char *name)
{
    char src[4200], dst[4200];
    FILE *in, *out;
    char buf[4096];
    size_t n;

    snprintf(dst, sizeof dst, "%s/User/system/%s", g_system_dir, name);
    if ((out = fopen(dst, "rb"))) {
        fclose(out);
        return;
    }

    snprintf(src, sizeof src, "%s/%s", g_system_dir, name);
    in = fopen(src, "rb");
    if (!in) {
        snprintf(src, sizeof src, "%s/SeedlessDS/%s", g_system_dir, name);
        in = fopen(src, "rb");
    }
    if (!in)
        return;

    out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return;
    }
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        fwrite(buf, 1, n, out);
    fclose(in);
    fclose(out);
}

static void configure_native_cache_dir(void)
{
    char path[4096];
    char resolved[4096];
    const char *home = getenv("HOME");
    struct stat st;
    /* Native instructions must live in the account's private home cache, not
     * beside frontend saves, which may be on shared or removable storage. */
    jit_native_cache_set_root(NULL);
    if (!home || !*home)
        return;
    int n = snprintf(path, sizeof path, "%s/.cache", home);
    if (n < 0 || (size_t)n >= sizeof path)
        return;
    if (mkdir(path, 0700) != 0 && errno != EEXIST)
        return;
    if (lstat(home, &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0022u) != 0)
        return;
    if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0022u) != 0)
        return;
    n = snprintf(path, sizeof path, "%s/.cache/seedless-native-jit", home);
    if (n < 0 || (size_t)n >= sizeof path)
        return;
    if (mkdir(path, 0700) != 0 && errno != EEXIST)
        return;
    if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid())
        return;
    if ((st.st_mode & 077u) != 0 && chmod(path, 0700) != 0)
        return;
    if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 077u) != 0)
        return;
    if (!realpath(path, resolved))
        return;
    jit_native_cache_set_root(resolved);
}

static const char *opt_value(const char *key, const char *fallback)
{
    struct retro_variable var;

    var.key = key;
    var.value = NULL;
    if (environ_cb && environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &var) &&
        var.value && *var.value)
        return var.value;
    return fallback;
}

static int opt_enabled(const char *key, int default_on)
{
    const char *v = opt_value(key, default_on ? "enabled" : "disabled");
    return strcmp(v, "enabled") == 0 || strcmp(v, "true") == 0 ||
           strcmp(v, "1") == 0;
}

/* ---- Fast-forward bindings ----
 * Two independent libretro hotkey bindings: one holds fast-forward, the other
 * toggles it. The DS has no L2/R2/L3, so those are free for the defaults. */
#define FF_BIND_L2 (1u << RETRO_DEVICE_ID_JOYPAD_L2)
#define FF_BIND_R2 (1u << RETRO_DEVICE_ID_JOYPAD_R2)
#define FF_BIND_L3 (1u << RETRO_DEVICE_ID_JOYPAD_L3)

static uint32_t g_ff_toggle_bind;
static uint32_t g_ff_hold_bind;
static int g_ff_toggled;
static int g_ff_active;
static int g_ff_combo;

static uint32_t ff_binding_mask(const char *value)
{
    if (!value) return 0;
    if (strcmp(value, "l2+r2") == 0) return FF_BIND_L2 | FF_BIND_R2;
    if (strcmp(value, "l2+l3") == 0) return FF_BIND_L2 | FF_BIND_L3;
    if (strcmp(value, "r2+l3") == 0) return FF_BIND_R2 | FF_BIND_L3;
    if (strcmp(value, "l2") == 0) return FF_BIND_L2;
    if (strcmp(value, "r2") == 0) return FF_BIND_R2;
    if (strcmp(value, "l3") == 0) return FF_BIND_L3;
    return 0;
}

static void apply_fast_forward_options(void)
{
    g_ff_toggle_bind = ff_binding_mask(
        opt_value("seedlessds_fast_forward_toggle", "l2+r2"));
    g_ff_hold_bind = ff_binding_mask(
        opt_value("seedlessds_fast_forward_hold", "none"));
}

static int ff_binding_held(uint32_t mask)
{
    if (!mask) return 0;
    while (mask) {
        int id = (int)__builtin_ctz(mask);
        if (!input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, id)) return 0;
        mask &= mask - 1u;
    }
    return 1;
}

static void set_fast_forward(int enabled)
{
    struct retro_fastforwarding_override ff;
    enabled = enabled != 0;
    if (enabled == g_ff_active) return;
    g_ff_active = enabled;
    if (g_nds) nds_set_fast_forward(g_nds, enabled);
    memset(&ff, 0, sizeof ff);
    ff.ratio = 0.0f;
    ff.fastforward = enabled;
    ff.notification = enabled;
    ff.inhibit_toggle = enabled;
    if (environ_cb)
        environ_cb(RETRO_ENVIRONMENT_SET_FASTFORWARDING_OVERRIDE, &ff);
    if (log_cb)
        log_cb(RETRO_LOG_INFO, CORE_NAME ": fast forward %s\n",
               enabled ? "on" : "off");
}

static void service_fast_forward(void)
{
    int toggle_held, hold_held;
    if (seedless_network_session_active() ||
        (g_ff_toggle_bind == 0 && g_ff_hold_bind == 0)) {
        g_ff_toggled = 0;
        g_ff_combo = 1;
        set_fast_forward(0);
        return;
    }
    toggle_held = ff_binding_held(g_ff_toggle_bind);
    hold_held = ff_binding_held(g_ff_hold_bind);
    if (toggle_held && !g_ff_combo)
        g_ff_toggled = !g_ff_toggled;
    g_ff_combo = toggle_held;
    set_fast_forward(g_ff_toggled || hold_held);
}

static bool RETRO_CALLCONV update_core_options_display(void)
{
    static int last_wireless = -1;
    static int last_lle = -1;
    int wireless_on;
    int lle_on;
    struct retro_core_option_display disp;

    if (!environ_cb)
        return false;

    wireless_on = opt_enabled("seedlessds_local_wireless", 1) ? 1 : 0;
    lle_on = (wireless_on &&
              strcmp(opt_value("seedlessds_local_wireless_lle", "auto"),
                     "enabled") == 0) ? 1 : 0;

    if (wireless_on == last_wireless && lle_on == last_lle)
        return false;

    last_wireless = wireless_on;
    last_lle = lle_on;

    disp.key = "seedlessds_local_wireless_transport";
    disp.visible = wireless_on != 0;
    environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &disp);

    disp.key = "seedlessds_local_wireless_lle";
    disp.visible = wireless_on != 0;
    environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &disp);

    disp.key = "seedlessds_local_wireless_sync";
    disp.visible = lle_on != 0;
    environ_cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &disp);

    return true;
}

static void apply_network_options(void)
{
    const char *sync = opt_value("seedlessds_local_wireless_sync", "adaptive");
    const char *transport =
        opt_value("seedlessds_local_wireless_transport", "auto");
    const char *lle = opt_value("seedlessds_local_wireless_lle", "auto");
    seedless_wireless_sync_mode_t mode = SEEDLESS_WIRELESS_SYNC_ADAPTIVE;
    seedless_wireless_transport_t link = SEEDLESS_WIRELESS_TRANSPORT_AUTO;
    int wm_mode = 0; /* WM_HLE_MODE_AUTO */

    if (strcmp(sync, "lockstep") == 0)
        mode = SEEDLESS_WIRELESS_SYNC_LOCKSTEP;

    if (strcmp(transport, "direct") == 0)
        link = SEEDLESS_WIRELESS_TRANSPORT_DIRECT;
    else if (strcmp(transport, "netplay") == 0)
        link = SEEDLESS_WIRELESS_TRANSPORT_NETPLAY;
    else if (strcmp(transport, "melonds-lan") == 0)
        link = SEEDLESS_WIRELESS_TRANSPORT_MELONDS_LAN;

    if (strcmp(lle, "enabled") == 0)
        wm_mode = 2; /* WM_HLE_MODE_DISABLED (Force LLE) */
    else if (strcmp(lle, "disabled") == 0)
        wm_mode = 1; /* WM_HLE_MODE_ENABLED (Force HLE) */

    seedless_network_set_enabled(opt_enabled("seedlessds_local_wireless", 1));
    seedless_network_set_transport(link);
    seedless_network_set_sync_mode(mode);
    seedless_network_set_internet_enabled(opt_enabled("seedlessds_internet", 0));

    wm_hle_set_mode(wm_mode);
    wm_hle_set_delay_frames(0);
    update_core_options_display();
}

static unsigned opt_unsigned(const char *key, unsigned fallback)
{
    const char *v = opt_value(key, NULL);
    char *end = NULL;
    unsigned long n;

    if (!v)
        return fallback;
    n = strtoul(v, &end, 10);
    if (end == v)
        return fallback;
    return (unsigned)n;
}

/* Scale options are written as `2x`, but a bare number is accepted too. */
static unsigned opt_scale(const char *key, unsigned fallback)
{
    unsigned n = opt_unsigned(key, fallback);

    if (n < 1u || n > 8u)
        return fallback;
    return n;
}

/* Pack DraStic/Seedless config_bits from libretro core options.
 * Layout matches core/src/core/config.c config_unpack_word(). */
static uint64_t build_config_bits(void)
{
    uint64_t bits = 0;
    const char *fs_type = opt_value("seedlessds_frameskip_type", "none");
    const char *latency = opt_value("seedlessds_audio_latency", "low");
    unsigned fs_val = opt_unsigned("seedlessds_frameskip_value", 4);
    unsigned volume = opt_unsigned("seedlessds_audio_volume", 1);
    unsigned threads = opt_unsigned("seedlessds_thread_count", 8);
    unsigned profile = opt_unsigned("seedlessds_button_profile", 0);
    unsigned slot2 = opt_unsigned("seedlessds_slot2", 0);
    unsigned fs_enc;

    if (fs_val > 9)
        fs_val = 9;
    if (volume > 3)
        volume = 3;
    if (threads > 15)
        threads = 15;
    if (profile > 7)
        profile = 7;
    if (slot2 > 15)
        slot2 = 15;

    /* bits 0-3: frameskip value */
    bits |= (uint64_t)fs_val & 0xfull;

    /* bits 5-6: frameskip type encoding
     *   1 → none (type 0), 2 → manual (type 1), 0/3 → auto (type 2) */
    if (strcmp(fs_type, "none") == 0)
        fs_enc = 1;
    else if (strcmp(fs_type, "manual") == 0)
        fs_enc = 2;
    else
        fs_enc = 0;
    bits |= (uint64_t)(fs_enc & 3u) << 5;

    /* bits 8-9: audio latency mode */
    if (strcmp(latency, "medium") == 0)
        bits |= 1ull << 8;
    else if (strcmp(latency, "high") == 0)
        bits |= 2ull << 8;

    /* bits 16-19: software 3D raster thread count */
    bits |= (uint64_t)(threads & 0xfu) << 16;

    /* The 16-bit page layout only exists at 1×; a scaled page is always 32-bit. */
    if (g_scale <= 1u && opt_enabled("seedlessds_screen_16bit", 0))
        bits |= 1ull << 23; /* FRONTEND_CONFIG_SCREENSHOT_SWAP_RB */
    if (opt_enabled("seedlessds_ignore_gamecard_limit", 0))
        bits |= 1ull << 24;
    if (opt_enabled("seedlessds_savestate_extra", 0))
        bits |= 1ull << 25;
    if (opt_enabled("seedlessds_mic_audio_path", 1))
        bits |= 1ull << 26; /* audio_out_enabled */
    if (opt_enabled("seedlessds_cheats", 1))
        bits |= 1ull << 27;
    if (opt_enabled("seedlessds_threaded_3d", 0))
        bits |= 1ull << 28;
    if (opt_enabled("seedlessds_show_fps", 0))
        bits |= 1ull << 30;
    if (opt_enabled("seedlessds_sound", 1))
        bits |= 1ull << 31;

    bits |= (uint64_t)(profile & 7u) << 32;

    if (opt_enabled("seedlessds_fix_main_screen", 0))
        bits |= 1ull << 35;
    if (opt_enabled("seedlessds_auto_trim", 0))
        bits |= 1ull << 36;

    bits |= (uint64_t)(volume & 3u) << 37;

    if (opt_enabled("seedlessds_rtc_system_time", 1))
        bits |= 1ull << 39;
    if (opt_enabled("seedlessds_disable_edge_marking", 0))
        bits |= 1ull << 40;
    if (opt_enabled("seedlessds_hires_3d", 0) || g_scale > 1u)
        bits |= 1ull << 41;
    if (opt_enabled("seedlessds_lua", 0))
        bits |= 1ull << 42;

    bits |= (uint64_t)(slot2 & 0xfu) << 43;

    if (opt_enabled("seedlessds_frameskip_safe", 0))
        bits |= 1ull << 47;
    if (opt_enabled("seedlessds_preload_roms", 0))
        bits |= 1ull << 48;
    if (opt_enabled("seedlessds_raw_sav", 0))
        bits |= 1ull << 50;

    return bits;
}

static void apply_core_options(int runtime)
{
    g_config_bits = build_config_bits();
    if (runtime && g_nds)
        nds_apply_config(g_nds, g_config_bits);
    nds_set_fast_forward(g_nds, 0);
    set_fast_forward(0);
    apply_fast_forward_options();
    g_ff_toggled = 0;
    g_ff_combo = 0;
}

static void check_variables(void)
{
    bool updated = false;

    if (environ_cb &&
        environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) &&
        updated) {
        apply_fast_forward_options();
        apply_core_options(1);
    }
}

static void set_seedless_root(void)
{
    const char *sys = NULL;
    const char *save = NULL;
    char user_sys[4200];

    if (environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &sys) && sys && *sys)
        snprintf(g_system_dir, sizeof g_system_dir, "%s", sys);
    else
        snprintf(g_system_dir, sizeof g_system_dir, ".");

    if (environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &save) && save && *save)
        snprintf(g_save_dir, sizeof g_save_dir, "%s", save);
    else
        snprintf(g_save_dir, sizeof g_save_dir, "%s", g_system_dir);

    /* Core reads {SEEDLESS_ROOT}/User/system/nds_bios_*.bin */
    setenv("SEEDLESS_ROOT", g_system_dir, 1);
    snprintf(user_sys, sizeof user_sys, "%s/User/system", g_system_dir);
    mkdir_p(user_sys);
    mkdir_p(g_save_dir);
    configure_native_cache_dir();

    install_system_file("nds_bios_arm9.bin");
    install_system_file("nds_bios_arm9_replacement.bin");
    install_system_file("nds_bios_arm7.bin");
    install_system_file("nds_bios_arm7_replacement.bin");
    install_system_file("nds_firmware.bin");
    install_system_file("nds_firmware_modified.bin");
}

static void *emu_thread_main(void *arg)
{
    nds_rom_open_t open;
    int loaded;
    (void)arg;

    memset(&open, 0, sizeof open);
    open.path = g_rom_path;
    if (g_dlp_has_boot_rom) {
        open.rom_data = g_dlp_boot_rom;
        open.rom_size = g_dlp_boot_rom_size;
        open.multiboot_param = g_dlp_mb_param;
        open.multiboot_param_size = sizeof(g_dlp_mb_param);
    }
    open.state_slot = -1;
    open.config_bits = g_config_bits;

    g_emu_started = 1;
    loaded = nds_load_rom(g_nds, &open);
    if (!loaded) {
        if (log_cb)
            log_cb(RETRO_LOG_ERROR, CORE_NAME ": nds_load_rom failed\n");
    }
    /* nds_load_rom normally blocks in the scheduler until quit. */
    g_emu_running = 0;
    pthread_mutex_lock(&g_save_ram_mutex);
    g_save_ram_data = NULL;
    g_save_ram_size = 0;
    g_save_ram_ready = 0;
    g_load_finished = 1;
    pthread_cond_broadcast(&g_save_ram_cond);
    pthread_mutex_unlock(&g_save_ram_mutex);
    wake_save_ram_waiters();
    return NULL;
}

/* Frontend button flags expected by Seedless-core input_record remap. */
#define FE_UP (1u << 0)
#define FE_DOWN (1u << 1)
#define FE_LEFT (1u << 2)
#define FE_RIGHT (1u << 3)
#define FE_A (1u << 4)
#define FE_B (1u << 5)
#define FE_X (1u << 6)
#define FE_Y (1u << 7)
#define FE_L (1u << 8)
#define FE_R (1u << 9)
#define FE_START (1u << 10)
#define FE_SELECT (1u << 11)

static uint32_t poll_keys(void)
{
    uint32_t keys = 0;
#define P(id, mask)                                                            \
    do {                                                                       \
        if (input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, id))                     \
            keys |= (mask);                                                    \
    } while (0)

    P(RETRO_DEVICE_ID_JOYPAD_UP, FE_UP);
    P(RETRO_DEVICE_ID_JOYPAD_DOWN, FE_DOWN);
    P(RETRO_DEVICE_ID_JOYPAD_LEFT, FE_LEFT);
    P(RETRO_DEVICE_ID_JOYPAD_RIGHT, FE_RIGHT);
    P(RETRO_DEVICE_ID_JOYPAD_A, FE_A);
    P(RETRO_DEVICE_ID_JOYPAD_B, FE_B);
    P(RETRO_DEVICE_ID_JOYPAD_X, FE_X);
    P(RETRO_DEVICE_ID_JOYPAD_Y, FE_Y);
    P(RETRO_DEVICE_ID_JOYPAD_L, FE_L);
    P(RETRO_DEVICE_ID_JOYPAD_R, FE_R);
    P(RETRO_DEVICE_ID_JOYPAD_START, FE_START);
    P(RETRO_DEVICE_ID_JOYPAD_SELECT, FE_SELECT);
#undef P

    /* The DS has no analog input, so the left stick acts as the D-pad. */
    {
        int16_t ax = input_state_cb(0, RETRO_DEVICE_ANALOG,
                                    RETRO_DEVICE_INDEX_ANALOG_LEFT,
                                    RETRO_DEVICE_ID_ANALOG_X);
        int16_t ay = input_state_cb(0, RETRO_DEVICE_ANALOG,
                                    RETRO_DEVICE_INDEX_ANALOG_LEFT,
                                    RETRO_DEVICE_ID_ANALOG_Y);

        if (ax < -ANALOG_DPAD_DEADZONE)
            keys |= FE_LEFT;
        if (ax > ANALOG_DPAD_DEADZONE)
            keys |= FE_RIGHT;
        if (ay < -ANALOG_DPAD_DEADZONE)
            keys |= FE_UP;
        if (ay > ANALOG_DPAD_DEADZONE)
            keys |= FE_DOWN;
    }

    return keys;
}

static void clamp_stylus(void)
{
    if (g_stylus_x < 0.0f)
        g_stylus_x = 0.0f;
    if (g_stylus_y < 0.0f)
        g_stylus_y = 0.0f;
    if (g_stylus_x > (float)(SEEDLESS_SCREEN_W - 1))
        g_stylus_x = (float)(SEEDLESS_SCREEN_W - 1);
    if (g_stylus_y > (float)(SEEDLESS_SCREEN_H - 1))
        g_stylus_y = (float)(SEEDLESS_SCREEN_H - 1);
}

static void move_stylus_from_stick(unsigned index)
{
    int16_t ax = input_state_cb(0, RETRO_DEVICE_ANALOG, index,
                                RETRO_DEVICE_ID_ANALOG_X);
    int16_t ay = input_state_cb(0, RETRO_DEVICE_ANALOG, index,
                                RETRO_DEVICE_ID_ANALOG_Y);
    float fx, fy, mag;

    if (ax > -STYLUS_DEADZONE && ax < STYLUS_DEADZONE)
        ax = 0;
    if (ay > -STYLUS_DEADZONE && ay < STYLUS_DEADZONE)
        ay = 0;
    if (ax == 0 && ay == 0)
        return;

    g_cursor_from_stick = 1;
    fx = (float)ax / 32767.0f;
    fy = (float)ay / 32767.0f;
    mag = fx * fx + fy * fy;
    if (mag > 1.0f) {
        mag = sqrtf(mag);
        fx /= mag;
        fy /= mag;
    }
    g_stylus_x += fx * STYLUS_SPEED_PX;
    g_stylus_y += fy * STYLUS_SPEED_PX;
    clamp_stylus();
}

static void put_fb_px(uint32_t *fb, unsigned stride, unsigned scale, int x, int y,
                      uint32_t color)
{
    unsigned dx, dy;

    if (x < 0 || y < 0 || x >= SEEDLESS_SCREEN_W || y >= SEEDLESS_FB_H)
        return;
    for (dy = 0; dy < scale; dy++) {
        for (dx = 0; dx < scale; dx++) {
            fb[((size_t)y * scale + dy) * stride + (size_t)x * scale + dx] = color;
        }
    }
}

static void draw_stylus_cursor(uint32_t *fb, int touching, unsigned scale)
{
    unsigned stride = SEEDLESS_SCREEN_W * scale;
    int cx = (int)(g_stylus_x + 0.5f);
    int cy = (int)(g_stylus_y + 0.5f) + SEEDLESS_SCREEN_H;
    uint32_t ink = touching ? 0x00FF4040u : 0x00F0F0F0u;
    uint32_t edge = 0x00101010u;
    int i;

    for (i = -7; i <= 7; i++) {
        put_fb_px(fb, stride, scale, cx + i, cy - 1, edge);
        put_fb_px(fb, stride, scale, cx + i, cy + 1, edge);
        put_fb_px(fb, stride, scale, cx - 1, cy + i, edge);
        put_fb_px(fb, stride, scale, cx + 1, cy + i, edge);
        put_fb_px(fb, stride, scale, cx + i, cy, ink);
        put_fb_px(fb, stride, scale, cx, cy + i, ink);
    }
    put_fb_px(fb, stride, scale, cx, cy,
              touching ? 0x00FFFFFFu : 0x00FF2020u);
}

static void poll_touch(nds_input_t *input)
{
    int16_t px = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
    int16_t py = input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);
    int16_t pressed =
        input_state_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED);
    int16_t mx = input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
    int16_t my = input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y);
    int16_t mbtn =
        input_state_cb(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_LEFT);
    int r3 = input_state_cb(0, RETRO_DEVICE_JOYPAD, 0,
                            RETRO_DEVICE_ID_JOYPAD_R3) != 0;

    input->touch_down = 0;
    input->touch_x = 0;
    input->touch_y = 0;
    g_stylus_touching = 0;

    /* Only the right stick moves the virtual stylus. */
    move_stylus_from_stick(RETRO_DEVICE_INDEX_ANALOG_RIGHT);

    if (pressed) {
        /* Pointer is [-0x7fff, 0x7fff] over the full framebuffer. */
        int x = (int)((px + 0x7fff) * SEEDLESS_SCREEN_W / 0xfffe);
        int y = (int)((py + 0x7fff) * SEEDLESS_FB_H / 0xfffe);
        if (y >= SEEDLESS_SCREEN_H) {
            input->touch_down = 1;
            input->touch_x = x;
            input->touch_y = y - SEEDLESS_SCREEN_H;
            g_cursor_from_stick = 0;
            g_stylus_x = (float)input->touch_x;
            g_stylus_y = (float)input->touch_y;
            g_stylus_touching = 1;
        }
    } else if (mbtn) {
        static int abs_x, abs_y;
        abs_x += mx;
        abs_y += my;
        if (abs_x < 0)
            abs_x = 0;
        if (abs_y < 0)
            abs_y = 0;
        if (abs_x >= SEEDLESS_SCREEN_W)
            abs_x = SEEDLESS_SCREEN_W - 1;
        if (abs_y >= SEEDLESS_FB_H)
            abs_y = SEEDLESS_FB_H - 1;
        if (abs_y >= SEEDLESS_SCREEN_H) {
            input->touch_down = 1;
            input->touch_x = abs_x;
            input->touch_y = abs_y - SEEDLESS_SCREEN_H;
            g_cursor_from_stick = 0;
            g_stylus_x = (float)input->touch_x;
            g_stylus_y = (float)input->touch_y;
            g_stylus_touching = 1;
        }
    } else if (r3) {
        /* R3 = stylus press at the virtual pointer. */
        g_cursor_from_stick = 1;
        input->touch_down = 1;
        input->touch_x = (int)(g_stylus_x + 0.5f);
        input->touch_y = (int)(g_stylus_y + 0.5f);
        g_stylus_touching = 1;
    }
}

static int ensure_frame_buffer(unsigned scale)
{
    size_t pixels = (size_t)SEEDLESS_SCREEN_W * scale * SEEDLESS_FB_H * scale;
    uint32_t *buf;

    if (pixels <= g_frame_pixels)
        return 1;
    buf = realloc(g_frame, pixels * sizeof(uint32_t));
    if (!buf)
        return 0;
    g_frame = buf;
    g_frame_pixels = pixels;
    return 1;
}

static void present_video(void)
{
    const size_t screen_pixels = SEEDLESS_SCREEN_W * SEEDLESS_SCREEN_H;
    unsigned scale = g_scale;
    unsigned width = SEEDLESS_SCREEN_W * scale;
    unsigned height = SEEDLESS_FB_H * scale;
    uint32_t *frame;

    if (!ensure_frame_buffer(scale)) {
        scale = 1;
        width = SEEDLESS_SCREEN_W;
        height = SEEDLESS_FB_H;
    }
    frame = g_frame;
    if (!frame)
        return;

    if (scale > 1u && g_nds &&
        nds_screens_rgba_scale(g_nds, frame,
                               frame + (size_t)width * SEEDLESS_SCREEN_H * scale,
                               scale)) {
        if (g_cursor_from_stick)
            draw_stylus_cursor(frame, g_stylus_touching, scale);
        video_cb(frame, width, height, width * sizeof(uint32_t));
        return;
    }

    /* 1×, or a fallback when the core cannot expose scaled pages (the 16-bit
     * colour path keeps its own layout). */
    if (!nds_screens_rgba(g_nds, frame, frame + screen_pixels)) {
        const void *top = NULL, *bottom = NULL;
        nds_screen_buffers(g_nds, &top, &bottom);
        if (!top || !bottom)
            return;
        memcpy(frame, top, screen_pixels * sizeof *frame);
        memcpy(frame + screen_pixels, bottom, screen_pixels * sizeof *frame);
    }

    if (g_cursor_from_stick)
        draw_stylus_cursor(frame, g_stylus_touching, 1u);

    video_cb(frame, SEEDLESS_SCREEN_W, SEEDLESS_FB_H,
             SEEDLESS_SCREEN_W * sizeof(uint32_t));
}

static void present_audio(void)
{
    size_t capacity = sizeof g_audio_tmp / (2 * sizeof(int16_t));
    size_t n = seedless_audio_read(g_audio_tmp, capacity);
    if (n == 0)
        return;
    seedless_audio_mark_consumed(n);
    /* Fast-forward stays silent instead of queueing hours of compressed audio. */
    if (g_ff_active)
        return;
    if (audio_batch_cb)
        audio_batch_cb(g_audio_tmp, n);
    else if (audio_cb) {
        size_t i;
        for (i = 0; i < n; i++)
            audio_cb(g_audio_tmp[i * 2], g_audio_tmp[i * 2 + 1]);
    }
}

static struct retro_microphone_interface g_mic;
static retro_microphone_t *g_mic_handle;
static int16_t g_mic_buf[2048];

static void open_microphone(void)
{
    struct retro_microphone_params params;

    memset(&g_mic, 0, sizeof g_mic);
    g_mic.interface_version = RETRO_MICROPHONE_INTERFACE_VERSION;
    if (!environ_cb ||
        !environ_cb(RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE, &g_mic))
        return;
    if (g_mic.interface_version < 1 || !g_mic.open_mic)
        return;
    memset(&params, 0, sizeof params);
    params.rate = SEEDLESS_AUDIO_RATE;
    g_mic_handle = g_mic.open_mic(&params);
    if (g_mic_handle && g_mic.set_mic_state)
        g_mic.set_mic_state(g_mic_handle, true);
}

static void close_microphone(void)
{
    if (g_mic_handle && g_mic.close_mic)
        g_mic.close_mic(g_mic_handle);
    g_mic_handle = NULL;
}

static void pump_microphone(void)
{
    int n;

    if (!g_mic_handle || !g_mic.read_mic)
        return;
    n = g_mic.read_mic(g_mic_handle, g_mic_buf,
                       sizeof g_mic_buf / sizeof g_mic_buf[0]);
    if (n > 0)
        seedless_mic_feed(g_mic_buf, (size_t)n);
}

/* ---- libretro API ---- */

void retro_set_environment(retro_environment_t cb)
{
    bool no_content = true;
    struct retro_log_callback logging;
    environ_cb = cb;

    if (cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging))
        log_cb = logging.log;
    else
        log_cb = log_fallback;

    libretro_set_core_options(cb, &g_libretro_supports_option_categories);
    {
        struct retro_core_options_update_display_callback display_cb = {
            update_core_options_display
        };
        cb(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK,
           &display_cb);
    }
    cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &no_content);
}

void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) { audio_cb = cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb)
{
    audio_batch_cb = cb;
}
void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }

void retro_init(void)
{
    seedless_compat_init();
    seedless_audio_reset();
    seedless_mic_reset();
    open_microphone();
    set_seedless_root();
    /* Options are seeded before retro_init, so the resolution is already
     * known when the frontend asks for the AV geometry. */
    g_scale = opt_scale("seedlessds_resolution", 1);
    g_nds = NULL;
    g_emu_running = 0;
    g_emu_started = 0;
}

void retro_deinit(void)
{
    retro_unload_game();
    jit_native_cache_set_root(NULL);
}

unsigned retro_api_version(void) { return RETRO_API_VERSION; }

void retro_get_system_info(struct retro_system_info *info)
{
    memset(info, 0, sizeof(*info));
    info->library_name = CORE_NAME;
    info->library_version = CORE_VERSION;
    info->valid_extensions = "nds|dsi|ids|srl";
    info->need_fullpath = true;
    info->block_extract = false;
}

void retro_get_system_av_info(struct retro_system_av_info *info)
{
    unsigned scale = g_scale ? g_scale : 1u;
    unsigned width = SEEDLESS_SCREEN_W * scale;
    unsigned height = SEEDLESS_FB_H * scale;

    memset(info, 0, sizeof(*info));
    info->geometry.base_width = width;
    info->geometry.base_height = height;
    info->geometry.max_width = width;
    info->geometry.max_height = height;
    info->geometry.aspect_ratio =
        (float)SEEDLESS_SCREEN_W / (float)SEEDLESS_FB_H;
    info->timing.fps = 59.8261;
    /* Report the rate the pacer will actually run at, so a frontend that
     * paces its presentation loop to our timing.fps matches the host panel
     * instead of drifting against it. */
    {
        const char *rate = opt_value("seedlessds_refresh_rate", "0");
        double hz = strtod(rate, NULL);
        if (hz > 1.0)
            info->timing.fps = hz;
    }
    /* The mixer produces 735 stereo frames per emulated video frame.
     * Match the declared audio clock to the selected pacing rate so frontends
     * resample continuously instead of dropping samples as their queue fills. */
    info->timing.sample_rate = (SEEDLESS_AUDIO_RATE / 60.0) * info->timing.fps;
}

void retro_set_controller_port_device(unsigned port, unsigned device)
{
    (void)port;
    (void)device;
}

void retro_reset(void)
{
    if (g_dlp_menu_active) {
        dlp_ui_reset();
        dlp_client_start_scan();
        return;
    }
    if (g_nds)
        nds_reset(g_nds);
}

static void apply_firmware_user(void);

static bool start_nds_session(void)
{
    nds_set_internal_resolution(NULL, g_scale);

#if defined(SEEDLESS_JIT_PROFILE)
    jit_profile_reset();
#endif
    g_nds = nds_create(&g_network_platform, 0, 0);
    if (!g_nds) {
        if (log_cb)
            log_cb(RETRO_LOG_ERROR, CORE_NAME ": nds_create failed\n");
        return false;
    }

    nds_control_set_unpaced(getenv("SEEDLESS_UNPACED") != NULL &&
        strcmp(getenv("SEEDLESS_UNPACED"), "1") == 0);

    recon_present_set_mode(RECON_PRESENT_PREDICATE | RECON_PRESENT_NO_UPLOAD);
    seedless_audio_reset();
    nds_apply_config(g_nds, g_config_bits);
    {
        const char *rate = opt_value("seedlessds_refresh_rate", "0");
        double hz = strtod(rate, NULL);
        if (hz > 1.0)
            nds_set_pacer_rate(g_nds, hz);
    }
    apply_firmware_user();
    g_stylus_x = (float)(SEEDLESS_SCREEN_W / 2);
    g_stylus_y = (float)(SEEDLESS_SCREEN_H / 2);
    g_stylus_touching = 0;

#ifdef SEEDLESS_GLES_COMPUTE
    compute_profile_reset();
    const char *renderer = opt_value("seedlessds_renderer", "software");
    if (!strcmp(renderer, "compute") || !strcmp(renderer, "verify"))
        compute_start(!strcmp(renderer, "verify"));
#endif
    g_emu_running = 1;
    g_emu_started = 0;
    pthread_mutex_lock(&g_save_ram_mutex);
    g_save_ram_data = NULL;
    g_save_ram_size = 0;
    g_save_ram_ready = 0;
    g_frontend_started = 0;
    g_load_finished = 0;
    pthread_mutex_unlock(&g_save_ram_mutex);
    if (pthread_create(&g_emu_thread, NULL, emu_thread_main, NULL) != 0) {
#ifdef SEEDLESS_GLES_COMPUTE
        compute_stop();
#endif
        nds_destroy(g_nds);
        g_nds = NULL;
        g_emu_running = 0;
        return false;
    }

    while (g_emu_running && !g_emu_started)
        sched_yield();

    if (!wait_for_save_ram_ready()) {
        retro_unload_game();
        return false;
    }
    return g_emu_running != 0;
}

static uint64_t dlp_power_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u);
}

static int dlp_read_trimmed(const char *path, char *out, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                     out[n - 1] == ' ' || out[n - 1] == '\t'))
        n--;
    out[n] = '\0';
    return n > 0;
}

/* libretro's device-power call is still experimental and ClamOS's frontend
 * does not implement it, so fall back to the standard Linux power_supply
 * interface. The result is cached because this runs every frame. */
static void dlp_fill_power(dlp_ui_input_t *ui_in)
{
    struct retro_device_power power;
    memset(&power, 0, sizeof power);
    if (environ_cb &&
        environ_cb(RETRO_ENVIRONMENT_GET_DEVICE_POWER, &power) &&
        power.state != RETRO_POWERSTATE_UNKNOWN) {
        ui_in->power_valid = 1;
        ui_in->power_percent = power.percent;
        ui_in->power_charging = power.state == RETRO_POWERSTATE_CHARGING;
        return;
    }

    static uint64_t cached_ms;
    static int cached_valid, cached_percent, cached_charging;
    uint64_t now = dlp_power_now_ms();
    if (cached_ms != 0 && now < cached_ms + 2000u) {
        ui_in->power_valid = cached_valid;
        ui_in->power_percent = cached_percent;
        ui_in->power_charging = cached_charging;
        return;
    }
    cached_ms = now;
    cached_valid = 0;
    cached_percent = -1;
    cached_charging = 0;

    DIR *dir = opendir("/sys/class/power_supply");
    if (dir) {
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            char path[512], type[32], capacity[32], status[64], online[16];
            if (ent->d_name[0] == '.')
                continue;
            snprintf(path, sizeof path, "/sys/class/power_supply/%s/type",
                     ent->d_name);
            if (!dlp_read_trimmed(path, type, sizeof type) ||
                strcmp(type, "Battery") != 0)
                continue;
            snprintf(path, sizeof path, "/sys/class/power_supply/%s/capacity",
                     ent->d_name);
            if (!dlp_read_trimmed(path, capacity, sizeof capacity))
                continue;
            int percent = atoi(capacity);
            if (percent < 0)
                percent = 0;
            if (percent > 100)
                percent = 100;
            int charging = 0;
            snprintf(path, sizeof path, "/sys/class/power_supply/%s/status",
                     ent->d_name);
            if (dlp_read_trimmed(path, status, sizeof status) &&
                strcmp(status, "Charging") == 0)
                charging = 1;
            if (!charging) {
                snprintf(path, sizeof path, "/sys/class/power_supply/%s/online",
                         ent->d_name);
                if (dlp_read_trimmed(path, online, sizeof online) &&
                    atoi(online) > 0)
                    charging = 1;
            }
            cached_valid = 1;
            cached_percent = percent;
            cached_charging = charging;
            break;
        }
        closedir(dir);
    }

    ui_in->power_valid = cached_valid;
    ui_in->power_percent = cached_percent;
    ui_in->power_charging = cached_charging;
}

static void dlp_ui_quit(void *user)
{
    (void)user;
    if (environ_cb)
        environ_cb(RETRO_ENVIRONMENT_SHUTDOWN, NULL);
}

void retro_run(void)
{
    nds_input_t input;
    uint64_t profile_start = 0;
    uint64_t run_start_ns = 0;
    uint64_t wait_start_ns = 0;
    uint32_t flip_us = 0, video_us = 0, audio_us = 0;
    int net_active;
    static uint64_t pace_last_run_end_ns;
    static uint64_t pace_window_start_ns;
    static uint64_t pace_frames;
    static uint64_t pace_run_total_us, pace_run_max_us;
    static uint64_t pace_gap_total_us, pace_gap_max_us;
    static uint64_t pace_flip_total_us, pace_flip_max_us;
    static uint64_t pace_video_total_us, pace_audio_total_us;

    pthread_mutex_lock(&g_save_ram_mutex);
    g_frontend_started = 1;
    pthread_cond_broadcast(&g_save_ram_cond);
    pthread_mutex_unlock(&g_save_ram_mutex);

    if (g_dlp_menu_active) {
        dlp_ui_input_t ui_in;
        check_variables();
        apply_network_options();
        seedless_network_pump();

        input_poll_cb();
        memset(&input, 0, sizeof input);
        input.keys = poll_keys();
        poll_touch(&input);
        dlp_client_tick();

        if (ensure_frame_buffer(1u)) {
            const size_t screen_pixels = SEEDLESS_SCREEN_W * SEEDLESS_SCREEN_H;
            memset(&ui_in, 0, sizeof ui_in);
            ui_in.buttons = input.keys;
            ui_in.touch_down = input.touch_down;
            ui_in.touch_x = input.touch_x;
            ui_in.touch_y = input.touch_y;
            ui_in.quit = dlp_ui_quit;
            dlp_fill_power(&ui_in);
            dlp_ui_update_and_render(&ui_in, g_frame, g_frame + screen_pixels);
            if (g_cursor_from_stick)
                draw_stylus_cursor(g_frame, g_stylus_touching, 1u);
            video_cb(g_frame, SEEDLESS_SCREEN_W, SEEDLESS_FB_H,
                     SEEDLESS_SCREEN_W * sizeof(uint32_t));
        }
        if (audio_batch_cb) {
            memset(g_audio_tmp, 0, 546 * 2 * sizeof(int16_t));
            audio_batch_cb(g_audio_tmp, 546);
        }
        if (dlp_client_take_boot_image(&g_dlp_boot_rom, &g_dlp_boot_rom_size,
                                       g_dlp_mb_param)) {
            g_dlp_has_boot_rom = 1;
            snprintf(g_rom_path, sizeof g_rom_path, "DownloadPlay");
            if (start_nds_session()) {
                g_dlp_menu_active = 0;
                if (log_cb)
                    log_cb(RETRO_LOG_INFO, CORE_NAME ": booted Download Play (%zu bytes)\n",
                           g_dlp_boot_rom_size);
            } else {
                g_dlp_has_boot_rom = 0;
                dlp_client_start_scan();
            }
        }
        return;
    }

    if (!g_nds || !g_emu_running)
        return;

    net_active = seedless_network_session_active();
    if (net_active || g_pace_profile_enabled)
        run_start_ns = pace_profile_now_ns();

    check_variables();
    apply_network_options();
    seedless_network_pump();

    input_poll_cb();
    service_fast_forward();
    memset(&input, 0, sizeof input);
    input.keys = poll_keys();
    input.keys_mask = 0;
    poll_touch(&input);
    nds_input_set(g_nds, &input);

    /* Queue ready samples before the 3D flip wait can hold them back. */
    present_audio();

    /* Bounded wait: never block RetroArch's menu / input forever if the
     * emu thread stalls before producing a flip. */
    if (net_active || g_pace_profile_enabled)
        profile_start = pace_profile_now_ns();
    wait_start_ns = (net_active || g_pace_profile_enabled) ?
        profile_start : pace_profile_now_ns();
    for (;;) {
        uint64_t waited_ns;
        uint64_t budget_ns;
        if (recon_present_seen != recon_present_flips) {
            nds_wait_screen(g_nds);
            break;
        }
        /* MP reply waits can hold the emulation thread at a radio boundary.
         * Continue servicing libretro's packet callbacks on this frontend
         * thread tightly so exchanges are not delayed by timer slack. */
        seedless_network_pump();
        waited_ns = pace_profile_now_ns() - wait_start_ns;
        budget_ns = seedless_network_is_waiting() ?
            260000000ull : 32000000ull;
        if (waited_ns >= budget_ns)
            break;
        if (seedless_network_has_pending_tx())
            continue;
        usleep((net_active || seedless_network_is_waiting()) ? 50u : 200u);
    }
    seedless_network_pump();
    if (net_active || g_pace_profile_enabled) {
        flip_us = pace_profile_elapsed_us(profile_start);
        if (g_pace_profile_enabled)
            g_pace_flip_us = flip_us;
    }

    if (net_active || g_pace_profile_enabled)
        profile_start = pace_profile_now_ns();
    present_video();
    if (net_active || g_pace_profile_enabled) {
        video_us = pace_profile_elapsed_us(profile_start);
        if (g_pace_profile_enabled)
            g_pace_video_us = video_us;
    }
    seedless_network_pump();

    if (net_active || g_pace_profile_enabled)
        profile_start = pace_profile_now_ns();
    present_audio();
    if (net_active || g_pace_profile_enabled) {
        audio_us = pace_profile_elapsed_us(profile_start);
        if (g_pace_profile_enabled)
            g_pace_audio_us = audio_us;
    }

    seedless_network_pump();

    pump_microphone();
    seedless_mic_service();

    if (net_active && run_start_ns) {
        uint64_t run_end_ns = pace_profile_now_ns();
        uint64_t run_us = run_end_ns >= run_start_ns ?
            (run_end_ns - run_start_ns) / 1000ull : 0;
        uint64_t gap_us = (pace_last_run_end_ns &&
                           run_start_ns >= pace_last_run_end_ns) ?
            (run_start_ns - pace_last_run_end_ns) / 1000ull : 0;
        if (pace_window_start_ns == 0)
            pace_window_start_ns = run_start_ns;
        if (pace_last_run_end_ns) {
            pace_gap_total_us += gap_us;
            if (gap_us > pace_gap_max_us)
                pace_gap_max_us = gap_us;
        }
        pace_frames++;
        pace_run_total_us += run_us;
        if (run_us > pace_run_max_us)
            pace_run_max_us = run_us;
        pace_flip_total_us += flip_us;
        if (flip_us > pace_flip_max_us)
            pace_flip_max_us = flip_us;
        pace_video_total_us += video_us;
        pace_audio_total_us += audio_us;
        pace_last_run_end_ns = run_end_ns;
        if (run_end_ns - pace_window_start_ns >= 2000000000ull && pace_frames) {
            double window_s =
                (double)(run_end_ns - pace_window_start_ns) / 1000000000.0;
            double fps = window_s > 0.0 ? (double)pace_frames / window_s : 0.0;
            char pace_msg[256];
            snprintf(pace_msg, sizeof(pace_msg),
                "SeedlessDS: pace stats fps=%.1f run(avg=%lluus max=%lluus) gap(avg=%lluus max=%lluus) flip(avg=%lluus max=%lluus) video(avg=%lluus) audio(avg=%lluus)",
                fps,
                (unsigned long long)(pace_run_total_us / pace_frames),
                (unsigned long long)pace_run_max_us,
                (unsigned long long)(pace_gap_total_us / pace_frames),
                (unsigned long long)pace_gap_max_us,
                (unsigned long long)(pace_flip_total_us / pace_frames),
                (unsigned long long)pace_flip_max_us,
                (unsigned long long)(pace_video_total_us / pace_frames),
                (unsigned long long)(pace_audio_total_us / pace_frames));
            fprintf(stderr, "[SeedlessDS INFO] %s\n", pace_msg);
            fflush(stderr);
            if (log_cb)
                log_cb(RETRO_LOG_INFO, "%s\n", pace_msg);
            pace_window_start_ns = run_end_ns;
            pace_frames = 0;
            pace_run_total_us = pace_run_max_us = 0;
            pace_gap_total_us = pace_gap_max_us = 0;
            pace_flip_total_us = pace_flip_max_us = 0;
            pace_video_total_us = pace_audio_total_us = 0;
        }
    } else {
        pace_last_run_end_ns = 0;
        pace_window_start_ns = 0;
        pace_frames = 0;
        pace_run_total_us = pace_run_max_us = 0;
        pace_gap_total_us = pace_gap_max_us = 0;
        pace_flip_total_us = pace_flip_max_us = 0;
        pace_video_total_us = pace_audio_total_us = 0;
    }
}

size_t retro_serialize_size(void)
{
    /* Slot-file based; expose a fixed upper bound for frontends. */
    return 8 * 1024 * 1024;
}

/* The core saves through DraStic's own slot machinery, asynchronously, under
 * {SEEDLESS_ROOT}/User/savestates/<rom name>_0.dss. The libretro entry points
 * must therefore wait for that file instead of looking for a made-up path. */
static void state_file_path(char *path, size_t size)
{
    char name[1024];
    const char *base = strrchr(g_rom_path, '/');
    size_t n;

    base = base ? base + 1 : g_rom_path;
    snprintf(name, sizeof name, "%s", base);
    n = strlen(name);
    if (n > 4 && strcasecmp(name + n - 4, ".nds") == 0)
        name[n - 4] = '\0';
    snprintf(path, size, "%s/User/savestates/%s_0.dss", g_system_dir, name);
}

static void state_dir_path(char *path, size_t size)
{
    snprintf(path, size, "%s/User/savestates", g_system_dir);
}

bool retro_serialize(void *data, size_t size)
{
    char path[4096];
    char dir[4096];
    FILE *f;
    size_t n;
    int waited;

    if (!g_nds || size < 16)
        return false;

    state_file_path(path, sizeof path);
    state_dir_path(dir, sizeof dir);
    mkdir_p(dir);
    /* Remove the previous slot so a failed or slow save is never mistaken for
     * this one. The compositor also removes its snapshot before asking. */
    unlink(path);
    nds_state_save(g_nds, 0);

    /* The slot file is produced by the core's frame thread and then written
     * by its own save thread. Wait for both: reading while the writer is still
     * running leaves the frontend free to destroy the machine under it, and
     * the save is what a suspend exits on. */
    for (waited = 0; waited < 1000; waited++) {
        usleep(10000);
        if (nds_state_saving(g_nds) != 0)
            continue;
        f = fopen(path, "rb");
        if (!f)
            continue;
        fseek(f, 0, SEEK_END);
        if (ftell(f) <= 0) {
            fclose(f);
            continue;
        }
        fseek(f, 0, SEEK_SET);
        n = fread(data, 1, size, f);
        fclose(f);
        if (n > 0) {
            log_cb(RETRO_LOG_INFO, CORE_NAME ": saved %zu bytes of state\n", n);
            return true;
        }
    }
    log_cb(RETRO_LOG_ERROR, CORE_NAME ": state file did not appear at %s\n", path);
    return false;
}

bool retro_unserialize(const void *data, size_t size)
{
    char path[4096];
    char dir[4096];
    FILE *f;
    int waited;

    if (!g_nds || !data || size == 0)
        return false;

    state_file_path(path, sizeof path);
    state_dir_path(dir, sizeof dir);
    mkdir_p(dir);
    f = fopen(path, "wb");
    if (!f)
        return false;
    if (fwrite(data, 1, size, f) != size) {
        fclose(f);
        return false;
    }
    fclose(f);
    nds_state_load(g_nds, 0);
    /* The core is still behind the pre-run save import gate; an explicit
     * state restore is itself evidence that the frontend finished SRAM import. */
    wake_save_ram_waiters();
    /* The emulation thread applies the request. Do not tell the frontend the
     * load is done until it has, so the window can stay hidden (and the
     * resume card on screen) while the state is decompressed and the machine
     * jumps to it. A timeout keeps a broken state from hanging startup. */
    for (waited = 0; waited < 1000; waited++) {
        if (*(volatile uint8_t *)&FRONTEND->state_load_request == 0)
            break;
        usleep(10000);
    }
    log_cb(RETRO_LOG_INFO, CORE_NAME ": loaded %zu bytes of state\n", size);
    return true;
}

void retro_cheat_reset(void)
{
    /* Custom cheat list is managed by the core; disable all entries. */
    int i, n;
    if (!g_nds)
        return;
    n = nds_cheat_custom_count(g_nds);
    for (i = 0; i < n; i++)
        nds_cheat_set_custom_enabled(g_nds, i, 0);
    nds_cheat_update(g_nds, 0);
}

void retro_cheat_set(unsigned index, bool enabled, const char *code)
{
    (void)index;
    (void)enabled;
    (void)code;
    /* Action Replay / CodeBreaker text parsing can be added later. */
}

/* Rebuild the emulated DS user settings from the libretro frontend profile
 * before boot. */
static void apply_firmware_user(void)
{
    frontend_t *g = FRONTEND;
    const char *name = NULL;
    const char *color = getenv("CLAM_NDS_FAVORITE_COLOR");
    const char *month = getenv("CLAM_NDS_BIRTHDAY_MONTH");
    const char *day = getenv("CLAM_NDS_BIRTHDAY_DAY");
    const char *region = getenv("CLAM_NDS_REGION");

    /* GET_USERNAME is the standard libretro profile source for every
     * frontend, including ClamOS's system username. */
    const char *frontend_name = NULL;
    if (environ_cb != NULL &&
        environ_cb(RETRO_ENVIRONMENT_GET_USERNAME, &frontend_name) &&
        frontend_name != NULL && frontend_name[0] != '\0')
        name = frontend_name;
    if (name == NULL || name[0] == '\0')
        name = "SeedlessDS";

    /* The DS firmware has no separate region field: the region picks the
     * system language stored in the user settings, which is what the
     * firmware's settings menu reads back. */
    static const uint32_t region_language[6] = {
        0, /* Japan: Japanese */
        1, /* USA: English */
        1, /* Europe: English */
        1, /* Australia: English */
        6, /* China: Chinese */
        7, /* Korea: Korean */
    };

    if (region != NULL) {
        long value = strtol(region, NULL, 10);
        if (value >= 0 && value < 6)
            g->config[0] = region_language[value];
    }

    if (name != NULL) {
        const unsigned char *p = (const unsigned char *)name;
        size_t units = 0;

        memset(g->nickname, 0, sizeof g->nickname);
        while (*p != 0 && units < FRONTEND_NICKNAME_CHARS) {
            uint32_t codepoint;
            int extra;

            if (*p < 0x80) {
                codepoint = *p;
                extra = 0;
            } else if ((*p & 0xe0) == 0xc0) {
                codepoint = *p & 0x1f;
                extra = 1;
            } else if ((*p & 0xf0) == 0xe0) {
                codepoint = *p & 0x0f;
                extra = 2;
            } else if ((*p & 0xf8) == 0xf0) {
                codepoint = *p & 0x07;
                extra = 3;
            } else {
                p++;
                continue;
            }
            p++;
            while (extra-- > 0) {
                if ((*p & 0xc0) != 0x80) {
                    codepoint = 0xfffd;
                    break;
                }
                codepoint = (codepoint << 6) | (*p & 0x3f);
                p++;
            }
            if (codepoint >= 0x10000u) {
                if (units + 2 > FRONTEND_NICKNAME_CHARS)
                    break;
                codepoint -= 0x10000u;
                g->nickname[units++] = (uint16_t)(0xd800u + (codepoint >> 10));
                g->nickname[units++] = (uint16_t)(0xdc00u + (codepoint & 0x3ffu));
            } else {
                g->nickname[units++] = (uint16_t)codepoint;
            }
        }
    }

    if (color != NULL) {
        long value = strtol(color, NULL, 10);
        if (value >= 0 && value <= 15)
            g->config[1] = (uint32_t)value;
    }

    /* The DS stores the month 0..=11 and the day 1..=31 in the two words
     * after the favourite colour. A month of 0 means the birthday is unset;
     * leave the core's default in place then. */
    if (month != NULL && day != NULL) {
        long m = strtol(month, NULL, 10);
        long d = strtol(day, NULL, 10);
        if (m >= 1 && m <= 12)
            g->config[2] = (uint32_t)(m - 1);
        if (d >= 0 && d <= 31)
            g->config[3] = (uint32_t)d;
    }
}

bool retro_load_game(const struct retro_game_info *info)
{
    enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
    struct retro_input_descriptor desc[] = {
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "A"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "B"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "X"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Y"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Select"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "Up"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "Down"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "Left"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "L"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "R"},
        {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3,
         "Virtual stylus touch"},
        {0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT,
         RETRO_DEVICE_ID_ANALOG_X, "Virtual stylus X"},
        {0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT,
         RETRO_DEVICE_ID_ANALOG_Y, "Virtual stylus Y"},
        {0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,
         RETRO_DEVICE_ID_ANALOG_X, "D-pad X"},
        {0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,
         RETRO_DEVICE_ID_ANALOG_Y, "D-pad Y"},
        {0, 0, 0, 0, NULL},
    };

#if !defined(__aarch64__) && !defined(__arm64__)
    if (log_cb)
        log_cb(RETRO_LOG_ERROR,
               CORE_NAME ": SeedlessDS-Core JIT requires AArch64\n");
    return false;
#endif

    environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt);
    environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, desc);
    set_seedless_root();
    g_pace_profile_enabled = getenv("SEEDLESS_PACE_PROFILE") != NULL &&
        strcmp(getenv("SEEDLESS_PACE_PROFILE"), "1") == 0;
    g_pace_flip_us = g_pace_video_us = g_pace_audio_us = 0;
    g_scale = opt_scale("seedlessds_resolution", 1);
    apply_core_options(0);
    apply_network_options();
    seedless_network_platform_init(&g_network_platform, environ_cb);
    wifi_hle_set_experiments(seedless_network_load_experiments(g_system_dir));

    if (!info || !info->path || !info->path[0]) {
        g_rom_path[0] = '\0';
        g_dlp_has_boot_rom = 0;
        g_dlp_menu_active = 1;
        g_stylus_x = (float)(SEEDLESS_SCREEN_W / 2);
        g_stylus_y = (float)(SEEDLESS_SCREEN_H / 2);
        g_stylus_touching = 0;
        seedless_network_set_content(NULL);
        dlp_ui_reset();
        apply_firmware_user();
        {
            size_t nick_len = 0;
            while (nick_len < FRONTEND_NICKNAME_CHARS &&
                   FRONTEND->nickname[nick_len] != 0)
                nick_len++;
            dlp_client_init(&g_network_platform, FRONTEND->nickname, nick_len,
                            (uint8_t)(FRONTEND->config[1] & 0x0Fu));
        }
        dlp_client_start_scan();
        if (log_cb)
            log_cb(RETRO_LOG_INFO, CORE_NAME ": launched contentless (Download Play menu)\n");
        return true;
    }

    g_dlp_menu_active = 0;
    g_dlp_has_boot_rom = 0;
    snprintf(g_rom_path, sizeof g_rom_path, "%s", info->path);
    seedless_network_set_content(info->path);

    if (!start_nds_session())
        return false;

    if (log_cb)
        log_cb(RETRO_LOG_INFO, CORE_NAME ": loaded %s (%s)\n", g_rom_path,
               nds_version_string());
    return true;
}

bool retro_load_game_special(unsigned game_type,
                             const struct retro_game_info *info,
                             size_t num_info)
{
    (void)game_type;
    (void)info;
    (void)num_info;
    return false;
}

void retro_unload_game(void)
{
    g_dlp_menu_active = 0;
    g_dlp_has_boot_rom = 0;
    dlp_client_reset();
    seedless_network_set_enabled(0);
    seedless_network_set_transport(0);
    seedless_network_set_internet_enabled(0);
    close_microphone();
    seedless_mic_reset();
    set_fast_forward(0);
    g_ff_toggled = 0;
    g_ff_combo = 0;
    if (!g_nds) {
        pthread_mutex_lock(&g_save_ram_mutex);
        g_save_ram_data = NULL;
        g_save_ram_size = 0;
        g_save_ram_ready = 0;
        pthread_mutex_unlock(&g_save_ram_mutex);
        return;
    }

    wake_save_ram_waiters();
    nds_quit(g_nds);
    /* Unblock a waiter stuck in nds_wait_screen. */
    nds_signal_screen(g_nds);
    if (g_emu_running || g_emu_started)
        pthread_join(g_emu_thread, NULL);
    seedless_network_shutdown();
#if defined(SEEDLESS_JIT_PROFILE)
    report_jit_profile();
#endif
    nds_destroy(g_nds);
#if defined(SEEDLESS_COMPUTE_PROFILE) && defined(SEEDLESS_GLES_COMPUTE)
    report_compute_profile();
#endif
#ifdef SEEDLESS_GLES_COMPUTE
    compute_stop();
#endif
    g_nds = NULL;
    g_emu_running = 0;
    g_emu_started = 0;
    seedless_audio_reset();
    pthread_mutex_lock(&g_save_ram_mutex);
    g_save_ram_data = NULL;
    g_save_ram_size = 0;
    g_save_ram_ready = 0;
    pthread_mutex_unlock(&g_save_ram_mutex);
}

unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }

void *retro_get_memory_data(unsigned id)
{
    if (!g_nds)
        return NULL;
    if (id == RETRO_MEMORY_SYSTEM_RAM)
        return nds_main_ram(g_nds);
    if (id == RETRO_MEMORY_SAVE_RAM) {
        void *data;
        pthread_mutex_lock(&g_save_ram_mutex);
        data = g_save_ram_ready && !g_load_finished ? g_save_ram_data : NULL;
        pthread_mutex_unlock(&g_save_ram_mutex);
        return data;
    }
    return NULL;
}

size_t retro_get_memory_size(unsigned id)
{
    if (!g_nds)
        return 0;
    if (id == RETRO_MEMORY_SYSTEM_RAM)
        return 4u * 1024u * 1024u;
    if (id == RETRO_MEMORY_SAVE_RAM) {
        size_t size;
        pthread_mutex_lock(&g_save_ram_mutex);
        size = g_save_ram_ready && !g_load_finished ? g_save_ram_size : 0;
        pthread_mutex_unlock(&g_save_ram_mutex);
        return size;
    }
    return 0;
}
