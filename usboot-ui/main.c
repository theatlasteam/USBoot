#define _GNU_SOURCE
#include "lvgl.h"
#include "liveboot.h"
#include "pc_stream.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/fb.h>
#include <linux/reboot.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Custom Roboto fonts (with Montserrat fallback for LV_SYMBOL_* icons) */
LV_FONT_DECLARE(roboto_22);
LV_FONT_DECLARE(roboto_28);
LV_FONT_DECLARE(roboto_40);
LV_FONT_DECLARE(roboto_mono_20);

/* Material 3 Expressive (M3E) Dark Theme Palette — Seed: LineageOS Teal (#167C80) */
#define COL_BG               0x0E1514
#define COL_SURFACE_LOW      0x161D1D
#define COL_SURFACE          0x1B2322
#define COL_SURFACE_HIGH     0x252D2C
#define COL_SURFACE_HIGHEST  0x303837
#define COL_PRIMARY          0x4DDADA
#define COL_ON_PRIMARY       0x003737
#define COL_PRIMARY_CONT     0x004F50
#define COL_ON_PRIMARY_CONT  0x9CF1F0
#define COL_SECONDARY        0x6DD58C
#define COL_SECONDARY_CONT   0x324B4B
#define COL_ON_SEC_CONT      0xCCE8E7
#define COL_TERTIARY         0xB3C8E8
#define COL_TERTIARY_CONT    0x334863
#define COL_ERROR            0xFFB4AB
#define COL_ERROR_CONT       0x93000A
#define COL_ON_ERROR_CONT    0xFFDAD6
#define COL_TEXT_HIGH        0xDDE4E3
#define COL_TEXT_MED         0xBEC9C8
#define COL_TEXT_DARK        0x003737
#define COL_BORDER           0x3F4948
#define COL_BTN_OFF          0x252D2C

/* ==================== High-FPS Dirty-Band Atomic Framebuffer Driver ==================== */

typedef struct {
    int fbfd;
    struct fb_var_screeninfo vinfo;
    struct fb_fix_screeninfo finfo;
    uint8_t *fb_mem;
    uint8_t *shadow;
    uint8_t *draw_buf;
    uint32_t w;
    uint32_t h;
    uint32_t px_size;
    uint32_t row_bytes;
    int double_buf;
    int cur_page;
    int first_frame;
    int32_t dirty_y1;
    int32_t dirty_y2;
    int32_t prev_y1;
    int32_t prev_y2;
} fast_fb_t;

static fast_fb_t g_fb;

static void fast_fb_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *color_p) {
    if (!g_fb.fb_mem || !g_fb.shadow) {
        lv_display_flush_ready(disp);
        return;
    }

    int32_t x1 = area->x1 < 0 ? 0 : area->x1;
    int32_t y1 = area->y1 < 0 ? 0 : area->y1;
    int32_t x2 = area->x2 >= (int32_t)g_fb.w ? (int32_t)g_fb.w - 1 : area->x2;
    int32_t y2 = area->y2 >= (int32_t)g_fb.h ? (int32_t)g_fb.h - 1 : area->y2;

    if (x1 <= x2 && y1 <= y2) {
        int32_t area_w = lv_area_get_width(area);
        size_t copy_bytes = (size_t)(x2 - x1 + 1) * g_fb.px_size;
        size_t src_stride = (size_t)area_w * g_fb.px_size;
        uint8_t *src = color_p + (size_t)(y1 - area->y1) * src_stride + (size_t)(x1 - area->x1) * g_fb.px_size;
        uint8_t *dst = g_fb.shadow + (size_t)y1 * g_fb.row_bytes + (size_t)x1 * g_fb.px_size;

        for (int32_t y = y1; y <= y2; y++) {
            memcpy(dst, src, copy_bytes);
            src += src_stride;
            dst += g_fb.row_bytes;
        }
        if (y1 < g_fb.dirty_y1) g_fb.dirty_y1 = y1;
        if (y2 > g_fb.dirty_y2) g_fb.dirty_y2 = y2;
    }

    /* Commit only the dirty scanline band to hardware panel once per frame */
    if (lv_display_flush_is_last(disp)) {
        if (g_fb.dirty_y1 <= g_fb.dirty_y2) {
            int next_page = g_fb.double_buf ? (1 - g_fb.cur_page) : 0;
            uint32_t y_off = (uint32_t)next_page * g_fb.h;
            uint8_t *page_ptr = g_fb.fb_mem + (size_t)y_off * g_fb.finfo.line_length;

            int32_t cy1 = g_fb.dirty_y1;
            int32_t cy2 = g_fb.dirty_y2;
            if (g_fb.first_frame) {
                cy1 = 0;
                cy2 = (int32_t)g_fb.h - 1;
            } else if (g_fb.double_buf && g_fb.prev_y1 <= g_fb.prev_y2) {
                if (g_fb.prev_y1 < cy1) cy1 = g_fb.prev_y1;
                if (g_fb.prev_y2 > cy2) cy2 = g_fb.prev_y2;
            }

            if (g_fb.finfo.line_length == g_fb.row_bytes) {
                size_t band_off = (size_t)cy1 * g_fb.row_bytes;
                size_t band_len = (size_t)(cy2 - cy1 + 1) * g_fb.row_bytes;
                memcpy(page_ptr + band_off, g_fb.shadow + band_off, band_len);
            } else {
                for (int32_t y = cy1; y <= cy2; y++) {
                    memcpy(page_ptr + (size_t)y * g_fb.finfo.line_length,
                           g_fb.shadow + (size_t)y * g_fb.row_bytes,
                           g_fb.row_bytes);
                }
            }

            g_fb.vinfo.xoffset = 0;
            g_fb.vinfo.yoffset = y_off;
            if (g_fb.first_frame || ioctl(g_fb.fbfd, FBIOPAN_DISPLAY, &g_fb.vinfo) < 0) {
                g_fb.vinfo.activate |= FB_ACTIVATE_NOW | FB_ACTIVATE_FORCE;
                ioctl(g_fb.fbfd, FBIOPUT_VSCREENINFO, &g_fb.vinfo);
                ioctl(g_fb.fbfd, FBIOPAN_DISPLAY, &g_fb.vinfo);
            }
            g_fb.cur_page = next_page;
            g_fb.prev_y1 = g_fb.dirty_y1;
            g_fb.prev_y2 = g_fb.dirty_y2;
            g_fb.first_frame = 0;
        }
        g_fb.dirty_y1 = (int32_t)g_fb.h;
        g_fb.dirty_y2 = -1;
    }

    lv_display_flush_ready(disp);
}

static lv_display_t *fast_fb_create(const char *path) {
    memset(&g_fb, 0, sizeof(g_fb));
    g_fb.fbfd = open(path, O_RDWR);
    if (g_fb.fbfd < 0) return NULL;

    ioctl(g_fb.fbfd, FBIOBLANK, FB_BLANK_UNBLANK);
    if (ioctl(g_fb.fbfd, FBIOGET_FSCREENINFO, &g_fb.finfo) < 0 ||
        ioctl(g_fb.fbfd, FBIOGET_VSCREENINFO, &g_fb.vinfo) < 0) {
        close(g_fb.fbfd);
        g_fb.fbfd = -1;
        return NULL;
    }

    g_fb.w = g_fb.vinfo.xres;
    g_fb.h = g_fb.vinfo.yres;
    g_fb.px_size = g_fb.vinfo.bits_per_pixel / 8;
    if (g_fb.px_size < 2) g_fb.px_size = 4;
    g_fb.row_bytes = g_fb.w * g_fb.px_size;

    g_fb.fb_mem = (uint8_t *)mmap(NULL, g_fb.finfo.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb.fbfd, 0);
    if (g_fb.fb_mem == MAP_FAILED) {
        g_fb.fb_mem = NULL;
        close(g_fb.fbfd);
        g_fb.fbfd = -1;
        return NULL;
    }

    size_t frame_bytes = (size_t)g_fb.h * g_fb.row_bytes;
    g_fb.shadow = (uint8_t *)calloc(1, frame_bytes);
    g_fb.draw_buf = (uint8_t *)malloc(frame_bytes);
    if (!g_fb.shadow || !g_fb.draw_buf) {
        free(g_fb.shadow);
        free(g_fb.draw_buf);
        munmap(g_fb.fb_mem, g_fb.finfo.smem_len);
        close(g_fb.fbfd);
        g_fb.fbfd = -1;
        return NULL;
    }

    /* Enable atomic hardware page-flipping if kernel fb exposes >= 2 virtual pages */
    g_fb.double_buf = (g_fb.vinfo.yres_virtual >= g_fb.h * 2 &&
                       (size_t)g_fb.finfo.smem_len >= (size_t)g_fb.h * 2 * g_fb.finfo.line_length);
    g_fb.cur_page = 0;
    g_fb.first_frame = 1;
    g_fb.dirty_y1 = (int32_t)g_fb.h;
    g_fb.dirty_y2 = -1;
    g_fb.prev_y1 = 0;
    g_fb.prev_y2 = (int32_t)g_fb.h - 1;

    lv_display_t *disp = lv_display_create((int32_t)g_fb.w, (int32_t)g_fb.h);
    if (g_fb.vinfo.bits_per_pixel == 16) lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    else if (g_fb.vinfo.bits_per_pixel == 24) lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB888);
    else lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);

    lv_display_set_buffers(disp, g_fb.draw_buf, NULL, (uint32_t)frame_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, fast_fb_flush_cb);

    /* Maximize refresh rate (8ms period -> panel max FPS) */
    lv_timer_t *refr_timer = lv_display_get_refr_timer(disp);
    if (refr_timer) lv_timer_set_period(refr_timer, 8);

    return disp;
}

static void fast_fb_destroy(void) {
    if (g_fb.draw_buf) { free(g_fb.draw_buf); g_fb.draw_buf = NULL; }
    if (g_fb.shadow) { free(g_fb.shadow); g_fb.shadow = NULL; }
    if (g_fb.fb_mem) { munmap(g_fb.fb_mem, g_fb.finfo.smem_len); g_fb.fb_mem = NULL; }
    if (g_fb.fbfd >= 0) { close(g_fb.fbfd); g_fb.fbfd = -1; }
}

/* ==================== App State & Widgets ==================== */

/* Actions: 1=boot USB, 2=boot SD, 3=fastboot, 4=recovery, 5=poweroff, 6=PC Stream, 7=Normal Boot, 8=RAM Boot */
static volatile int action = 0;
static int auto_boot = 0;
static int skip_emmc = 1;
static int liveboot_enabled = 1;
static int haptics_enabled = 1;
static int cpu_boost_enabled = 1;
static int ram_loaded = 0;
static int ram_data_idx = 1; /* 0=512MB, 1=1GB, 2=1.5GB */
static int active_tab = 0;
static int pc_net_ready = 0;

/* Multi-Userdata Dualboot Profile Selection (0=p4, 1=p5, 2=p6, 3=p7) */
static int usb_profile_idx = 0;
static int sd_profile_idx = 0;
static int usb_profile_avail[4] = { 1, 0, 0, 0 };
static int sd_profile_avail[4] = { 1, 0, 0, 0 };

/* AppBar & Navigation (5 tabs: Boot, Storage, Labs, Logs, Settings) */
static lv_obj_t *lbl_appbar_title = NULL;
static lv_obj_t *batt_pill_obj = NULL;
static lv_obj_t *lbl_batt_pill = NULL;
static lv_obj_t *pages[5] = { NULL, NULL, NULL, NULL, NULL };
static lv_obj_t *nav_btns[5] = { NULL, NULL, NULL, NULL, NULL };
static lv_obj_t *nav_ripples[5] = { NULL, NULL, NULL, NULL, NULL };
static lv_obj_t *nav_icons[5] = { NULL, NULL, NULL, NULL, NULL };
static lv_obj_t *nav_labels[5] = { NULL, NULL, NULL, NULL, NULL };
static lv_obj_t *nav_inds[5] = { NULL, NULL, NULL, NULL, NULL };

/* Labs (Experimental) Page Widgets */
static lv_obj_t *lbl_ram_meminfo = NULL;
static lv_obj_t *ram_sz_btns[3] = { NULL, NULL, NULL };
static lv_obj_t *ram_sz_lbls[3] = { NULL, NULL, NULL };
static lv_obj_t *bar_ram_prog = NULL;
static lv_obj_t *lbl_ram_status = NULL;
static lv_obj_t *ram_unplug_banner = NULL;
static lv_obj_t *lbl_ram_unplug = NULL;
static lv_obj_t *btn_ram_load = NULL;
static lv_obj_t *lbl_btn_ram_load = NULL;
static lv_obj_t *btn_ram_boot = NULL;
static lv_obj_t *lbl_labs_msg = NULL;

/* Boot Page Widgets */
static lv_obj_t *lbl_emmc_badge = NULL;
static lv_obj_t *lbl_emmc_summary = NULL;
static lv_obj_t *lbl_usb_status = NULL;
static lv_obj_t *lbl_usb_rom = NULL;
static lv_obj_t *usb_prof_row = NULL;
static lv_obj_t *usb_prof_btns[4] = { NULL, NULL, NULL, NULL };
static lv_obj_t *usb_prof_lbls[4] = { NULL, NULL, NULL, NULL };
static lv_obj_t *lbl_sd_status = NULL;
static lv_obj_t *lbl_sd_rom = NULL;
static lv_obj_t *sd_prof_row = NULL;
static lv_obj_t *sd_prof_btns[4] = { NULL, NULL, NULL, NULL };
static lv_obj_t *sd_prof_lbls[4] = { NULL, NULL, NULL, NULL };
static lv_obj_t *btn_usb = NULL;
static lv_obj_t *lbl_btn_usb = NULL;
static lv_obj_t *btn_sd = NULL;
static lv_obj_t *lbl_btn_sd = NULL;
static lv_obj_t *lbl_pc_status = NULL;
static lv_obj_t *lbl_boot_msg = NULL;

/* Storage Page Widgets */
static lv_obj_t *lbl_batt_detail = NULL;
static lv_obj_t *lbl_emmc_detail = NULL;
static lv_obj_t *lbl_block_list = NULL;
static lv_obj_t *lbl_scan_time = NULL;

/* Logs Page Widgets & Ring Buffer */
#define KMSG_MAX_LINES 140
#define KMSG_LINE_LEN  180
static char kmsg_ring[KMSG_MAX_LINES][KMSG_LINE_LEN];
static int kmsg_prio[KMSG_MAX_LINES];
static int kmsg_head = 0;
static int kmsg_count = 0;
static int log_filter = 0; /* 0=All, 1=Errors, 2=USB */
static int ui_kmsg_fd = -1;
static int logs_dirty = 1;

static lv_obj_t *chip_btns[3] = { NULL, NULL, NULL };
static lv_obj_t *chip_lbls[3] = { NULL, NULL, NULL };
static lv_obj_t *lbl_kmsg_view = NULL;
static lv_obj_t *kmsg_scroll_box = NULL;

static uint32_t millis(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

static void read_sysfs(const char *path, char *out, size_t sz) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        snprintf(out, sz, "N/A");
        return;
    }
    ssize_t n = read(fd, out, sz - 1);
    close(fd);
    if (n <= 0) {
        snprintf(out, sz, "N/A");
        return;
    }
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    for (ssize_t i = 0; i < n; i++) {
        if (out[i] == '\n' || out[i] == '\r') out[i] = ' ';
    }
}

static int sysfs_block_exists(const char *name) {
    char p[128];
    snprintf(p, sizeof(p), "/sys/class/block/%s/dev", name);
    return access(p, F_OK) == 0;
}

static int strcasestr_local(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return 0;
    size_t nlen = strlen(needle);
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < nlen && hay[i] &&
               tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static void format_sectors_size(unsigned long long sectors, char *out, size_t sz) {
    unsigned long long bytes = sectors * 512ULL;
    if (bytes >= (1024ULL * 1024ULL * 1024ULL)) {
        double gb = (double)bytes / (1024.0 * 1024.0 * 1024.0);
        snprintf(out, sz, "%.1f GB", gb);
    } else if (bytes >= (1024ULL * 1024ULL)) {
        double mb = (double)bytes / (1024.0 * 1024.0);
        snprintf(out, sz, "%.0f MB", mb);
    } else if (bytes >= 1024ULL) {
        snprintf(out, sz, "%llu KB", bytes / 1024ULL);
    } else {
        snprintf(out, sz, "%llu B", bytes);
    }
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

/* ==================== Haptics, Battery & ROM Info ==================== */

static void haptic_pulse(int ms) {
    if (!haptics_enabled || ms <= 0) return;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", ms);
    int fd = open("/sys/class/timed_output/vibrator/enable", O_WRONLY);
    if (fd >= 0) {
        (void)write(fd, buf, strlen(buf));
        close(fd);
        return;
    }
    fd = open("/sys/class/leds/vibrator/duration", O_WRONLY);
    if (fd >= 0) {
        (void)write(fd, buf, strlen(buf));
        close(fd);
        int afd = open("/sys/class/leds/vibrator/activate", O_WRONLY);
        if (afd >= 0) {
            (void)write(afd, "1", 1);
            close(afd);
        }
    }
}

static void refresh_battery_info(void) {
    static char prev_pill[40] = "";
    static char prev_detail[256] = "";

    char cap[16], status[32], volt[24], temp[24];
    read_sysfs("/sys/class/power_supply/battery/capacity", cap, sizeof(cap));
    read_sysfs("/sys/class/power_supply/battery/status", status, sizeof(status));
    read_sysfs("/sys/class/power_supply/battery/voltage_now", volt, sizeof(volt));
    read_sysfs("/sys/class/power_supply/battery/temp", temp, sizeof(temp));

    int pct = atoi(cap);
    int charging = (strcasecmp(status, "Charging") == 0 || strcasecmp(status, "Full") == 0);
    double v_volts = strtod(volt, NULL) / 1000000.0;
    double t_c = strtod(temp, NULL) / 10.0;

    if (lbl_batt_pill && batt_pill_obj) {
        char pill_txt[40];
        if (strcmp(cap, "N/A") == 0) {
            snprintf(pill_txt, sizeof(pill_txt), "--%%");
        } else {
            snprintf(pill_txt, sizeof(pill_txt), "%d%%%s", pct, charging ? " +" : "");
        }
        if (strcmp(pill_txt, prev_pill) != 0) {
            snprintf(prev_pill, sizeof(prev_pill), "%s", pill_txt);
            lv_label_set_text(lbl_batt_pill, pill_txt);
            uint32_t bg = charging ? 0x0F5223 : (pct > 0 && pct <= 15 ? COL_ERROR_CONT : COL_SECONDARY_CONT);
            uint32_t fg = charging ? 0xC4EED0 : (pct > 0 && pct <= 15 ? COL_ON_ERROR_CONT : COL_ON_SEC_CONT);
            lv_obj_set_style_bg_color(batt_pill_obj, lv_color_hex(bg), 0);
            lv_obj_set_style_text_color(lbl_batt_pill, lv_color_hex(fg), 0);
        }
    }

    static char prev_ram[96] = "";
    unsigned long long mem_tot_kb = 0, mem_avail_kb = 0;
    {
        FILE *mfp = fopen("/proc/meminfo", "r");
        if (mfp) {
            char mline[128];
            while (fgets(mline, sizeof(mline), mfp)) {
                unsigned long long v = 0;
                if (sscanf(mline, "MemTotal: %llu kB", &v) == 1) mem_tot_kb = v;
                else if (sscanf(mline, "MemAvailable: %llu kB", &v) == 1) mem_avail_kb = v;
                else if (mem_avail_kb == 0 && sscanf(mline, "MemFree: %llu kB", &v) == 1) mem_avail_kb = v;
            }
            fclose(mfp);
        }
    }
    double ram_tot_gb = (double)mem_tot_kb / (1024.0 * 1024.0);
    double ram_free_gb = (double)mem_avail_kb / (1024.0 * 1024.0);

    if (lbl_ram_meminfo) {
        char rbuf[96];
        snprintf(rbuf, sizeof(rbuf), "RAM: %.2f GB total  |  %.2f GB free", ram_tot_gb, ram_free_gb);
        if (strcmp(rbuf, prev_ram) != 0) {
            snprintf(prev_ram, sizeof(prev_ram), "%s", rbuf);
            lv_label_set_text(lbl_ram_meminfo, rbuf);
        }
    }

    if (lbl_batt_detail) {
        char det[256];
        snprintf(det, sizeof(det),
                 "Charge  : %s%% (%s)\n"
                 "Voltage : %.2f V   |   Temp: %.1f C\n"
                 "Memory  : %.2f GB total (%.2f GB free)\n"
                 "Device  : Redmi 5 Plus (vince / msm8953)",
                 strcmp(cap, "N/A") == 0 ? "?" : cap, status,
                 v_volts, t_c, ram_tot_gb, ram_free_gb);
        if (strcmp(det, prev_detail) != 0) {
            snprintf(prev_detail, sizeof(prev_detail), "%s", det);
            lv_label_set_text(lbl_batt_detail, det);
        }
    }
}

static void apply_cpu_boost(void) {
    if (!cpu_boost_enabled) return;
    for (int i = 0; i < 8; i++) {
        char p[96];
        snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_governor", i);
        int fd = open(p, O_WRONLY);
        if (fd >= 0) {
            (void)write(fd, "performance", 11);
            close(fd);
        }
    }
}

static int parse_prop_file(const char *path, char *rom, size_t rom_sz,
                           char *rel, size_t rel_sz, char *patch, size_t patch_sz) {
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (strncmp(line, "ro.lineage.display.version=", 27) == 0 && !rom[0]) {
            snprintf(rom, rom_sz, "LineageOS %s", line + 27);
        } else if (strncmp(line, "ro.lineage.version=", 19) == 0 && !rom[0]) {
            snprintf(rom, rom_sz, "LineageOS %s", line + 19);
        } else if (strncmp(line, "ro.build.display.id=", 20) == 0 && !rom[0]) {
            snprintf(rom, rom_sz, "%s", line + 20);
        } else if (strncmp(line, "ro.build.version.release=", 25) == 0 && !rel[0]) {
            snprintf(rel, rel_sz, "%s", line + 25);
        } else if (strncmp(line, "ro.build.version.security_patch=", 32) == 0 && !patch[0]) {
            snprintf(patch, patch_sz, "%s", line + 32);
        }
    }
    fclose(fp);
    return (rom[0] || rel[0]) ? 0 : -1;
}

static void probe_rom_info(const char *blk_name, char *out, size_t out_sz) {
    char dev_path[96], dev_str[32];
    snprintf(dev_path, sizeof(dev_path), "/sys/class/block/%s/dev", blk_name);
    read_sysfs(dev_path, dev_str, sizeof(dev_str));
    unsigned int maj = 0, min = 0;
    if (sscanf(dev_str, "%u:%u", &maj, &min) != 2) {
        snprintf(out, out_sz, "ROM: Unknown");
        return;
    }

    const char *node = "/dev/tmp_rom_blk";
    unlink(node);
    mknod(node, S_IFBLK | 0600, makedev(maj, min));
    mkdir("/tmp_rom", 0755);

    char rom[96] = {0}, rel[24] = {0}, patch[32] = {0};
    int ok = -1;
    if (mount(node, "/tmp_rom", "ext4", MS_RDONLY | MS_NOATIME, "noload") == 0 ||
        mount(node, "/tmp_rom", "ext4", MS_RDONLY | MS_NOATIME, NULL) == 0) {
        if (parse_prop_file("/tmp_rom/system/build.prop", rom, sizeof(rom), rel, sizeof(rel), patch, sizeof(patch)) == 0 ||
            parse_prop_file("/tmp_rom/build.prop", rom, sizeof(rom), rel, sizeof(rel), patch, sizeof(patch)) == 0) {
            ok = 0;
        }
        umount("/tmp_rom");
    }
    rmdir("/tmp_rom");
    unlink(node);

    if (ok == 0) {
        snprintf(out, out_sz, "ROM: %s%s%s%s%s",
                 rom[0] ? rom : "Android",
                 rel[0] ? "  |  Android " : "", rel,
                 patch[0] ? "  |  " : "", patch);
    } else {
        snprintf(out, out_sz, "ROM: ext4 partition detected");
    }
}

static void update_profile_styles(int is_sd) {
    lv_obj_t **btns = is_sd ? sd_prof_btns : usb_prof_btns;
    lv_obj_t **lbls = is_sd ? sd_prof_lbls : usb_prof_lbls;
    int sel = is_sd ? sd_profile_idx : usb_profile_idx;
    for (int i = 0; i < 4; i++) {
        if (!btns[i] || !lbls[i]) continue;
        int active = (i == sel);
        lv_obj_set_style_bg_color(btns[i], lv_color_hex(active ? COL_PRIMARY_CONT : COL_SURFACE_HIGH), 0);
        lv_obj_set_style_radius(btns[i], active ? 40 : 18, 0);
        lv_obj_set_style_text_color(lbls[i], lv_color_hex(active ? COL_ON_PRIMARY_CONT : COL_TEXT_MED), 0);
    }
}

static void refresh_profiles(int is_sd) {
    const char *usb_parts[4] = { "sda4", "sda5", "sda6", "sda7" };
    const char *sd_parts[4]  = { "mmcblk1p4", "mmcblk1p5", "mmcblk1p6", "mmcblk1p7" };
    const char **parts = is_sd ? sd_parts : usb_parts;
    int *avail = is_sd ? sd_profile_avail : usb_profile_avail;
    lv_obj_t *row = is_sd ? sd_prof_row : usb_prof_row;
    lv_obj_t **btns = is_sd ? sd_prof_btns : usb_prof_btns;
    lv_obj_t **lbls = is_sd ? sd_prof_lbls : usb_prof_lbls;
    int *sel = is_sd ? &sd_profile_idx : &usb_profile_idx;

    int count = 0;
    for (int i = 0; i < 4; i++) {
        avail[i] = sysfs_block_exists(parts[i]);
        if (avail[i]) count++;
        if (btns[i]) {
            if (avail[i]) {
                lv_obj_remove_flag(btns[i], LV_OBJ_FLAG_HIDDEN);
                char sz_p[96], sz_s[32], hum[24], txt[48];
                snprintf(sz_p, sizeof(sz_p), "/sys/class/block/%s/size", parts[i]);
                read_sysfs(sz_p, sz_s, sizeof(sz_s));
                format_sectors_size(strtoull(sz_s, NULL, 10), hum, sizeof(hum));
                snprintf(txt, sizeof(txt), "P%d (%s)", i + 4, hum);
                if (lbls[i]) lv_label_set_text(lbls[i], txt);
            } else {
                lv_obj_add_flag(btns[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
    if (!avail[*sel]) {
        *sel = 0;
        for (int i = 0; i < 4; i++) {
            if (avail[i]) { *sel = i; break; }
        }
    }
    if (row) {
        if (count >= 2) lv_obj_remove_flag(row, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
    }
    update_profile_styles(is_sd);
}

/* ==================== Storage Scanning ==================== */

static void refresh_emmc_info(int force_probe) {
    static int probed_once = 0;
    static int cached_has_mmc0 = 0;
    static char cached_lt[48] = "Skipped";
    static char cached_eol[48] = "Skipped";
    static char cached_name[48] = "N/A";
    static char cached_size[32] = "N/A";

    if (!probed_once || force_probe || !skip_emmc) {
        probed_once = 1;
        cached_has_mmc0 = sysfs_block_exists("mmcblk0");
        if (cached_has_mmc0) {
            read_sysfs("/sys/block/mmcblk0/device/life_time", cached_lt, sizeof(cached_lt));
            read_sysfs("/sys/block/mmcblk0/device/pre_eol_info", cached_eol, sizeof(cached_eol));
            read_sysfs("/sys/block/mmcblk0/device/name", cached_name, sizeof(cached_name));
            char sz_str[32];
            read_sysfs("/sys/block/mmcblk0/size", sz_str, sizeof(sz_str));
            unsigned long long sec = strtoull(sz_str, NULL, 10);
            if (sec > 0) format_sectors_size(sec, cached_size, sizeof(cached_size));
            else snprintf(cached_size, sizeof(cached_size), "0 B");
        } else {
            snprintf(cached_lt, sizeof(cached_lt), "0x0b (Exceeded)");
            snprintf(cached_eol, sizeof(cached_eol), "0x03 (Urgent)");
            snprintf(cached_name, sizeof(cached_name), "Not Responding");
            snprintf(cached_size, sizeof(cached_size), "N/A");
        }
    }

    int is_dead = !cached_has_mmc0 || strstr(cached_lt, "0x0b") != NULL || strstr(cached_eol, "0x03") != NULL;

    if (lbl_emmc_badge) {
        lv_label_set_text(lbl_emmc_badge, is_dead ? "FAILING" : "ONLINE");
        lv_obj_set_style_text_color(lbl_emmc_badge,
                                    lv_color_hex(is_dead ? COL_ERROR : COL_SECONDARY), 0);
    }

    if (lbl_emmc_summary) {
        char buf[160];
        if (cached_has_mmc0) {
            snprintf(buf, sizeof(buf), "Life: %s  |  EOL: %s%s",
                     cached_lt, cached_eol, skip_emmc ? " (paused)" : "");
        } else {
            snprintf(buf, sizeof(buf), "mmcblk0 dead — external boot required");
        }
        lv_label_set_text(lbl_emmc_summary, buf);
    }

    if (lbl_emmc_detail) {
        char detail[384];
        snprintf(detail, sizeof(detail),
                 "Node    : %s\n"
                 "Model   : %s\n"
                 "Size    : %s\n"
                 "Life    : %s\n"
                 "Pre-EOL : %s",
                 cached_has_mmc0 ? "/dev/block/mmcblk0" : "Missing / Dead",
                 cached_name, cached_size, cached_lt, cached_eol);
        lv_label_set_text(lbl_emmc_detail, detail);
    }
}

static void refresh_storage_list(void) {
    if (!lbl_block_list) return;

    DIR *d = opendir("/sys/class/block");
    if (!d) {
        lv_label_set_text(lbl_block_list, "Unable to open /sys/class/block");
        return;
    }

    char *names[64];
    int count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && count < 64) {
        if (strncmp(de->d_name, "sd", 2) == 0 || strncmp(de->d_name, "mmcblk1", 7) == 0) {
            names[count++] = strdup(de->d_name);
        }
    }
    closedir(d);

    if (count > 1) {
        qsort(names, (size_t)count, sizeof(char *), cmp_str_ptr);
    }

    char out[2048];
    size_t pos = 0;
    if (count == 0) {
        pos += (size_t)snprintf(out + pos, sizeof(out) - pos,
                                "No USB (sd*) or microSD (mmcblk1*)\nblock devices detected.\n\nConnect a drive and tap Rescan.");
    } else {
        for (int i = 0; i < count; i++) {
            char sz_path[128], ro_path[128], sz_str[32], ro_str[16], human[32];
            snprintf(sz_path, sizeof(sz_path), "/sys/class/block/%s/size", names[i]);
            snprintf(ro_path, sizeof(ro_path), "/sys/class/block/%s/ro", names[i]);
            read_sysfs(sz_path, sz_str, sizeof(sz_str));
            read_sysfs(ro_path, ro_str, sizeof(ro_str));
            unsigned long long sec = strtoull(sz_str, NULL, 10);
            format_sectors_size(sec, human, sizeof(human));
            const char *tag = (strcmp(names[i], "sda1") == 0 || strcmp(names[i], "mmcblk1p1") == 0)
                                  ? " [SYS]"
                                  : ((strcmp(names[i], "sda2") == 0 || strcmp(names[i], "mmcblk1p2") == 0) ? " [VND]"
                                     : ((strcmp(names[i], "sda3") == 0 || strcmp(names[i], "mmcblk1p3") == 0) ? " [LOG]"
                                        : ((strcmp(names[i], "sda4") == 0 || strcmp(names[i], "mmcblk1p4") == 0) ? " [DATA P4]"
                                           : ((strcmp(names[i], "sda5") == 0 || strcmp(names[i], "mmcblk1p5") == 0) ? " [DATA P5]"
                                              : ((strcmp(names[i], "sda6") == 0 || strcmp(names[i], "mmcblk1p6") == 0) ? " [DATA P6]"
                                                 : ((strcmp(names[i], "sda7") == 0 || strcmp(names[i], "mmcblk1p7") == 0) ? " [DATA P7]" : ""))))));
            int is_part = (strncmp(names[i], "sd", 2) == 0 && strlen(names[i]) > 3) ||
                          (strstr(names[i], "p") != NULL);
            if (pos < sizeof(out) - 96) {
                pos += (size_t)snprintf(out + pos, sizeof(out) - pos,
                                        "%s%-10s %8s %s%s\n",
                                        is_part ? " |- " : "* ",
                                        names[i], human,
                                        (ro_str[0] == '1') ? "RO" : "RW",
                                        tag);
            }
            free(names[i]);
        }
        if (pos > 0 && out[pos - 1] == '\n') out[pos - 1] = '\0';
    }

    lv_label_set_text(lbl_block_list, out);

    if (lbl_scan_time) {
        char ts[64];
        snprintf(ts, sizeof(ts), "Last scan: +%u s since boot", millis() / 1000U);
        lv_label_set_text(lbl_scan_time, ts);
    }
}

/* ==================== Live /dev/kmsg Viewer ==================== */

static void kmsg_push_line(const char *raw, size_t len) {
    int prio = 6;
    const char *msg = raw;
    size_t mlen = len;

    if (len > 2 && isdigit((unsigned char)raw[0])) {
        prio = atoi(raw) & 7;
    }
    const char *semi = (const char *)memchr(raw, ';', len);
    if (semi && (size_t)(semi - raw) < len - 1 && (semi - raw) < 48) {
        mlen = len - (size_t)(semi + 1 - raw);
        msg = semi + 1;
    }

    while (mlen > 0 && (msg[mlen - 1] == '\n' || msg[mlen - 1] == '\r')) mlen--;
    if (mlen == 0) return;

    int idx = kmsg_head;
    kmsg_prio[idx] = prio;
    size_t copy_len = mlen < (KMSG_LINE_LEN - 1) ? mlen : (KMSG_LINE_LEN - 1);
    memcpy(kmsg_ring[idx], msg, copy_len);
    kmsg_ring[idx][copy_len] = '\0';

    kmsg_head = (kmsg_head + 1) % KMSG_MAX_LINES;
    if (kmsg_count < KMSG_MAX_LINES) kmsg_count++;
    logs_dirty = 1;
}

static void poll_kmsg_ui(void) {
    if (ui_kmsg_fd < 0) return;
    char buf[1024];
    int reads = 0;
    while (reads < 32) {
        ssize_t n = read(ui_kmsg_fd, buf, sizeof(buf) - 1);
        if (n > 0) {
            buf[n] = '\0';
            kmsg_push_line(buf, (size_t)n);
            reads++;
        } else if (n < 0 && errno == EPIPE) {
            reads++;
            continue;
        } else {
            break;
        }
    }
}

static int line_matches_filter(int idx) {
    const char *s = kmsg_ring[idx];
    if (log_filter == 0) return 1;
    if (log_filter == 1) {
        if (kmsg_prio[idx] <= 3) return 1;
        return strcasestr_local(s, "err") || strcasestr_local(s, "fail") ||
               strcasestr_local(s, "fatal") || strcasestr_local(s, "panic") ||
               strcasestr_local(s, "warn") || strcasestr_local(s, "mmc0");
    }
    if (log_filter == 2) {
        return strcasestr_local(s, "usb") || strcasestr_local(s, "scsi") ||
               strcasestr_local(s, "sda") || strcasestr_local(s, "xhci") ||
               strcasestr_local(s, "dwc3") || strcasestr_local(s, "ehci") ||
               strcasestr_local(s, "mass") || strcasestr_local(s, "otg");
    }
    return 1;
}

static void render_kmsg_view(void) {
    if (!lbl_kmsg_view || !logs_dirty) return;
    logs_dirty = 0;

    static char text_buf[KMSG_MAX_LINES * (KMSG_LINE_LEN + 8)];
    size_t pos = 0;
    int shown = 0;

    int start = (kmsg_head - kmsg_count + KMSG_MAX_LINES) % KMSG_MAX_LINES;
    for (int i = 0; i < kmsg_count; i++) {
        int idx = (start + i) % KMSG_MAX_LINES;
        if (!line_matches_filter(idx)) continue;
        int n = snprintf(text_buf + pos, sizeof(text_buf) - pos,
                         "<%d> %s\n", kmsg_prio[idx], kmsg_ring[idx]);
        if (n <= 0 || pos + (size_t)n >= sizeof(text_buf) - 1) break;
        pos += (size_t)n;
        shown++;
    }

    if (shown == 0) {
        snprintf(text_buf, sizeof(text_buf),
                 "(No matching /dev/kmsg entries for this filter yet)");
    } else if (pos > 0 && text_buf[pos - 1] == '\n') {
        text_buf[pos - 1] = '\0';
    }

    lv_label_set_text(lbl_kmsg_view, text_buf);
    if (kmsg_scroll_box) {
        lv_obj_scroll_to_y(kmsg_scroll_box, LV_COORD_MAX, LV_ANIM_OFF);
    }
}

/* ==================== UI Event Callbacks ==================== */

static void switch_tab(int idx) {
    static const char *titles[5] = { "USBoot", "Storage", "Labs", "Kernel Logs", "Settings" };
    active_tab = idx;
    if (lbl_appbar_title) lv_label_set_text(lbl_appbar_title, titles[idx]);

    for (int i = 0; i < 5; i++) {
        if (pages[i]) {
            if (i == idx) lv_obj_remove_flag(pages[i], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(pages[i], LV_OBJ_FLAG_HIDDEN);
        }
        lv_color_t ic = lv_color_hex(i == idx ? COL_ON_PRIMARY_CONT : COL_TEXT_MED);
        lv_color_t lc = lv_color_hex(i == idx ? COL_TEXT_HIGH : COL_TEXT_MED);
        if (nav_icons[i]) lv_obj_set_style_text_color(nav_icons[i], ic, 0);
        if (nav_labels[i]) lv_obj_set_style_text_color(nav_labels[i], lc, 0);
        if (nav_inds[i]) {
            if (i == idx) lv_obj_remove_flag(nav_inds[i], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(nav_inds[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (idx == 1) {
        refresh_battery_info();
        refresh_emmc_info(0);
        refresh_storage_list();
    } else if (idx == 2) {
        refresh_battery_info();
    } else if (idx == 3) {
        poll_kmsg_ui();
        logs_dirty = 1;
        render_kmsg_view();
    }
}

static void on_nav_event(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= 5) return;

    if (code == LV_EVENT_PRESSED) {
        if (nav_ripples[idx]) lv_obj_remove_flag(nav_ripples[idx], LV_OBJ_FLAG_HIDDEN);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (nav_ripples[idx]) lv_obj_add_flag(nav_ripples[idx], LV_OBJ_FLAG_HIDDEN);
    } else if (code == LV_EVENT_CLICKED) {
        haptic_pulse(18);
        switch_tab(idx);
    }
}

static void on_btn_press_haptic(lv_event_t *e) {
    (void)e;
    haptic_pulse(16);
}

static void on_usb_profile_click(lv_event_t *e) {
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx >= 0 && idx < 4 && usb_profile_avail[idx]) {
        haptic_pulse(16);
        usb_profile_idx = idx;
        update_profile_styles(0);
        if (lbl_boot_msg) {
            char msg[96];
            snprintf(msg, sizeof(msg), "USB userdata profile selected: /dev/sda%d (P%d)", idx + 4, idx + 4);
            lv_label_set_text(lbl_boot_msg, msg);
            lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_TERTIARY), 0);
        }
    }
}

static void on_sd_profile_click(lv_event_t *e) {
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx >= 0 && idx < 4 && sd_profile_avail[idx]) {
        haptic_pulse(16);
        sd_profile_idx = idx;
        update_profile_styles(1);
        if (lbl_boot_msg) {
            char msg[96];
            snprintf(msg, sizeof(msg), "microSD userdata profile selected: /dev/mmcblk1p%d (P%d)", idx + 4, idx + 4);
            lv_label_set_text(lbl_boot_msg, msg);
            lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_TERTIARY), 0);
        }
    }
}

static void update_chip_styles(void) {
    for (int i = 0; i < 3; i++) {
        int active = (i == log_filter);
        lv_obj_set_style_bg_color(chip_btns[i],
                                  lv_color_hex(active ? COL_PRIMARY_CONT : COL_SURFACE_HIGH), 0);
        lv_obj_set_style_border_width(chip_btns[i], active ? 0 : 2, 0);
        lv_obj_set_style_border_color(chip_btns[i], lv_color_hex(COL_BORDER), 0);
        /* M3E connected segmented button: active morphs to full pill, inactive stays softer squircle */
        lv_obj_set_style_radius(chip_btns[i], active ? 48 : 22, 0);
        lv_obj_set_style_text_color(chip_lbls[i],
                                    lv_color_hex(active ? COL_ON_PRIMARY_CONT : COL_TEXT_MED), 0);
    }
}

static void on_chip_click(lv_event_t *e) {
    int f = (int)(intptr_t)lv_event_get_user_data(e);
    if (f >= 0 && f < 3) {
        haptic_pulse(15);
        log_filter = f;
        update_chip_styles();
        logs_dirty = 1;
        render_kmsg_view();
    }
}

static void on_normal_boot(lv_event_t *e) {
    (void)e;
    haptic_pulse(32);
    lv_label_set_text(lbl_boot_msg, "Continuing normal boot from internal eMMC...");
    lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_SECONDARY), 0);
    action = 7;
}

static void on_usb_boot(lv_event_t *e) {
    (void)e;
    if (sysfs_block_exists("sda1")) {
        haptic_pulse(32);
        char msg[128];
        snprintf(msg, sizeof(msg), "Booting USB (/dev/sda1 + data /dev/sda%d)...", usb_profile_idx + 4);
        lv_label_set_text(lbl_boot_msg, msg);
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_SECONDARY), 0);
        action = 1;
    } else {
        haptic_pulse(10);
        lv_label_set_text(lbl_boot_msg, "USB drive not found (/dev/sda1 missing). Connect OTG drive.");
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_ERROR), 0);
    }
}

static void on_sd_boot(lv_event_t *e) {
    (void)e;
    if (sysfs_block_exists("mmcblk1p1")) {
        haptic_pulse(32);
        char msg[128];
        snprintf(msg, sizeof(msg), "Booting microSD (/dev/mmcblk1p1 + data /dev/mmcblk1p%d)...", sd_profile_idx + 4);
        lv_label_set_text(lbl_boot_msg, msg);
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_SECONDARY), 0);
        action = 2;
    } else {
        haptic_pulse(10);
        lv_label_set_text(lbl_boot_msg, "microSD not found (/dev/mmcblk1p1 missing). Insert card.");
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_ERROR), 0);
    }
}

static void pc_send_udp_log(int udp_sock, const char *data, size_t len) {
    if (udp_sock < 0 || !data || len == 0) return;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(10810);
    inet_pton(AF_INET, PC_STREAM_HOST_IP, &dst.sin_addr);
    sendto(udp_sock, data, len, MSG_DONTWAIT, (struct sockaddr *)&dst, sizeof(dst));
}

static void pc_send_ui_log(const char *msg) {
    if (!pc_net_ready || !msg) return;
    int orig_ns = -1;
    if (pc_netns_fd >= 0) {
        orig_ns = open("/proc/self/ns/net", O_RDONLY);
        setns(pc_netns_fd, CLONE_NEWNET);
    }
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (s >= 0) {
        char buf[256];
        int n = snprintf(buf, sizeof(buf), "[USBoot-UI] %s\n", msg);
        if (n > 0) pc_send_udp_log(s, buf, (size_t)n);
        close(s);
    }
    if (orig_ns >= 0) {
        setns(orig_ns, CLONE_NEWNET);
        close(orig_ns);
    }
}

static void on_pc_net(lv_event_t *e) {
    (void)e;
    char msg[160];
    if (pc_stream_setup_usb_net(msg, sizeof(msg)) == 0) {
        pc_net_ready = 1;
        lv_label_set_text(lbl_pc_status, msg);
        lv_obj_set_style_text_color(lbl_pc_status, lv_color_hex(COL_SECONDARY), 0);
        lv_label_set_text(lbl_boot_msg, "USB RNDIS active. Run usboot_stream.py on PC (192.168.42.1:10809).");
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_SECONDARY), 0);
        pc_send_ui_log(msg);
    } else {
        lv_label_set_text(lbl_pc_status, msg);
        lv_obj_set_style_text_color(lbl_pc_status, lv_color_hex(COL_ERROR), 0);
        lv_label_set_text(lbl_boot_msg, msg);
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_ERROR), 0);
    }
}

static void on_pc_stream_boot(lv_event_t *e) {
    (void)e;
    char msg[160];
    if (!pc_net_ready) {
        if (pc_stream_setup_usb_net(msg, sizeof(msg)) < 0) {
            lv_label_set_text(lbl_pc_status, msg);
            lv_obj_set_style_text_color(lbl_pc_status, lv_color_hex(COL_ERROR), 0);
            lv_label_set_text(lbl_boot_msg, msg);
            lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_ERROR), 0);
            return;
        }
        pc_net_ready = 1;
        lv_label_set_text(lbl_pc_status, msg);
        lv_obj_set_style_text_color(lbl_pc_status, lv_color_hex(COL_SECONDARY), 0);
    }
    if (pc_stream_connect_and_attach(PC_STREAM_HOST_IP, PC_STREAM_PORT, msg, sizeof(msg)) == 0) {
        haptic_pulse(32);
        pc_send_ui_log("PC Stream connected & loop0/1/2 attached. Booting /init.real...");
        lv_label_set_text(lbl_boot_msg, "PC Stream connected! Booting LineageOS from PC...");
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_SECONDARY), 0);
        action = 6;
    } else {
        haptic_pulse(10);
        pc_send_ui_log(msg);
        lv_label_set_text(lbl_boot_msg, msg);
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_ERROR), 0);
    }
}

static void on_rescan(lv_event_t *e) {
    (void)e;
    refresh_battery_info();
    refresh_emmc_info(!skip_emmc);
    refresh_storage_list();
    refresh_profiles(0);
    refresh_profiles(1);
}

static void on_fastboot(lv_event_t *e) { (void)e; haptic_pulse(28); action = 3; }
static void on_recovery(lv_event_t *e) { (void)e; haptic_pulse(28); action = 4; }
static void on_poweroff(lv_event_t *e) { (void)e; haptic_pulse(28); action = 5; }

static void on_auto_sw(lv_event_t *e) {
    haptic_pulse(20);
    auto_boot = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
}

static void on_emmc_sw(lv_event_t *e) {
    haptic_pulse(20);
    skip_emmc = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    refresh_emmc_info(0);
}

static void on_liveboot_sw(lv_event_t *e) {
    haptic_pulse(20);
    liveboot_enabled = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
}

static void on_haptics_sw(lv_event_t *e) {
    haptics_enabled = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    if (haptics_enabled) haptic_pulse(22);
}

static void on_cpu_boost_sw(lv_event_t *e) {
    haptic_pulse(20);
    cpu_boost_enabled = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    if (lbl_labs_msg) {
        lv_label_set_text(lbl_labs_msg,
                          cpu_boost_enabled ? "CPU Performance Boost enabled (faster Android boot)."
                                            : "CPU Performance Boost disabled (default governor).");
    }
}

static void on_usb_kick_click(lv_event_t *e) {
    (void)e;
    haptic_pulse(24);
    /* Re-probe SCSI hosts & refresh storage */
    DIR *d = opendir("/sys/class/scsi_host");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "host", 4) == 0) {
                char sp[128];
                snprintf(sp, sizeof(sp), "/sys/class/scsi_host/%s/scan", de->d_name);
                int fd = open(sp, O_WRONLY);
                if (fd >= 0) {
                    (void)write(fd, "- - -\n", 6);
                    close(fd);
                }
            }
        }
        closedir(d);
    }
    refresh_storage_list();
    refresh_profiles(0);
    refresh_profiles(1);
    if (lbl_labs_msg) {
        lv_label_set_text(lbl_labs_msg, "Triggered SCSI/USB bus rescan & refreshed partitions.");
    }
}

static void update_ram_sz_styles(void) {
    for (int i = 0; i < 3; i++) {
        if (!ram_sz_btns[i] || !ram_sz_lbls[i]) continue;
        int active = (i == ram_data_idx);
        lv_obj_set_style_bg_color(ram_sz_btns[i],
                                  lv_color_hex(active ? COL_PRIMARY_CONT : COL_SURFACE_HIGH), 0);
        lv_obj_set_style_radius(ram_sz_btns[i], active ? 42 : 18, 0);
        lv_obj_set_style_text_color(ram_sz_lbls[i],
                                    lv_color_hex(active ? COL_ON_PRIMARY_CONT : COL_TEXT_MED), 0);
    }
}

static void on_ram_sz_click(lv_event_t *e) {
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx >= 0 && idx < 3) {
        haptic_pulse(16);
        ram_data_idx = idx;
        update_ram_sz_styles();
    }
}

static void on_ram_progress(int pct, const char *stage, uint64_t done_bytes,
                            uint64_t total_bytes, double mbps) {
    if (bar_ram_prog) {
        lv_bar_set_value(bar_ram_prog, pct, LV_ANIM_OFF);
    }
    if (lbl_ram_status) {
        char buf[160];
        if (mbps > 0.05) {
            snprintf(buf, sizeof(buf), "Streaming %s: %llu / %llu MB  (%d%%  |  %.1f MB/s)",
                     stage,
                     (unsigned long long)(done_bytes / (1024ULL * 1024ULL)),
                     (unsigned long long)(total_bytes / (1024ULL * 1024ULL)),
                     pct, mbps);
        } else {
            snprintf(buf, sizeof(buf), "Finalizing %s in RAM (%d%%)...", stage, pct);
        }
        lv_label_set_text(lbl_ram_status, buf);
        lv_obj_set_style_text_color(lbl_ram_status, lv_color_hex(COL_PRIMARY), 0);
    }
    /* Force immediate framebuffer repaint from inside button callback */
    lv_refr_now(NULL);
}

static void on_ram_load_click(lv_event_t *e) {
    (void)e;
    if (ram_loaded) {
        haptic_pulse(16);
        if (lbl_ram_status) {
            lv_label_set_text(lbl_ram_status, "Already loaded in RAM! Unplug USB & tap Boot from RAM.");
        }
        return;
    }

    char msg[192];
    if (!pc_net_ready) {
        if (lbl_ram_status) {
            lv_label_set_text(lbl_ram_status, "Starting USB RNDIS (192.168.42.2)...");
            lv_obj_set_style_text_color(lbl_ram_status, lv_color_hex(COL_TERTIARY), 0);
            lv_refr_now(NULL);
        }
        if (pc_stream_setup_usb_net(msg, sizeof(msg)) < 0) {
            haptic_pulse(10);
            if (lbl_ram_status) {
                lv_label_set_text(lbl_ram_status, msg);
                lv_obj_set_style_text_color(lbl_ram_status, lv_color_hex(COL_ERROR), 0);
            }
            return;
        }
        pc_net_ready = 1;
        if (lbl_pc_status) {
            lv_label_set_text(lbl_pc_status, msg);
            lv_obj_set_style_text_color(lbl_pc_status, lv_color_hex(COL_SECONDARY), 0);
        }
    }

    if (bar_ram_prog) {
        lv_obj_remove_flag(bar_ram_prog, LV_OBJ_FLAG_HIDDEN);
        lv_bar_set_value(bar_ram_prog, 0, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(bar_ram_prog, lv_color_hex(COL_PRIMARY), LV_PART_INDICATOR);
    }
    if (lbl_ram_status) {
        lv_label_set_text(lbl_ram_status, "Connecting to PC Server (192.168.42.1:10809)...");
        lv_obj_set_style_text_color(lbl_ram_status, lv_color_hex(COL_TERTIARY), 0);
    }
    lv_refr_now(NULL);

    static const uint32_t ram_data_mb[3] = { 512, 1024, 1536 };
    if (pc_stream_load_to_ram(PC_STREAM_HOST_IP, PC_STREAM_PORT,
                              ram_data_mb[ram_data_idx], on_ram_progress,
                              msg, sizeof(msg)) == 0) {
        ram_loaded = 1;
        /* Distinct double haptic pulse: safe to unplug USB cable! */
        haptic_pulse(60);
        usleep(110000);
        haptic_pulse(60);

        if (bar_ram_prog) {
            lv_bar_set_value(bar_ram_prog, 100, LV_ANIM_OFF);
            lv_obj_set_style_bg_color(bar_ram_prog, lv_color_hex(COL_SECONDARY), LV_PART_INDICATOR);
        }
        if (lbl_ram_status) {
            lv_label_set_text(lbl_ram_status, msg);
            lv_obj_set_style_text_color(lbl_ram_status, lv_color_hex(COL_SECONDARY), 0);
        }
        if (ram_unplug_banner) lv_obj_remove_flag(ram_unplug_banner, LV_OBJ_FLAG_HIDDEN);
        if (btn_ram_boot) lv_obj_remove_flag(btn_ram_boot, LV_OBJ_FLAG_HIDDEN);
        if (btn_ram_load) lv_obj_add_flag(btn_ram_load, LV_OBJ_FLAG_HIDDEN);
        refresh_battery_info();
    } else {
        haptic_pulse(10);
        if (lbl_ram_status) {
            lv_label_set_text(lbl_ram_status, msg);
            lv_obj_set_style_text_color(lbl_ram_status, lv_color_hex(COL_ERROR), 0);
        }
    }
}

static void on_ram_boot_click(lv_event_t *e) {
    (void)e;
    if (!ram_loaded) return;
    haptic_pulse(32);
    /* Keep pc_net_ready active so UDP kmsg/logcat still streams if USB stays plugged in for debugging
     * (when unplugged, non-blocking UDP sendto drops packets harmlessly). */
    pc_send_ui_log("RAM Boot handoff starting (loop0/1/2 in tmpfs). Booting /init.real...");
    if (lbl_ram_status) {
        lv_label_set_text(lbl_ram_status, "Booting Android from RAM...");
    }
    action = 8;
}

/* ==================== M3E Widget Builders (High-DPI + Shape Morph) ==================== */

static lv_style_transition_dsc_t g_m3e_btn_tr;
static int g_m3e_tr_inited = 0;

static void init_m3e_transitions(void) {
    if (g_m3e_tr_inited) return;
    static const lv_style_prop_t props[] = {
        LV_STYLE_RADIUS,
        LV_STYLE_BG_OPA,
        LV_STYLE_PROP_INV
    };
    /* Smooth clamped ease-out shape morph (never overshoots to 0!) */
    lv_style_transition_dsc_init(&g_m3e_btn_tr, props, lv_anim_path_ease_out, 150, 0, NULL);
    g_m3e_tr_inited = 1;
}

static lv_obj_t *make_m3e_card(lv_obj_t *parent, uint32_t bg_hex) {
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_width(c, lv_pct(100));
    lv_obj_set_height(c, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(c, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_radius(c, 38, 0);
    lv_obj_set_style_pad_all(c, 38, 0);
    lv_obj_set_style_pad_row(c, 22, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

static lv_obj_t *make_m3e_btn(lv_obj_t *parent, const char *txt,
                              uint32_t bg_hex, uint32_t fg_hex, uint32_t border_hex,
                              const lv_font_t *font, lv_event_cb_t cb, int h, lv_obj_t **out_lbl) {
    init_m3e_transitions();
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_width(b, lv_pct(100));
    lv_obj_set_height(b, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_90, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(b, lv_color_hex(border_hex), 0);
    lv_obj_set_style_border_width(b, border_hex ? 3 : 0, 0);
    /* M3E signature: full pill at rest (h/2) -> rounded square (24px) on press */
    lv_obj_set_style_radius(b, h / 2, 0);
    lv_obj_set_style_radius(b, 24, LV_STATE_PRESSED);
    lv_obj_set_style_transition(b, &g_m3e_btn_tr, 0);
    lv_obj_set_style_transition(b, &g_m3e_btn_tr, LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_add_event_cb(b, on_btn_press_haptic, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(fg_hex), 0);
    lv_obj_center(l);
    if (out_lbl) *out_lbl = l;
    return b;
}

static lv_obj_t *make_profile_row(lv_obj_t *parent, lv_obj_t *btns[4], lv_obj_t *lbls[4], lv_event_cb_t cb) {
    init_m3e_transitions();
    lv_obj_t *wrap = lv_obj_create(parent);
    lv_obj_set_width(wrap, lv_pct(100));
    lv_obj_set_height(wrap, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(wrap, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(wrap, 0, 0);
    lv_obj_set_style_pad_all(wrap, 0, 0);
    lv_obj_set_style_pad_row(wrap, 12, 0);
    lv_obj_set_flex_flow(wrap, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(wrap, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *hdr = lv_label_create(wrap);
    lv_label_set_text(hdr, "Userdata Profile (Dualboot)");
    lv_obj_set_style_text_font(hdr, &roboto_22, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(COL_TEXT_MED), 0);

    lv_obj_t *row = lv_obj_create(wrap);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < 4; i++) {
        btns[i] = lv_button_create(row);
        lv_obj_set_height(btns[i], 82);
        lv_obj_set_flex_grow(btns[i], 1);
        lv_obj_set_style_radius(btns[i], 18, 0);
        lv_obj_set_style_transition(btns[i], &g_m3e_btn_tr, 0);
        lv_obj_set_style_shadow_width(btns[i], 0, 0);
        lv_obj_add_event_cb(btns[i], cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lbls[i] = lv_label_create(btns[i]);
        lv_label_set_text(lbls[i], "P4");
        lv_obj_set_style_text_font(lbls[i], &roboto_22, 0);
        lv_obj_center(lbls[i]);
        lv_obj_add_flag(btns[i], LV_OBJ_FLAG_HIDDEN);
    }

    lv_obj_add_flag(wrap, LV_OBJ_FLAG_HIDDEN);
    return wrap;
}

static lv_obj_t *make_setting_row(lv_obj_t *card, const char *title, const char *sub,
                                  int checked, lv_event_cb_t cb) {
    lv_obj_t *row = lv_obj_create(card);
    lv_obj_set_width(row, lv_pct(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_ver(row, 10, 0);
    lv_obj_set_style_pad_hor(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *col = lv_obj_create(row);
    lv_obj_set_width(col, lv_pct(74));
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(col, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(col, 0, 0);
    lv_obj_set_style_pad_all(col, 0, 0);
    lv_obj_set_style_pad_row(col, 8, 0);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(col, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lt = lv_label_create(col);
    lv_label_set_text(lt, title);
    lv_obj_set_style_text_font(lt, &roboto_40, 0);
    lv_obj_set_style_text_color(lt, lv_color_hex(COL_TEXT_HIGH), 0);
    lv_obj_set_width(lt, lv_pct(100));

    lv_obj_t *ls = lv_label_create(col);
    lv_label_set_text(ls, sub);
    lv_obj_set_style_text_font(ls, &roboto_28, 0);
    lv_obj_set_style_text_color(ls, lv_color_hex(COL_TEXT_MED), 0);
    lv_obj_set_width(ls, lv_pct(100));

    lv_obj_t *sw = lv_switch_create(row);
    lv_obj_set_size(sw, 148, 80);
    lv_obj_set_style_bg_color(sw, lv_color_hex(COL_SURFACE_HIGHEST), LV_PART_MAIN);
    lv_obj_set_style_border_color(sw, lv_color_hex(COL_BORDER), LV_PART_MAIN);
    lv_obj_set_style_border_width(sw, 3, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, lv_color_hex(COL_PRIMARY), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, lv_color_hex(COL_TEXT_MED), LV_PART_KNOB);
    lv_obj_set_style_bg_color(sw, lv_color_hex(COL_ON_PRIMARY), LV_PART_KNOB | LV_STATE_CHECKED);
    if (checked) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, NULL);
    return sw;
}

/* ==================== UI Construction (Material 3 Expressive) ==================== */

static void build_ui(lv_display_t *disp) {
    int32_t scr_w = lv_display_get_horizontal_resolution(disp);
    int32_t scr_h = lv_display_get_vertical_resolution(disp);
    if (scr_w <= 0) scr_w = 1080;
    if (scr_h <= 0) scr_h = 2160;

    const int32_t appbar_h = 156;
    const int32_t navbar_h = 196;
    const int32_t body_h = scr_h - appbar_h - navbar_h;

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* ---- Seamless M3E Top App Bar ---- */
    lv_obj_t *appbar = lv_obj_create(scr);
    lv_obj_set_pos(appbar, 0, 0);
    lv_obj_set_size(appbar, scr_w, appbar_h);
    lv_obj_set_style_bg_color(appbar, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(appbar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(appbar, 0, 0);
    lv_obj_set_style_radius(appbar, 0, 0);
    lv_obj_set_style_pad_hor(appbar, 40, 0);
    lv_obj_set_style_pad_ver(appbar, 0, 0);
    lv_obj_remove_flag(appbar, LV_OBJ_FLAG_SCROLLABLE);

    lbl_appbar_title = lv_label_create(appbar);
    lv_label_set_text(lbl_appbar_title, "USBoot");
    lv_obj_set_style_text_font(lbl_appbar_title, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(lbl_appbar_title, lv_color_hex(COL_TEXT_HIGH), 0);
    lv_obj_align(lbl_appbar_title, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *pill_row = lv_obj_create(appbar);
    lv_obj_set_size(pill_row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(pill_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(pill_row, 0, 0);
    lv_obj_set_style_pad_all(pill_row, 0, 0);
    lv_obj_set_style_pad_column(pill_row, 14, 0);
    lv_obj_set_flex_flow(pill_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(pill_row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_align(pill_row, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_remove_flag(pill_row, LV_OBJ_FLAG_SCROLLABLE);

    batt_pill_obj = lv_obj_create(pill_row);
    lv_obj_set_size(batt_pill_obj, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(batt_pill_obj, lv_color_hex(COL_SECONDARY_CONT), 0);
    lv_obj_set_style_border_width(batt_pill_obj, 0, 0);
    lv_obj_set_style_radius(batt_pill_obj, 36, 0);
    lv_obj_set_style_pad_hor(batt_pill_obj, 26, 0);
    lv_obj_set_style_pad_ver(batt_pill_obj, 14, 0);
    lv_obj_remove_flag(batt_pill_obj, LV_OBJ_FLAG_SCROLLABLE);

    lbl_batt_pill = lv_label_create(batt_pill_obj);
    lv_label_set_text(lbl_batt_pill, "--%");
    lv_obj_set_style_text_font(lbl_batt_pill, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_batt_pill, lv_color_hex(COL_ON_SEC_CONT), 0);

    lv_obj_t *pill = lv_obj_create(pill_row);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(pill, lv_color_hex(COL_PRIMARY_CONT), 0);
    lv_obj_set_style_border_width(pill, 0, 0);
    lv_obj_set_style_radius(pill, 36, 0);
    lv_obj_set_style_pad_hor(pill, 28, 0);
    lv_obj_set_style_pad_ver(pill, 14, 0);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *pill_lbl = lv_label_create(pill);
    lv_label_set_text(pill_lbl, "vince  |  M3E");
    lv_obj_set_style_text_font(pill_lbl, &roboto_28, 0);
    lv_obj_set_style_text_color(pill_lbl, lv_color_hex(COL_ON_PRIMARY_CONT), 0);

    /* ---- 5 Page Containers (Boot, Storage, Labs, Logs, Settings) ---- */
    for (int i = 0; i < 5; i++) {
        pages[i] = lv_obj_create(scr);
        lv_obj_set_pos(pages[i], 0, appbar_h);
        lv_obj_set_size(pages[i], scr_w, body_h);
        lv_obj_set_style_bg_color(pages[i], lv_color_hex(COL_BG), 0);
        lv_obj_set_style_bg_opa(pages[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(pages[i], 0, 0);
        lv_obj_set_style_radius(pages[i], 0, 0);
        lv_obj_set_style_pad_hor(pages[i], 32, 0);
        lv_obj_set_style_pad_top(pages[i], 12, 0);
        lv_obj_set_style_pad_bottom(pages[i], 32, 0);
        lv_obj_set_style_pad_row(pages[i], 24, 0);
        lv_obj_set_flex_flow(pages[i], LV_FLEX_FLOW_COLUMN);
        if (i != 0) lv_obj_add_flag(pages[i], LV_OBJ_FLAG_HIDDEN);
    }

    /* ==================== PAGE 0: BOOT ==================== */
    lv_obj_t *c_emmc = make_m3e_card(pages[0], COL_SURFACE_LOW);
    lv_obj_t *emmc_hdr = lv_obj_create(c_emmc);
    lv_obj_set_width(emmc_hdr, lv_pct(100));
    lv_obj_set_height(emmc_hdr, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(emmc_hdr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(emmc_hdr, 0, 0);
    lv_obj_set_style_pad_all(emmc_hdr, 0, 0);
    lv_obj_set_flex_flow(emmc_hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(emmc_hdr, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_remove_flag(emmc_hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *emmc_t = lv_label_create(emmc_hdr);
    lv_label_set_text(emmc_t, LV_SYMBOL_WARNING "  Internal eMMC");
    lv_obj_set_style_text_font(emmc_t, &roboto_40, 0);
    lv_obj_set_style_text_color(emmc_t, lv_color_hex(COL_TEXT_HIGH), 0);

    lbl_emmc_badge = lv_label_create(emmc_hdr);
    lv_label_set_text(lbl_emmc_badge, "CHECKING");
    lv_obj_set_style_text_font(lbl_emmc_badge, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_emmc_badge, lv_color_hex(COL_ERROR), 0);

    lbl_emmc_summary = lv_label_create(c_emmc);
    lv_label_set_text(lbl_emmc_summary, "Probing mmcblk0...");
    lv_obj_set_style_text_font(lbl_emmc_summary, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_emmc_summary, lv_color_hex(COL_TEXT_MED), 0);
    lv_obj_set_width(lbl_emmc_summary, lv_pct(100));

    make_m3e_btn(c_emmc, LV_SYMBOL_PLAY "  CONTINUE NORMAL BOOT",
                 COL_SECONDARY_CONT, COL_ON_SEC_CONT, 0, &roboto_28, on_normal_boot, 114, NULL);

    /* PC Stream Mode Card (Featured Hero Card on top for fast access!) */
    lv_obj_t *c_pc = make_m3e_card(pages[0], COL_SURFACE);
    lv_obj_t *pc_t = lv_label_create(c_pc);
    lv_label_set_text(pc_t, LV_SYMBOL_WIFI "  PC Stream (No Disk)");
    lv_obj_set_style_text_font(pc_t, &roboto_40, 0);
    lv_obj_set_style_text_color(pc_t, lv_color_hex(COL_PRIMARY), 0);

    lbl_pc_status = lv_label_create(c_pc);
    lv_label_set_text(lbl_pc_status, "USB RNDIS: Off — tap Enable USB Net, then run PC Studio");
    lv_obj_set_style_text_font(lbl_pc_status, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_pc_status, lv_color_hex(COL_TEXT_MED), 0);
    lv_obj_set_width(lbl_pc_status, lv_pct(100));

    make_m3e_btn(c_pc, "ENABLE USB NET (192.168.42.2)",
                 COL_SECONDARY_CONT, COL_ON_SEC_CONT, 0, &roboto_28, on_pc_net, 114, NULL);
    make_m3e_btn(c_pc, "BOOT FROM PC STREAM",
                 COL_PRIMARY, COL_ON_PRIMARY, 0, &roboto_40, on_pc_stream_boot, 140, NULL);

    /* USB Boot Card */
    lv_obj_t *c_usb = make_m3e_card(pages[0], COL_SURFACE_LOW);
    lv_obj_t *usb_t = lv_label_create(c_usb);
    lv_label_set_text(usb_t, LV_SYMBOL_USB "  USB OTG Boot");
    lv_obj_set_style_text_font(usb_t, &roboto_40, 0);
    lv_obj_set_style_text_color(usb_t, lv_color_hex(COL_TEXT_HIGH), 0);

    lbl_usb_status = lv_label_create(c_usb);
    lv_label_set_text(lbl_usb_status, "/dev/sda1 — Scanning...");
    lv_obj_set_style_text_font(lbl_usb_status, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_usb_status, lv_color_hex(COL_TEXT_MED), 0);
    lv_obj_set_width(lbl_usb_status, lv_pct(100));

    lbl_usb_rom = lv_label_create(c_usb);
    lv_label_set_text(lbl_usb_rom, "");
    lv_obj_set_style_text_font(lbl_usb_rom, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_usb_rom, lv_color_hex(COL_TERTIARY), 0);
    lv_obj_set_width(lbl_usb_rom, lv_pct(100));
    lv_obj_add_flag(lbl_usb_rom, LV_OBJ_FLAG_HIDDEN);

    usb_prof_row = make_profile_row(c_usb, usb_prof_btns, usb_prof_lbls, on_usb_profile_click);

    btn_usb = make_m3e_btn(c_usb, "BOOT USB (/dev/sda1)",
                           COL_BTN_OFF, COL_TEXT_MED, 0, &roboto_40, on_usb_boot, 134, &lbl_btn_usb);

    /* microSD Boot Card */
    lv_obj_t *c_sd = make_m3e_card(pages[0], COL_SURFACE_LOW);
    lv_obj_t *sd_t = lv_label_create(c_sd);
    lv_label_set_text(sd_t, LV_SYMBOL_SD_CARD "  microSD Boot");
    lv_obj_set_style_text_font(sd_t, &roboto_40, 0);
    lv_obj_set_style_text_color(sd_t, lv_color_hex(COL_TEXT_HIGH), 0);

    lbl_sd_status = lv_label_create(c_sd);
    lv_label_set_text(lbl_sd_status, "/dev/mmcblk1p1 — Scanning...");
    lv_obj_set_style_text_font(lbl_sd_status, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_sd_status, lv_color_hex(COL_TEXT_MED), 0);
    lv_obj_set_width(lbl_sd_status, lv_pct(100));

    lbl_sd_rom = lv_label_create(c_sd);
    lv_label_set_text(lbl_sd_rom, "");
    lv_obj_set_style_text_font(lbl_sd_rom, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_sd_rom, lv_color_hex(COL_TERTIARY), 0);
    lv_obj_set_width(lbl_sd_rom, lv_pct(100));
    lv_obj_add_flag(lbl_sd_rom, LV_OBJ_FLAG_HIDDEN);

    sd_prof_row = make_profile_row(c_sd, sd_prof_btns, sd_prof_lbls, on_sd_profile_click);

    btn_sd = make_m3e_btn(c_sd, "BOOT SD (/dev/mmcblk1p1)",
                          COL_BTN_OFF, COL_TEXT_MED, 0, &roboto_40, on_sd_boot, 134, &lbl_btn_sd);

    /* Status Bar Card */
    lv_obj_t *c_stat = make_m3e_card(pages[0], COL_SURFACE_HIGH);
    lbl_boot_msg = lv_label_create(c_stat);
    lv_label_set_text(lbl_boot_msg, "Ready. Connect a bootable USB drive or start PC Stream.");
    lv_obj_set_style_text_font(lbl_boot_msg, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_TEXT_HIGH), 0);
    lv_obj_set_width(lbl_boot_msg, lv_pct(100));

    /* ==================== PAGE 1: STORAGE ==================== */
    lv_obj_t *c_st_batt = make_m3e_card(pages[1], COL_SURFACE_LOW);
    lv_obj_t *st_batt_t = lv_label_create(c_st_batt);
    lv_label_set_text(st_batt_t, LV_SYMBOL_BATTERY_FULL "  Battery & Device");
    lv_obj_set_style_text_font(st_batt_t, &roboto_40, 0);
    lv_obj_set_style_text_color(st_batt_t, lv_color_hex(COL_SECONDARY), 0);

    lbl_batt_detail = lv_label_create(c_st_batt);
    lv_label_set_text(lbl_batt_detail, "Reading power_supply/battery...");
    lv_obj_set_style_text_font(lbl_batt_detail, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_batt_detail, lv_color_hex(COL_TEXT_HIGH), 0);
    lv_obj_set_style_text_line_space(lbl_batt_detail, 8, 0);
    lv_obj_set_width(lbl_batt_detail, lv_pct(100));

    lv_obj_t *c_st_emmc = make_m3e_card(pages[1], COL_SURFACE_LOW);
    lv_obj_t *st_emmc_t = lv_label_create(c_st_emmc);
    lv_label_set_text(st_emmc_t, LV_SYMBOL_DRIVE "  mmcblk0 Health");
    lv_obj_set_style_text_font(st_emmc_t, &roboto_40, 0);
    lv_obj_set_style_text_color(st_emmc_t, lv_color_hex(COL_PRIMARY), 0);

    lbl_emmc_detail = lv_label_create(c_st_emmc);
    lv_label_set_text(lbl_emmc_detail, "Scanning...");
    lv_obj_set_style_text_font(lbl_emmc_detail, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_emmc_detail, lv_color_hex(COL_TEXT_HIGH), 0);
    lv_obj_set_style_text_line_space(lbl_emmc_detail, 8, 0);
    lv_obj_set_width(lbl_emmc_detail, lv_pct(100));

    lv_obj_t *c_st_blk = make_m3e_card(pages[1], COL_SURFACE_LOW);
    lv_obj_t *st_blk_t = lv_label_create(c_st_blk);
    lv_label_set_text(st_blk_t, LV_SYMBOL_USB "  External Partitions");
    lv_obj_set_style_text_font(st_blk_t, &roboto_40, 0);
    lv_obj_set_style_text_color(st_blk_t, lv_color_hex(COL_TERTIARY), 0);

    lbl_block_list = lv_label_create(c_st_blk);
    lv_label_set_text(lbl_block_list, "Scanning /sys/class/block...");
    lv_obj_set_style_text_font(lbl_block_list, &roboto_mono_20, 0);
    lv_obj_set_style_text_color(lbl_block_list, lv_color_hex(COL_TEXT_HIGH), 0);
    lv_obj_set_style_text_line_space(lbl_block_list, 10, 0);
    lv_obj_set_width(lbl_block_list, lv_pct(100));

    lbl_scan_time = lv_label_create(c_st_blk);
    lv_label_set_text(lbl_scan_time, "Last scan: --");
    lv_obj_set_style_text_font(lbl_scan_time, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_scan_time, lv_color_hex(COL_TEXT_MED), 0);

    make_m3e_btn(pages[1], LV_SYMBOL_REFRESH "  RESCAN STORAGE",
                 COL_PRIMARY, COL_ON_PRIMARY, 0, &roboto_40, on_rescan, 134, NULL);

    /* ==================== PAGE 2: LABS (EXPERIMENTAL) ==================== */
    lv_obj_t *c_ram = make_m3e_card(pages[2], COL_SURFACE);
    lv_obj_t *ram_t = lv_label_create(c_ram);
    lv_label_set_text(ram_t, LV_SYMBOL_CHARGE "  RAM Boot (Load & Unplug)");
    lv_obj_set_style_text_font(ram_t, &roboto_40, 0);
    lv_obj_set_style_text_color(ram_t, lv_color_hex(COL_PRIMARY), 0);

    lv_obj_t *ram_sub = lv_label_create(c_ram);
    lv_label_set_text(ram_sub, "Streams lite ROM into RAM via PC Stream, then lets you unplug USB completely.");
    lv_obj_set_style_text_font(ram_sub, &roboto_28, 0);
    lv_obj_set_style_text_color(ram_sub, lv_color_hex(COL_TEXT_MED), 0);
    lv_obj_set_width(ram_sub, lv_pct(100));

    lbl_ram_meminfo = lv_label_create(c_ram);
    lv_label_set_text(lbl_ram_meminfo, "RAM: checking /proc/meminfo...");
    lv_obj_set_style_text_font(lbl_ram_meminfo, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_ram_meminfo, lv_color_hex(COL_TERTIARY), 0);
    lv_obj_set_width(lbl_ram_meminfo, lv_pct(100));

    lv_obj_t *ram_sz_hdr = lv_label_create(c_ram);
    lv_label_set_text(ram_sz_hdr, "Virtual /data size in RAM (sparse):");
    lv_obj_set_style_text_font(ram_sz_hdr, &roboto_22, 0);
    lv_obj_set_style_text_color(ram_sz_hdr, lv_color_hex(COL_TEXT_MED), 0);

    lv_obj_t *ram_sz_row = lv_obj_create(c_ram);
    lv_obj_set_width(ram_sz_row, lv_pct(100));
    lv_obj_set_height(ram_sz_row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(ram_sz_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(ram_sz_row, 0, 0);
    lv_obj_set_style_pad_all(ram_sz_row, 0, 0);
    lv_obj_set_style_pad_column(ram_sz_row, 10, 0);
    lv_obj_set_flex_flow(ram_sz_row, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(ram_sz_row, LV_OBJ_FLAG_SCROLLABLE);

    const char *ram_sz_names[3] = { "512 MB", "1 GB", "1.5 GB" };
    init_m3e_transitions();
    for (int i = 0; i < 3; i++) {
        ram_sz_btns[i] = lv_button_create(ram_sz_row);
        lv_obj_set_height(ram_sz_btns[i], 84);
        lv_obj_set_flex_grow(ram_sz_btns[i], 1);
        lv_obj_set_style_radius(ram_sz_btns[i], 18, 0);
        lv_obj_set_style_transition(ram_sz_btns[i], &g_m3e_btn_tr, 0);
        lv_obj_set_style_shadow_width(ram_sz_btns[i], 0, 0);
        lv_obj_add_event_cb(ram_sz_btns[i], on_ram_sz_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        ram_sz_lbls[i] = lv_label_create(ram_sz_btns[i]);
        lv_label_set_text(ram_sz_lbls[i], ram_sz_names[i]);
        lv_obj_set_style_text_font(ram_sz_lbls[i], &roboto_28, 0);
        lv_obj_center(ram_sz_lbls[i]);
    }
    update_ram_sz_styles();

    bar_ram_prog = lv_bar_create(c_ram);
    lv_obj_set_width(bar_ram_prog, lv_pct(100));
    lv_obj_set_height(bar_ram_prog, 24);
    lv_bar_set_range(bar_ram_prog, 0, 100);
    lv_bar_set_value(bar_ram_prog, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(bar_ram_prog, lv_color_hex(COL_SURFACE_HIGHEST), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar_ram_prog, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(bar_ram_prog, 12, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar_ram_prog, lv_color_hex(COL_PRIMARY), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(bar_ram_prog, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(bar_ram_prog, 12, LV_PART_INDICATOR);
    lv_obj_add_flag(bar_ram_prog, LV_OBJ_FLAG_HIDDEN);

    lbl_ram_status = lv_label_create(c_ram);
    lv_label_set_text(lbl_ram_status, "Start usboot_stream.py with system-ram.img, vendor-ram.img, userdata-ram.img.");
    lv_obj_set_style_text_font(lbl_ram_status, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_ram_status, lv_color_hex(COL_TEXT_MED), 0);
    lv_obj_set_width(lbl_ram_status, lv_pct(100));

    /* Bright green Unplug Banner — revealed the instant RAM transfer hits 100% */
    ram_unplug_banner = lv_obj_create(c_ram);
    lv_obj_set_width(ram_unplug_banner, lv_pct(100));
    lv_obj_set_height(ram_unplug_banner, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(ram_unplug_banner, lv_color_hex(0x0F5223), 0);
    lv_obj_set_style_bg_opa(ram_unplug_banner, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ram_unplug_banner, 3, 0);
    lv_obj_set_style_border_color(ram_unplug_banner, lv_color_hex(COL_SECONDARY), 0);
    lv_obj_set_style_radius(ram_unplug_banner, 28, 0);
    lv_obj_set_style_pad_all(ram_unplug_banner, 28, 0);
    lv_obj_set_style_pad_row(ram_unplug_banner, 10, 0);
    lv_obj_set_flex_flow(ram_unplug_banner, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(ram_unplug_banner, LV_OBJ_FLAG_SCROLLABLE);

    lbl_ram_unplug = lv_label_create(ram_unplug_banner);
    lv_label_set_text(lbl_ram_unplug, LV_SYMBOL_OK "  SAFE TO UNPLUG USB CABLE NOW!");
    lv_obj_set_style_text_font(lbl_ram_unplug, &roboto_40, 0);
    lv_obj_set_style_text_color(lbl_ram_unplug, lv_color_hex(0xC4EED0), 0);
    lv_obj_set_width(lbl_ram_unplug, lv_pct(100));

    lv_obj_t *unplug_sub = lv_label_create(ram_unplug_banner);
    lv_label_set_text(unplug_sub, "ROM is resident in RAM. Unplug your USB cable, then tap Boot from RAM below.");
    lv_obj_set_style_text_font(unplug_sub, &roboto_28, 0);
    lv_obj_set_style_text_color(unplug_sub, lv_color_hex(0xE7F8EC), 0);
    lv_obj_set_width(unplug_sub, lv_pct(100));
    lv_obj_add_flag(ram_unplug_banner, LV_OBJ_FLAG_HIDDEN);

    btn_ram_load = make_m3e_btn(c_ram, LV_SYMBOL_DOWNLOAD "  LOAD ROM INTO RAM",
                                COL_PRIMARY, COL_ON_PRIMARY, 0, &roboto_40, on_ram_load_click, 140, &lbl_btn_ram_load);

    btn_ram_boot = make_m3e_btn(c_ram, LV_SYMBOL_PLAY "  BOOT FROM RAM NOW",
                                COL_SECONDARY, 0x003919, 0, &roboto_40, on_ram_boot_click, 140, NULL);
    lv_obj_add_flag(btn_ram_boot, LV_OBJ_FLAG_HIDDEN);

    /* Experimental Hardware & Boot Tweaks Card */
    lv_obj_t *c_exp = make_m3e_card(pages[2], COL_SURFACE_LOW);
    lv_obj_t *exp_t = lv_label_create(c_exp);
    lv_label_set_text(exp_t, LV_SYMBOL_SETTINGS "  Experimental Tweaks");
    lv_obj_set_style_text_font(exp_t, &roboto_40, 0);
    lv_obj_set_style_text_color(exp_t, lv_color_hex(COL_TERTIARY), 0);

    make_setting_row(c_exp, "CPU boot boost",
                     "Set performance governor on handoff",
                     cpu_boost_enabled, on_cpu_boost_sw);

    make_m3e_btn(c_exp, LV_SYMBOL_REFRESH "  USB / SCSI BUS KICK",
                 COL_SECONDARY_CONT, COL_ON_SEC_CONT, 0, &roboto_28, on_usb_kick_click, 114, NULL);

    lbl_labs_msg = lv_label_create(c_exp);
    lv_label_set_text(lbl_labs_msg, "Experimental features may evolve — RAM Boot keeps internal eMMC untouched.");
    lv_obj_set_style_text_font(lbl_labs_msg, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_labs_msg, lv_color_hex(COL_TEXT_MED), 0);
    lv_obj_set_width(lbl_labs_msg, lv_pct(100));

    /* ==================== PAGE 3: LOGS ==================== */
    lv_obj_remove_flag(pages[3], LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *chip_row = lv_obj_create(pages[3]);
    lv_obj_set_width(chip_row, lv_pct(100));
    lv_obj_set_height(chip_row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(chip_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(chip_row, 0, 0);
    lv_obj_set_style_pad_all(chip_row, 0, 0);
    lv_obj_set_style_pad_column(chip_row, 10, 0);
    lv_obj_set_flex_flow(chip_row, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(chip_row, LV_OBJ_FLAG_SCROLLABLE);

    const char *chip_names[3] = { "All", "Errors", "USB" };
    init_m3e_transitions();
    for (int i = 0; i < 3; i++) {
        chip_btns[i] = lv_button_create(chip_row);
        lv_obj_set_height(chip_btns[i], 96);
        lv_obj_set_flex_grow(chip_btns[i], 1);
        lv_obj_set_style_radius(chip_btns[i], 22, 0);
        lv_obj_set_style_transition(chip_btns[i], &g_m3e_btn_tr, 0);
        lv_obj_set_style_shadow_width(chip_btns[i], 0, 0);
        lv_obj_add_event_cb(chip_btns[i], on_chip_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        chip_lbls[i] = lv_label_create(chip_btns[i]);
        lv_label_set_text(chip_lbls[i], chip_names[i]);
        lv_obj_set_style_text_font(chip_lbls[i], &roboto_40, 0);
        lv_obj_center(chip_lbls[i]);
    }
    update_chip_styles();

    kmsg_scroll_box = lv_obj_create(pages[3]);
    lv_obj_set_width(kmsg_scroll_box, lv_pct(100));
    lv_obj_set_flex_grow(kmsg_scroll_box, 1);
    lv_obj_set_style_bg_color(kmsg_scroll_box, lv_color_hex(0x080D0D), 0);
    lv_obj_set_style_bg_opa(kmsg_scroll_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(kmsg_scroll_box, 0, 0);
    lv_obj_set_style_radius(kmsg_scroll_box, 32, 0);
    lv_obj_set_style_pad_all(kmsg_scroll_box, 26, 0);

    lbl_kmsg_view = lv_label_create(kmsg_scroll_box);
    lv_label_set_long_mode(lbl_kmsg_view, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl_kmsg_view, lv_pct(100));
    lv_label_set_text(lbl_kmsg_view, "Reading /dev/kmsg...");
    lv_obj_set_style_text_font(lbl_kmsg_view, &roboto_mono_20, 0);
    lv_obj_set_style_text_color(lbl_kmsg_view, lv_color_hex(COL_TEXT_HIGH), 0);
    lv_obj_set_style_text_line_space(lbl_kmsg_view, 6, 0);

    /* ==================== PAGE 4: SETTINGS ==================== */
    lv_obj_t *c_set = make_m3e_card(pages[4], COL_SURFACE_LOW);
    lv_obj_t *set_t = lv_label_create(c_set);
    lv_label_set_text(set_t, LV_SYMBOL_SETTINGS "  Boot Options");
    lv_obj_set_style_text_font(set_t, &roboto_40, 0);
    lv_obj_set_style_text_color(set_t, lv_color_hex(COL_PRIMARY), 0);

    make_setting_row(c_set, "Auto-boot",
                     "Boot USB or microSD automatically",
                     auto_boot, on_auto_sw);
    make_setting_row(c_set, "Skip eMMC probes",
                     "Avoid polling failing mmcblk0",
                     skip_emmc, on_emmc_sw);
    make_setting_row(c_set, "LiveBoot overlay",
                     "Show scrolling kernel logs on fb0",
                     liveboot_enabled, on_liveboot_sw);
    make_setting_row(c_set, "Haptic feedback",
                     "Tactile vibration on touch",
                     haptics_enabled, on_haptics_sw);

    lv_obj_t *c_pwr = make_m3e_card(pages[4], COL_SURFACE_LOW);
    lv_obj_t *pwr_t = lv_label_create(c_pwr);
    lv_label_set_text(pwr_t, LV_SYMBOL_POWER "  Power & Reboot");
    lv_obj_set_style_text_font(pwr_t, &roboto_40, 0);
    lv_obj_set_style_text_color(pwr_t, lv_color_hex(COL_TEXT_HIGH), 0);

    make_m3e_btn(c_pwr, "REBOOT FASTBOOT",
                 COL_SECONDARY_CONT, COL_ON_SEC_CONT, 0, &roboto_40, on_fastboot, 128, NULL);
    make_m3e_btn(c_pwr, "REBOOT RECOVERY",
                 COL_TERTIARY_CONT, 0xD3E4FF, 0, &roboto_40, on_recovery, 128, NULL);
    make_m3e_btn(c_pwr, "POWER OFF",
                 COL_ERROR_CONT, COL_ON_ERROR_CONT, 0, &roboto_40, on_poweroff, 128, NULL);

    /* ---- M3E Bottom Navigation Bar (5 Tabs with Pill Active Indicator) ---- */
    lv_obj_t *navbar = lv_obj_create(scr);
    lv_obj_set_pos(navbar, 0, scr_h - navbar_h);
    lv_obj_set_size(navbar, scr_w, navbar_h);
    lv_obj_set_style_bg_color(navbar, lv_color_hex(COL_SURFACE), 0);
    lv_obj_set_style_bg_opa(navbar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(navbar, 0, 0);
    lv_obj_set_style_radius(navbar, 0, 0);
    lv_obj_set_style_pad_all(navbar, 0, 0);
    lv_obj_set_style_pad_column(navbar, 0, 0);
    lv_obj_set_flex_flow(navbar, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(navbar, LV_OBJ_FLAG_SCROLLABLE);

    const char *tab_icons[5] = { LV_SYMBOL_POWER, LV_SYMBOL_DRIVE, LV_SYMBOL_CHARGE, LV_SYMBOL_LIST, LV_SYMBOL_SETTINGS };
    const char *tab_names[5] = { "Boot", "Storage", "Labs", "Logs", "Settings" };

    for (int i = 0; i < 5; i++) {
        nav_btns[i] = lv_button_create(navbar);
        lv_obj_set_flex_grow(nav_btns[i], 1);
        lv_obj_set_height(nav_btns[i], navbar_h);
        lv_obj_set_style_bg_opa(nav_btns[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(nav_btns[i], 0, 0);
        lv_obj_set_style_radius(nav_btns[i], 0, 0);
        lv_obj_set_style_shadow_width(nav_btns[i], 0, 0);
        lv_obj_set_style_pad_all(nav_btns[i], 0, 0);
        lv_obj_remove_flag(nav_btns[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(nav_btns[i], on_nav_event, LV_EVENT_ALL, (void *)(intptr_t)i);

        /* M3E Active Pill Indicator behind icon */
        nav_inds[i] = lv_obj_create(nav_btns[i]);
        lv_obj_set_size(nav_inds[i], 138, 72);
        lv_obj_align(nav_inds[i], LV_ALIGN_CENTER, 0, -24);
        lv_obj_set_style_bg_color(nav_inds[i], lv_color_hex(COL_PRIMARY_CONT), 0);
        lv_obj_set_style_bg_opa(nav_inds[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(nav_inds[i], 0, 0);
        lv_obj_set_style_radius(nav_inds[i], 36, 0);
        lv_obj_remove_flag(nav_inds[i], LV_OBJ_FLAG_CLICKABLE);

        /* Soft tonal pill state-layer on press/hold */
        nav_ripples[i] = lv_obj_create(nav_btns[i]);
        lv_obj_set_size(nav_ripples[i], 138, 72);
        lv_obj_align(nav_ripples[i], LV_ALIGN_CENTER, 0, -24);
        lv_obj_set_style_bg_color(nav_ripples[i], lv_color_hex(COL_PRIMARY), 0);
        lv_obj_set_style_bg_opa(nav_ripples[i], LV_OPA_20, 0);
        lv_obj_set_style_border_width(nav_ripples[i], 0, 0);
        lv_obj_set_style_radius(nav_ripples[i], 36, 0);
        lv_obj_remove_flag(nav_ripples[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(nav_ripples[i], LV_OBJ_FLAG_HIDDEN);

        nav_icons[i] = lv_label_create(nav_btns[i]);
        lv_label_set_text(nav_icons[i], tab_icons[i]);
        lv_obj_set_style_text_font(nav_icons[i], &roboto_40, 0);
        lv_obj_align(nav_icons[i], LV_ALIGN_CENTER, 0, -24);

        nav_labels[i] = lv_label_create(nav_btns[i]);
        lv_label_set_text(nav_labels[i], tab_names[i]);
        lv_obj_set_style_text_font(nav_labels[i], &roboto_22, 0);
        lv_obj_align(nav_labels[i], LV_ALIGN_CENTER, 0, 44);
    }

    switch_tab(0);
}

/* ==================== Main PID 1 Entry ==================== */

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    /* vince_defconfig has CONFIG_DEVTMPFS=n, so mount tmpfs and mknod devices */
    mount("tmpfs", "/dev", "tmpfs", 0, "mode=0755");
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);

    mknod("/dev/kmsg", S_IFCHR | 0644, makedev(1, 11));
    ui_kmsg_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);

    mkdir("/dev/graphics", 0755);
    mknod("/dev/graphics/fb0", S_IFCHR | 0660, makedev(29, 0));
    mknod("/dev/fb0", S_IFCHR | 0660, makedev(29, 0));

    mkdir("/dev/input", 0755);
    for (int i = 0; i < 8; i++) {
        char ev[32];
        snprintf(ev, sizeof(ev), "/dev/input/event%d", i);
        mknod(ev, S_IFCHR | 0660, makedev(13, 64 + i));
    }

    lv_init();
    lv_tick_set_cb(millis);

    lv_display_t *disp = fast_fb_create("/dev/graphics/fb0");
    if (!disp) {
        disp = lv_linux_fbdev_create();
        lv_linux_fbdev_set_file(disp, "/dev/graphics/fb0");
        lv_linux_fbdev_set_force_refresh(disp, true);
    }

    for (int i = 0; i < 8; i++) {
        char ev[32], sys_ev[64];
        snprintf(sys_ev, sizeof(sys_ev), "/sys/class/input/event%d", i);
        if (access(sys_ev, F_OK) == 0) {
            snprintf(ev, sizeof(ev), "/dev/input/event%d", i);
            lv_indev_t *indev = lv_evdev_create(LV_INDEV_TYPE_POINTER, ev);
            if (indev) {
                lv_timer_t *t = lv_indev_get_read_timer(indev);
                if (t) lv_timer_set_period(t, 8);
            }
        }
    }

    build_ui(disp);
    refresh_battery_info();
    refresh_emmc_info(1);
    refresh_storage_list();
    poll_kmsg_ui();
    lv_timer_handler(); /* Paint frame 1 immediately before any USB/SD mount probes */

    uint32_t last = 0;
    int prev_usb_ok = -1;
    int prev_sd_ok = -1;
    while (action == 0) {
        uint32_t next_ms = lv_timer_handler();
        uint32_t now = millis();
        if (now - last >= 500) {
            last = now;

            refresh_battery_info();
            if (!skip_emmc) refresh_emmc_info(1);

            int usb_ok = sysfs_block_exists("sda1");
            int sd_ok = sysfs_block_exists("mmcblk1p1");

            if (usb_ok != prev_usb_ok) {
                prev_usb_ok = usb_ok;
                lv_label_set_text(lbl_usb_status,
                                  usb_ok ? "/dev/sda1 — Connected & Bootable"
                                         : "/dev/sda1 — Not connected");
                lv_obj_set_style_text_color(lbl_usb_status,
                                            lv_color_hex(usb_ok ? COL_SECONDARY : COL_TEXT_MED), 0);
                lv_obj_set_style_bg_color(btn_usb,
                                          lv_color_hex(usb_ok ? COL_PRIMARY : COL_BTN_OFF), 0);
                lv_obj_set_style_text_color(lbl_btn_usb,
                                            lv_color_hex(usb_ok ? COL_ON_PRIMARY : COL_TEXT_MED), 0);
                if (usb_ok) {
                    char rom_txt[160];
                    probe_rom_info("sda1", rom_txt, sizeof(rom_txt));
                    if (lbl_usb_rom) {
                        lv_label_set_text(lbl_usb_rom, rom_txt);
                        lv_obj_remove_flag(lbl_usb_rom, LV_OBJ_FLAG_HIDDEN);
                    }
                    refresh_profiles(0);
                } else {
                    if (lbl_usb_rom) lv_obj_add_flag(lbl_usb_rom, LV_OBJ_FLAG_HIDDEN);
                    if (usb_prof_row) lv_obj_add_flag(usb_prof_row, LV_OBJ_FLAG_HIDDEN);
                }
            }

            if (sd_ok != prev_sd_ok) {
                prev_sd_ok = sd_ok;
                lv_label_set_text(lbl_sd_status,
                                  sd_ok ? "/dev/mmcblk1p1 — Inserted & Bootable"
                                        : "/dev/mmcblk1p1 — Not inserted");
                lv_obj_set_style_text_color(lbl_sd_status,
                                            lv_color_hex(sd_ok ? COL_SECONDARY : COL_TEXT_MED), 0);
                lv_obj_set_style_bg_color(btn_sd,
                                          lv_color_hex(sd_ok ? COL_PRIMARY : COL_BTN_OFF), 0);
                lv_obj_set_style_text_color(lbl_btn_sd,
                                            lv_color_hex(sd_ok ? COL_ON_PRIMARY : COL_TEXT_MED), 0);
                if (sd_ok) {
                    char rom_txt[160];
                    probe_rom_info("mmcblk1p1", rom_txt, sizeof(rom_txt));
                    if (lbl_sd_rom) {
                        lv_label_set_text(lbl_sd_rom, rom_txt);
                        lv_obj_remove_flag(lbl_sd_rom, LV_OBJ_FLAG_HIDDEN);
                    }
                    refresh_profiles(1);
                } else {
                    if (lbl_sd_rom) lv_obj_add_flag(lbl_sd_rom, LV_OBJ_FLAG_HIDDEN);
                    if (sd_prof_row) lv_obj_add_flag(sd_prof_row, LV_OBJ_FLAG_HIDDEN);
                }
            }

            if (active_tab == 1) {
                refresh_storage_list();
            } else if (active_tab == 3) {
                poll_kmsg_ui();
                render_kmsg_view();
            }

            if (auto_boot && usb_ok) action = 1;
            else if (auto_boot && sd_ok) action = 2;
        }
        uint32_t sleep_ms = next_ms < 1 ? 1 : (next_ms > 8 ? 8 : next_ms);
        usleep(sleep_ms * 1000U);
    }

    fast_fb_destroy();

    if (ui_kmsg_fd >= 0) {
        close(ui_kmsg_fd);
        ui_kmsg_fd = -1;
    }

    if (action == 3) {
        sync();
        syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_RESTART2, "bootloader");
        reboot(RB_AUTOBOOT);
    }
    if (action == 4) {
        sync();
        syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_RESTART2, "recovery");
        reboot(RB_AUTOBOOT);
    }
    if (action == 5) {
        sync();
        reboot(RB_POWER_OFF);
        for (;;) sleep(1);
    }

    /* Apply optional Experimental CPU performance boost before Android init */
    apply_cpu_boost();

    /* Selected userdata partition for multi-profile dualboot (p4..p7) */
    char usb_data_dev[32], sd_data_dev[32];
    snprintf(usb_data_dev, sizeof(usb_data_dev), "/dev/block/sda%d", 4 + usb_profile_idx);
    snprintf(sd_data_dev, sizeof(sd_data_dev), "/dev/block/mmcblk1p%d", 4 + sd_profile_idx);

    const char *sys_fs = (action == 8 && pc_ram_sys_is_erofs) ? "erofs" : "ext4";
    const char *vnd_fs = (action == 8 && pc_ram_vnd_is_erofs) ? "erofs" : "ext4";

    /* Patch /etc/fstab.qcom on vendor partition so second_stage_init mount_all uses USB/SD/PC Stream/RAM + RO internal modem/dsp/persist.
     * Skipped for action == 7 (Continue Normal Boot) or read-only EROFS vendor. */
    if (action == 1 || action == 2 || action == 6 || (action == 8 && !pc_ram_vnd_is_erofs)) {
        const char *vdev = (action == 6 || action == 8) ? "/dev/loop1"
                         : ((action == 1) ? "/dev/sda2_v" : "/dev/sd2_v");
        if (action == 1) {
            mknod("/dev/sda2_v", S_IFBLK | 0600, makedev(8, 2));
        } else if (action == 2) {
            char dev_s[32];
            unsigned int maj = 0, min = 0;
            read_sysfs("/sys/class/block/mmcblk1p2/dev", dev_s, sizeof(dev_s));
            if (sscanf(dev_s, "%u:%u", &maj, &min) == 2) {
                unlink("/dev/sd2_v");
                mknod("/dev/sd2_v", S_IFBLK | 0600, makedev(maj, min));
            }
        }
        mkdir("/tmp_v", 0755);
        int v_mnt_rc = mount(vdev, "/tmp_v", "ext4", 0, NULL);
        int v_fstab_len = -1;
        int v_fstab_rewrote = 0;
        if (v_mnt_rc == 0) {
            char vfstab[1024];
            const char *vp1 = (action == 6 || action == 8) ? "/dev/block/loop0"
                            : ((action == 1) ? "/dev/block/by-name/system" : "/dev/block/mmcblk1p1");
            const char *vp2 = (action == 6 || action == 8) ? "/dev/block/loop1"
                            : ((action == 1) ? "/dev/block/by-name/vendor" : "/dev/block/mmcblk1p2");
            const char *vp4 = (action == 6 || action == 8) ? "/dev/block/loop2"
                            : ((action == 1) ? usb_data_dev : sd_data_dev);
            int vlen = snprintf(vfstab, sizeof(vfstab),
                     "%s /system %s ro,barrier=1 wait,first_stage_mount\n"
                     "%s /vendor %s ro,barrier=1 wait,first_stage_mount\n"
                     "%s /data ext4 noatime,nosuid,nodev,barrier=1 latemount,wait\n"
                     "/dev/block/bootdevice/by-name/modem /vendor/firmware_mnt vfat ro,shortname=lower,uid=1000,gid=1000,dmask=227,fmask=337,context=u:object_r:firmware_file:s0 wait\n"
                     "/dev/block/bootdevice/by-name/dsp /vendor/dsp ext4 ro,nosuid,nodev,noload,barrier=1 wait\n"
                     "/dev/block/bootdevice/by-name/persist /mnt/vendor/persist ext4 ro,nosuid,nodev,noload,barrier=1 wait\n",
                     vp1, sys_fs, vp2, vnd_fs, vp4);
            char existing[1024];
            ssize_t er = -1;
            int rfd = open("/tmp_v/etc/fstab.qcom", O_RDONLY);
            if (rfd >= 0) {
                er = read(rfd, existing, sizeof(existing) - 1);
                close(rfd);
            }
            if (er == vlen && memcmp(existing, vfstab, (size_t)vlen) == 0) {
                v_fstab_len = (int)er;
            } else {
                int vfd = open("/tmp_v/etc/fstab.qcom", O_WRONLY | O_CREAT | O_TRUNC, 0644);
                if (vfd >= 0) {
                    ssize_t wr = write(vfd, vfstab, (size_t)vlen);
                    fsync(vfd);
                    close(vfd);
                    v_fstab_len = (int)wr;
                    v_fstab_rewrote = 1;
                }
            }
            sync();
            umount("/tmp_v");
        }
        rmdir("/tmp_v");
        if (action == 8) {
            int d_mnt_rc = -1, d_mnt_err = 0;
            mkdir("/tmp_d", 0755);
            d_mnt_rc = mount("/dev/loop2", "/tmp_d", "ext4", 0, NULL);
            if (d_mnt_rc == 0) umount("/tmp_d");
            else d_mnt_err = errno;
            rmdir("/tmp_d");
            char pmsg[200];
            int plen = snprintf(pmsg, sizeof(pmsg),
                                "[USBoot-PreInit] v_mnt=%d fstab_len=%d rewrote=%d d_mnt=%d(err=%d)\n",
                                v_mnt_rc, v_fstab_len, v_fstab_rewrote, d_mnt_rc, d_mnt_err);
            int klog = open("/dev/kmsg", O_WRONLY);
            if (klog >= 0) { write(klog, pmsg, (size_t)plen); close(klog); }
        }
    }

    /* Write dynamic fstab.qcom for first_stage_init before execve("/init.real") */
    const char *p1 = (action == 7) ? "/dev/block/bootdevice/by-name/system"
                   : ((action == 6 || action == 8) ? "/dev/block/loop0"
                   : ((action == 1) ? "/dev/block/by-name/system" : "/dev/block/mmcblk1p1"));
    const char *p2 = (action == 7) ? "/dev/block/bootdevice/by-name/vendor"
                   : ((action == 6 || action == 8) ? "/dev/block/loop1"
                   : ((action == 1) ? "/dev/block/by-name/vendor" : "/dev/block/mmcblk1p2"));
    const char *p4 = (action == 7) ? "/dev/block/bootdevice/by-name/userdata"
                   : ((action == 6 || action == 8) ? "/dev/block/loop2"
                   : ((action == 1) ? usb_data_dev : sd_data_dev));
    char fstab_buf[512];
    snprintf(fstab_buf, sizeof(fstab_buf),
             "%s /system %s ro,barrier=1 wait,first_stage_mount\n"
             "%s /vendor %s ro,barrier=1 wait,first_stage_mount\n"
             "%s /data ext4 noatime,nosuid,nodev,barrier=1 wait\n",
             p1, sys_fs, p2, vnd_fs, p4);

    mkdir("/system/etc", 0755);
    const char *fstab_paths[2] = { "/fstab.qcom", "/system/etc/fstab.qcom" };
    for (int i = 0; i < 2; i++) {
        int fd = open(fstab_paths[i], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            write(fd, fstab_buf, strlen(fstab_buf));
            close(fd);
        }
    }

    /* Mount sda3 (FAT32 USBOOTLOG) at /mnt (which exists in /system for SwitchRoot MS_MOVE) */
    int log_mounted = 0;
    if (action != 6 && action != 7 && action != 8) {
        mknod("/dev/sda3_log", S_IFBLK | 0600, makedev(8, 3));
        mkdir("/mnt", 0755);
        log_mounted = (mount("/dev/sda3_log", "/mnt", "vfat", 0, "flush") == 0);
    }
    if (log_mounted || liveboot_enabled || pc_net_ready) {
        int kfd = open("/proc/kmsg", O_RDONLY | O_NONBLOCK);
        if (log_mounted) {
            int lfd = open("/mnt/usboot_kmsg.txt", O_WRONLY | O_CREAT | O_TRUNC | O_SYNC, 0644);
            if (lfd >= 0) {
                const char *hdr = "=== USBoot starting /init.real ===\n";
                write(lfd, hdr, strlen(hdr));
                if (kfd >= 0) {
                    char kbuf[4096];
                    ssize_t n;
                    while ((n = read(kfd, kbuf, sizeof(kbuf))) > 0) {
                        write(lfd, kbuf, (size_t)n);
                    }
                }
                const char *hdr2 = "=== Handing off to /init.real now ===\n";
                write(lfd, hdr2, strlen(hdr2));
                fsync(lfd);
                close(lfd);
            }
        }

        /* Dedicated zero-latency UDP /dev/kmsg streamer (never blocked by fb0 vsync!) */
        if (pc_net_ready) {
            int ukfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
            if (ukfd >= 0) lseek(ukfd, 0, SEEK_END);
            if (fork() == 0) {
                setsid();
                if (pc_netns_fd >= 0) setns(pc_netns_fd, CLONE_NEWNET);
                for (int fd = 3; fd < 64; fd++) {
                    if (fd != ukfd) close(fd);
                }
                int usock = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
                struct pollfd upfd;
                upfd.fd = ukfd;
                upfd.events = POLLIN;
                char ubuf[4096];
                while (ukfd >= 0 && usock >= 0) {
                    ssize_t un = read(ukfd, ubuf, sizeof(ubuf) - 1);
                    if (un > 0) {
                        pc_send_udp_log(usock, ubuf, (size_t)un);
                    } else if (un < 0 && errno == EPIPE) {
                        continue;
                    } else {
                        poll(&upfd, 1, 200);
                    }
                }
                _exit(0);
            }
            if (ukfd >= 0) close(ukfd);

            /* Background logcat crash/error UDP streamer (runs in private netns) */
            if (fork() == 0) {
                setsid();
                if (pc_netns_fd >= 0) setns(pc_netns_fd, CLONE_NEWNET);
                for (int fd = 3; fd < 64; fd++) close(fd);
                int usock = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
                sleep(3);
                mkdir("/p_lc", 0755);
                mount("proc", "/p_lc", "proc", 0, NULL);
                while (access("/p_lc/1/root/system/bin/logcat", X_OK) != 0 ||
                       access("/p_lc/1/root/dev/socket/logdr", F_OK) != 0) {
                    usleep(500000);
                }
                if (chroot("/p_lc/1/root") == 0 && chdir("/") == 0) {
                    const char *okm = "[LOGCAT] Connected to Android root & logdr (debug shell on :10811)\n";
                    if (usock >= 0) pc_send_udp_log(usock, okm, strlen(okm));
                }
                gid_t grps[] = { 1007, 1000, 2000, 3003 };
                setgroups(4, grps);

                /* Lightweight USB-only root debug shell on 192.168.42.2:10811 */
                if (fork() == 0) {
                    if (usock >= 0) close(usock);
                    int sfd = socket(AF_INET, SOCK_STREAM, 0);
                    int one = 1;
                    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
                    struct sockaddr_in sa;
                    memset(&sa, 0, sizeof(sa));
                    sa.sin_family = AF_INET;
                    sa.sin_port = htons(10811);
                    sa.sin_addr.s_addr = INADDR_ANY;
                    if (bind(sfd, (struct sockaddr *)&sa, sizeof(sa)) == 0 && listen(sfd, 4) == 0) {
                        for (;;) {
                            int cfd = accept(sfd, NULL, NULL);
                            if (cfd < 0) continue;
                            pid_t spid = fork();
                            if (spid == 0) {
                                close(sfd);
                                dup2(cfd, 0);
                                dup2(cfd, 1);
                                dup2(cfd, 2);
                                if (cfd > 2) close(cfd);
                                char *sh_argv[] = { "/system/bin/sh", NULL };
                                char *sh_envp[] = {
                                    "PATH=/system/bin:/system/xbin:/vendor/bin",
                                    "ANDROID_ROOT=/system",
                                    "ANDROID_DATA=/data",
                                    NULL
                                };
                                execve("/system/bin/sh", sh_argv, sh_envp);
                                _exit(127);
                            }
                            close(cfd);
                            while (waitpid(-1, NULL, WNOHANG) > 0) {}
                        }
                    }
                    _exit(0);
                }
                for (;;) {
                    sleep(15);
                    int pfd[2];
                    if (pipe(pfd) == 0) {
                        pid_t lpid = fork();
                        if (lpid == 0) {
                            dup2(pfd[1], 1);
                            dup2(pfd[1], 2);
                            close(pfd[0]);
                            close(pfd[1]);
                            if (usock >= 0) close(usock);
                            char *argv[] = {
                                "/system/bin/logcat", "-d", "-b", "all", "-v", "brief", "-t", "100", "*:E", NULL
                            };
                            execv("/system/bin/logcat", argv);
                            dprintf(2, "execv logcat failed: %s\n", strerror(errno));
                            _exit(127);
                        }
                        close(pfd[1]);
                        FILE *fp = fdopen(pfd[0], "r");
                        int lines = 0;
                        if (fp) {
                            char lbuf[1024], obuf[1080];
                            while (fgets(lbuf, sizeof(lbuf), fp)) {
                                lines++;
                                int n = snprintf(obuf, sizeof(obuf), "[LOGCAT] %s", lbuf);
                                if (n > 0 && usock >= 0) pc_send_udp_log(usock, obuf, (size_t)n);
                            }
                            fclose(fp);
                        } else {
                            close(pfd[0]);
                        }
                        int wst = 0;
                        if (lpid > 0) waitpid(lpid, &wst, 0);
                        if (lines == 0 && usock >= 0) {
                            char sbuf[128];
                            int sn = snprintf(sbuf, sizeof(sbuf), "[LOGCAT] dump 0 lines (status=0x%x)\n", wst);
                            if (sn > 0) pc_send_udp_log(usock, sbuf, (size_t)sn);
                        }
                    }
                }
                _exit(0);
            }
        }

        int dkfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
        if (dkfd >= 0) lseek(dkfd, 0, SEEK_END);

        if (fork() == 0) {
            setsid();
            for (int fd = 3; fd < 64; fd++) {
                if (fd != dkfd) close(fd);
            }
            liveboot_t lb;
            memset(&lb, 0, sizeof(lb));
            lb.fbfd = -1;
            if (liveboot_enabled) {
                lb_init(&lb, "/dev/graphics/fb0");
            }
            int afd = -1;
            if (log_mounted) {
                chdir("/mnt");
                afd = open("usboot_kmsg.txt", O_WRONLY | O_APPEND | O_CREAT | O_SYNC, 0644);
            }
            int udp_sock = -1; /* dedicated zero-latency UDP streamer handles kmsg -> PC */
            {
                char msg[128];
                int mlen = snprintf(msg, sizeof(msg),
                                    "=== Child logger alive (dkfd=%d, liveboot=%d, udp=%d) ===\n",
                                    dkfd, liveboot_enabled, udp_sock >= 0);
                if (afd >= 0) {
                    write(afd, msg, (size_t)mlen);
                    fsync(afd);
                }
                pc_send_udp_log(udp_sock, msg, (size_t)mlen);
                if (lb.active) {
                    lb_append_line(&lb, msg, (size_t)mlen);
                    lb_flush(&lb);
                }
            }
            if (dkfd >= 0) {
                char kbuf[4096];
                uint32_t last_hb = millis();
                int hb_sec = 0;
                struct pollfd pfd;
                pfd.fd = dkfd;
                pfd.events = POLLIN;
                while (1) {
                    ssize_t n = read(dkfd, kbuf, sizeof(kbuf) - 1);
                    if (n > 0) {
                        int dirty = 0;
                        do {
                            kbuf[n] = '\0';
                            if (afd >= 0) {
                                write(afd, kbuf, (size_t)n);
                                dirty = 1;
                            }
                            pc_send_udp_log(udp_sock, kbuf, (size_t)n);
                            if (lb.active) {
                                if (strstr(kbuf, "starting service 'surfaceflinger'") ||
                                    strstr(kbuf, "starting service 'bootanim'")) {
                                    lb_close(&lb);
                                } else {
                                    lb_append_line(&lb, kbuf, (size_t)n);
                                }
                            }
                        } while ((n = read(dkfd, kbuf, sizeof(kbuf) - 1)) > 0);
                        if (afd >= 0 && dirty) fsync(afd);
                        if (lb.active) lb_flush(&lb);
                    } else if (n < 0 && errno == EPIPE) {
                        continue;
                    } else {
                        poll(&pfd, 1, 200);
                        uint32_t now = millis();
                        if (now - last_hb >= 2000) {
                            last_hb = now;
                            hb_sec += 2;
                            char hb[64];
                            int hlen = snprintf(hb, sizeof(hb), "=== LiveBoot alive +%ds ===\n", hb_sec);
                            if (afd >= 0) {
                                write(afd, hb, (size_t)hlen);
                                fsync(afd);
                            }
                            pc_send_udp_log(udp_sock, hb, (size_t)hlen);
                            if (lb.active) {
                                lb_append_line(&lb, hb, (size_t)hlen);
                                lb_flush(&lb);
                            }
                        }
                    }
                }
            }
            _exit(0);
        }
        usleep(150000);
        if (kfd >= 0) close(kfd);
    }

    /* Mount writable tmpfs on /metadata (exists in system.img so SwitchRoot MS_MOVEs it before early-init aconfigd) */
    mkdir("/metadata", 0755);
    mount("tmpfs", "/metadata", "tmpfs", MS_NOSUID | MS_NODEV, "size=64m,mode=0755");

    /* Detach /sys, /proc, /dev cleanly (keep /debug_ramdisk, /config & /metadata mounted so SwitchRoot MS_MOVEs them cleanly) */
    for (int fd = 3; fd < 64; fd++) close(fd);
    umount2("/sys", MNT_DETACH);
    umount2("/proc", MNT_DETACH);
    umount2("/dev", MNT_DETACH);
    char *init_argv[] = { "/init", NULL };
    char *init_envp[] = { NULL };
    execve("/init.real", init_argv, init_envp);
    return 1;
}
