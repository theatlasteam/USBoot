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

/* Material Design 2 Dark Theme Palette */
#define COL_BG          0x121212
#define COL_SURFACE_1   0x181818
#define COL_CARD        0x222222
#define COL_APPBAR      0x272727
#define COL_NAVBAR      0x2D2D2D
#define COL_PRIMARY     0xBB86FC
#define COL_PRIMARY_BG  0x332940
#define COL_SECONDARY   0x03DAC6
#define COL_ERROR       0xCF6679
#define COL_TEXT_HIGH   0xE8E8E8
#define COL_TEXT_MED    0xA0A0A0
#define COL_TEXT_DARK   0x121212
#define COL_BORDER      0x383838
#define COL_BTN_OFF     0x383838

/* ==================== High-FPS Atomic Framebuffer Driver ==================== */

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
    }

    /* Commit to hardware panel ONCE per frame to eliminate top-to-bottom strip wiping */
    if (lv_display_flush_is_last(disp)) {
        int next_page = g_fb.double_buf ? (1 - g_fb.cur_page) : 0;
        uint32_t y_off = (uint32_t)next_page * g_fb.h;
        uint8_t *page_ptr = g_fb.fb_mem + (size_t)y_off * g_fb.finfo.line_length;

        if (g_fb.finfo.line_length == g_fb.row_bytes) {
            memcpy(page_ptr, g_fb.shadow, (size_t)g_fb.h * g_fb.row_bytes);
        } else {
            for (uint32_t y = 0; y < g_fb.h; y++) {
                memcpy(page_ptr + (size_t)y * g_fb.finfo.line_length,
                       g_fb.shadow + (size_t)y * g_fb.row_bytes,
                       g_fb.row_bytes);
            }
        }

        g_fb.vinfo.xoffset = 0;
        g_fb.vinfo.yoffset = y_off;
        g_fb.vinfo.activate |= FB_ACTIVATE_NOW | FB_ACTIVATE_FORCE;
        ioctl(g_fb.fbfd, FBIOPUT_VSCREENINFO, &g_fb.vinfo);
        ioctl(g_fb.fbfd, FBIOPAN_DISPLAY, &g_fb.vinfo);
        g_fb.cur_page = next_page;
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

/* Actions: 1=boot USB, 2=boot SD, 3=fastboot, 4=recovery, 5=poweroff, 6=PC Stream */
static volatile int action = 0;
static int auto_boot = 0;
static int skip_emmc = 1;
static int liveboot_enabled = 1;
static int active_tab = 0;
static int pc_net_ready = 0;

/* AppBar & Navigation */
static lv_obj_t *lbl_appbar_title = NULL;
static lv_obj_t *pages[4] = { NULL, NULL, NULL, NULL };
static lv_obj_t *nav_btns[4] = { NULL, NULL, NULL, NULL };
static lv_obj_t *nav_ripples[4] = { NULL, NULL, NULL, NULL };
static lv_obj_t *nav_icons[4] = { NULL, NULL, NULL, NULL };
static lv_obj_t *nav_labels[4] = { NULL, NULL, NULL, NULL };
static lv_obj_t *nav_inds[4] = { NULL, NULL, NULL, NULL };

/* Boot Page Widgets */
static lv_obj_t *lbl_emmc_badge = NULL;
static lv_obj_t *lbl_emmc_summary = NULL;
static lv_obj_t *lbl_usb_status = NULL;
static lv_obj_t *lbl_sd_status = NULL;
static lv_obj_t *btn_usb = NULL;
static lv_obj_t *lbl_btn_usb = NULL;
static lv_obj_t *btn_sd = NULL;
static lv_obj_t *lbl_btn_sd = NULL;
static lv_obj_t *lbl_pc_status = NULL;
static lv_obj_t *lbl_boot_msg = NULL;

/* Storage Page Widgets */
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
                                  : (strcmp(names[i], "sda2") == 0 ? " [VND]"
                                     : (strcmp(names[i], "sda3") == 0 ? " [LOG]"
                                        : (strcmp(names[i], "sda4") == 0 ? " [DATA]" : "")));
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
    static const char *titles[4] = { "USBoot", "Storage", "Kernel Logs", "Settings" };
    active_tab = idx;
    if (lbl_appbar_title) lv_label_set_text(lbl_appbar_title, titles[idx]);

    for (int i = 0; i < 4; i++) {
        if (pages[i]) {
            if (i == idx) lv_obj_remove_flag(pages[i], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(pages[i], LV_OBJ_FLAG_HIDDEN);
        }
        lv_color_t c = lv_color_hex(i == idx ? COL_PRIMARY : COL_TEXT_MED);
        if (nav_icons[i]) lv_obj_set_style_text_color(nav_icons[i], c, 0);
        if (nav_labels[i]) lv_obj_set_style_text_color(nav_labels[i], c, 0);
        if (nav_inds[i]) {
            if (i == idx) lv_obj_remove_flag(nav_inds[i], LV_OBJ_FLAG_HIDDEN);
            else lv_obj_add_flag(nav_inds[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    if (idx == 1) {
        refresh_emmc_info(0);
        refresh_storage_list();
    } else if (idx == 2) {
        poll_kmsg_ui();
        logs_dirty = 1;
        render_kmsg_view();
    }
}

static void on_nav_event(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= 4) return;

    if (code == LV_EVENT_PRESSED) {
        if (nav_ripples[idx]) lv_obj_remove_flag(nav_ripples[idx], LV_OBJ_FLAG_HIDDEN);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (nav_ripples[idx]) lv_obj_add_flag(nav_ripples[idx], LV_OBJ_FLAG_HIDDEN);
    } else if (code == LV_EVENT_CLICKED) {
        switch_tab(idx);
    }
}

static void update_chip_styles(void) {
    for (int i = 0; i < 3; i++) {
        int active = (i == log_filter);
        lv_obj_set_style_bg_color(chip_btns[i],
                                  lv_color_hex(active ? COL_PRIMARY : COL_APPBAR), 0);
        lv_obj_set_style_border_color(chip_btns[i],
                                      lv_color_hex(active ? COL_PRIMARY : COL_BORDER), 0);
        lv_obj_set_style_text_color(chip_lbls[i],
                                    lv_color_hex(active ? COL_TEXT_DARK : COL_TEXT_HIGH), 0);
    }
}

static void on_chip_click(lv_event_t *e) {
    int f = (int)(intptr_t)lv_event_get_user_data(e);
    if (f >= 0 && f < 3) {
        log_filter = f;
        update_chip_styles();
        logs_dirty = 1;
        render_kmsg_view();
    }
}

static void on_usb_boot(lv_event_t *e) {
    (void)e;
    if (sysfs_block_exists("sda1")) {
        lv_label_set_text(lbl_boot_msg, "Booting LineageOS from USB (/dev/sda1)...");
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_SECONDARY), 0);
        action = 1;
    } else {
        lv_label_set_text(lbl_boot_msg, "USB drive not found (/dev/sda1 missing). Connect OTG drive.");
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_ERROR), 0);
    }
}

static void on_sd_boot(lv_event_t *e) {
    (void)e;
    if (sysfs_block_exists("mmcblk1p1")) {
        lv_label_set_text(lbl_boot_msg, "Booting from microSD (/dev/mmcblk1p1)...");
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_SECONDARY), 0);
        action = 2;
    } else {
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
        pc_send_ui_log("PC Stream connected & loop0/1/2 attached. Booting /init.real...");
        lv_label_set_text(lbl_boot_msg, "PC Stream connected! Booting LineageOS from PC...");
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_SECONDARY), 0);
        action = 6;
    } else {
        pc_send_ui_log(msg);
        lv_label_set_text(lbl_boot_msg, msg);
        lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_ERROR), 0);
    }
}

static void on_rescan(lv_event_t *e) {
    (void)e;
    refresh_emmc_info(!skip_emmc);
    refresh_storage_list();
}

static void on_fastboot(lv_event_t *e) { (void)e; action = 3; }
static void on_recovery(lv_event_t *e) { (void)e; action = 4; }
static void on_poweroff(lv_event_t *e) { (void)e; action = 5; }

static void on_auto_sw(lv_event_t *e) {
    auto_boot = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
}

static void on_emmc_sw(lv_event_t *e) {
    skip_emmc = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    refresh_emmc_info(0);
}

static void on_liveboot_sw(lv_event_t *e) {
    liveboot_enabled = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
}

/* ==================== MD2 Widget Builders (Large High-DPI Scale) ==================== */

static lv_obj_t *make_md2_card(lv_obj_t *parent, uint32_t bg_hex) {
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_width(c, lv_pct(100));
    lv_obj_set_height(c, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(c, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(COL_BORDER), 0);
    lv_obj_set_style_border_width(c, 2, 0);
    lv_obj_set_style_radius(c, 26, 0);
    lv_obj_set_style_pad_all(c, 36, 0);
    lv_obj_set_style_pad_row(c, 22, 0);
    lv_obj_set_flex_flow(c, LV_FLEX_FLOW_COLUMN);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

static lv_obj_t *make_md2_btn(lv_obj_t *parent, const char *txt,
                              uint32_t bg_hex, uint32_t fg_hex, uint32_t border_hex,
                              const lv_font_t *font, lv_event_cb_t cb, int h, lv_obj_t **out_lbl) {
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_width(b, lv_pct(100));
    lv_obj_set_height(b, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(b, lv_color_hex(border_hex), 0);
    lv_obj_set_style_border_width(b, border_hex ? 3 : 0, 0);
    lv_obj_set_style_radius(b, 20, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(fg_hex), 0);
    lv_obj_center(l);
    if (out_lbl) *out_lbl = l;
    return b;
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
    lv_obj_set_size(sw, 144, 76);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0x4A4A4A), LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, lv_color_hex(COL_PRIMARY), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, lv_color_hex(0xE8E8E8), LV_PART_KNOB);
    if (checked) lv_obj_add_state(sw, LV_STATE_CHECKED);
    lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, NULL);
    return sw;
}

/* ==================== UI Construction ==================== */

static void build_ui(lv_display_t *disp) {
    int32_t scr_w = lv_display_get_horizontal_resolution(disp);
    int32_t scr_h = lv_display_get_vertical_resolution(disp);
    if (scr_w <= 0) scr_w = 1080;
    if (scr_h <= 0) scr_h = 2160;

    const int32_t appbar_h = 156;
    const int32_t navbar_h = 188;
    const int32_t body_h = scr_h - appbar_h - navbar_h;

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* ---- Top AppBar ---- */
    lv_obj_t *appbar = lv_obj_create(scr);
    lv_obj_set_pos(appbar, 0, 0);
    lv_obj_set_size(appbar, scr_w, appbar_h);
    lv_obj_set_style_bg_color(appbar, lv_color_hex(COL_APPBAR), 0);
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

    lv_obj_t *pill = lv_obj_create(appbar);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(pill, lv_color_hex(COL_PRIMARY_BG), 0);
    lv_obj_set_style_border_width(pill, 0, 0);
    lv_obj_set_style_radius(pill, 32, 0);
    lv_obj_set_style_pad_hor(pill, 28, 0);
    lv_obj_set_style_pad_ver(pill, 14, 0);
    lv_obj_align(pill, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *pill_lbl = lv_label_create(pill);
    lv_label_set_text(pill_lbl, "vince  |  OTG");
    lv_obj_set_style_text_font(pill_lbl, &roboto_28, 0);
    lv_obj_set_style_text_color(pill_lbl, lv_color_hex(COL_PRIMARY), 0);

    /* ---- 4 Page Containers ---- */
    for (int i = 0; i < 4; i++) {
        pages[i] = lv_obj_create(scr);
        lv_obj_set_pos(pages[i], 0, appbar_h);
        lv_obj_set_size(pages[i], scr_w, body_h);
        lv_obj_set_style_bg_color(pages[i], lv_color_hex(COL_BG), 0);
        lv_obj_set_style_bg_opa(pages[i], LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(pages[i], 0, 0);
        lv_obj_set_style_radius(pages[i], 0, 0);
        lv_obj_set_style_pad_all(pages[i], 32, 0);
        lv_obj_set_style_pad_row(pages[i], 28, 0);
        lv_obj_set_flex_flow(pages[i], LV_FLEX_FLOW_COLUMN);
        if (i != 0) lv_obj_add_flag(pages[i], LV_OBJ_FLAG_HIDDEN);
    }

    /* ==================== PAGE 0: BOOT ==================== */
    lv_obj_t *c_emmc = make_md2_card(pages[0], COL_CARD);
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

    /* USB Boot Card */
    lv_obj_t *c_usb = make_md2_card(pages[0], COL_CARD);
    lv_obj_t *usb_t = lv_label_create(c_usb);
    lv_label_set_text(usb_t, LV_SYMBOL_USB "  USB OTG Boot");
    lv_obj_set_style_text_font(usb_t, &roboto_40, 0);
    lv_obj_set_style_text_color(usb_t, lv_color_hex(COL_TEXT_HIGH), 0);

    lbl_usb_status = lv_label_create(c_usb);
    lv_label_set_text(lbl_usb_status, "/dev/sda1 — Scanning...");
    lv_obj_set_style_text_font(lbl_usb_status, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_usb_status, lv_color_hex(COL_TEXT_MED), 0);
    lv_obj_set_width(lbl_usb_status, lv_pct(100));

    btn_usb = make_md2_btn(c_usb, "BOOT USB (/dev/sda1)",
                           COL_BTN_OFF, COL_TEXT_MED, 0, &roboto_40, on_usb_boot, 138, &lbl_btn_usb);

    /* microSD Boot Card */
    lv_obj_t *c_sd = make_md2_card(pages[0], COL_CARD);
    lv_obj_t *sd_t = lv_label_create(c_sd);
    lv_label_set_text(sd_t, LV_SYMBOL_SD_CARD "  microSD Boot");
    lv_obj_set_style_text_font(sd_t, &roboto_40, 0);
    lv_obj_set_style_text_color(sd_t, lv_color_hex(COL_TEXT_HIGH), 0);

    lbl_sd_status = lv_label_create(c_sd);
    lv_label_set_text(lbl_sd_status, "/dev/mmcblk1p1 — Scanning...");
    lv_obj_set_style_text_font(lbl_sd_status, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_sd_status, lv_color_hex(COL_TEXT_MED), 0);
    lv_obj_set_width(lbl_sd_status, lv_pct(100));

    btn_sd = make_md2_btn(c_sd, "BOOT SD (/dev/mmcblk1p1)",
                          COL_BTN_OFF, COL_TEXT_MED, 0, &roboto_40, on_sd_boot, 138, &lbl_btn_sd);

    /* PC Stream Mode Card (Diskless USB RNDIS + FUSE + Loopback) */
    lv_obj_t *c_pc = make_md2_card(pages[0], COL_CARD);
    lv_obj_t *pc_t = lv_label_create(c_pc);
    lv_label_set_text(pc_t, LV_SYMBOL_WIFI "  PC Stream (No Disk)");
    lv_obj_set_style_text_font(pc_t, &roboto_40, 0);
    lv_obj_set_style_text_color(pc_t, lv_color_hex(COL_TEXT_HIGH), 0);

    lbl_pc_status = lv_label_create(c_pc);
    lv_label_set_text(lbl_pc_status, "USB RNDIS: Off — tap Enable USB Net, then run PC CLI");
    lv_obj_set_style_text_font(lbl_pc_status, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_pc_status, lv_color_hex(COL_TEXT_MED), 0);
    lv_obj_set_width(lbl_pc_status, lv_pct(100));

    make_md2_btn(c_pc, "ENABLE USB NET (192.168.42.2)",
                 COL_APPBAR, COL_PRIMARY, COL_PRIMARY, &roboto_28, on_pc_net, 112, NULL);
    make_md2_btn(c_pc, "BOOT FROM PC STREAM",
                 COL_SECONDARY, COL_TEXT_DARK, 0, &roboto_40, on_pc_stream_boot, 138, NULL);

    /* Status Bar Card */
    lv_obj_t *c_stat = make_md2_card(pages[0], COL_APPBAR);
    lbl_boot_msg = lv_label_create(c_stat);
    lv_label_set_text(lbl_boot_msg, "Ready. Connect a bootable USB drive or tap a boot target.");
    lv_obj_set_style_text_font(lbl_boot_msg, &roboto_28, 0);
    lv_obj_set_style_text_color(lbl_boot_msg, lv_color_hex(COL_TEXT_HIGH), 0);
    lv_obj_set_width(lbl_boot_msg, lv_pct(100));

    /* ==================== PAGE 1: STORAGE ==================== */
    lv_obj_t *c_st_emmc = make_md2_card(pages[1], COL_CARD);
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

    lv_obj_t *c_st_blk = make_md2_card(pages[1], COL_CARD);
    lv_obj_t *st_blk_t = lv_label_create(c_st_blk);
    lv_label_set_text(st_blk_t, LV_SYMBOL_USB "  External Partitions");
    lv_obj_set_style_text_font(st_blk_t, &roboto_40, 0);
    lv_obj_set_style_text_color(st_blk_t, lv_color_hex(COL_SECONDARY), 0);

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

    make_md2_btn(pages[1], LV_SYMBOL_REFRESH "  RESCAN STORAGE",
                 COL_SECONDARY, COL_TEXT_DARK, 0, &roboto_40, on_rescan, 132, NULL);

    /* ==================== PAGE 2: LOGS ==================== */
    lv_obj_remove_flag(pages[2], LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *chip_row = lv_obj_create(pages[2]);
    lv_obj_set_width(chip_row, lv_pct(100));
    lv_obj_set_height(chip_row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(chip_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(chip_row, 0, 0);
    lv_obj_set_style_pad_all(chip_row, 0, 0);
    lv_obj_set_style_pad_column(chip_row, 20, 0);
    lv_obj_set_flex_flow(chip_row, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(chip_row, LV_OBJ_FLAG_SCROLLABLE);

    const char *chip_names[3] = { "All", "Errors", "USB" };
    for (int i = 0; i < 3; i++) {
        chip_btns[i] = lv_button_create(chip_row);
        lv_obj_set_height(chip_btns[i], 96);
        lv_obj_set_flex_grow(chip_btns[i], 1);
        lv_obj_set_style_radius(chip_btns[i], 48, 0);
        lv_obj_set_style_border_width(chip_btns[i], 2, 0);
        lv_obj_set_style_shadow_width(chip_btns[i], 0, 0);
        lv_obj_add_event_cb(chip_btns[i], on_chip_click, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        chip_lbls[i] = lv_label_create(chip_btns[i]);
        lv_label_set_text(chip_lbls[i], chip_names[i]);
        lv_obj_set_style_text_font(chip_lbls[i], &roboto_40, 0);
        lv_obj_center(chip_lbls[i]);
    }
    update_chip_styles();

    kmsg_scroll_box = lv_obj_create(pages[2]);
    lv_obj_set_width(kmsg_scroll_box, lv_pct(100));
    lv_obj_set_flex_grow(kmsg_scroll_box, 1);
    lv_obj_set_style_bg_color(kmsg_scroll_box, lv_color_hex(COL_SURFACE_1), 0);
    lv_obj_set_style_bg_opa(kmsg_scroll_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(kmsg_scroll_box, lv_color_hex(COL_BORDER), 0);
    lv_obj_set_style_border_width(kmsg_scroll_box, 2, 0);
    lv_obj_set_style_radius(kmsg_scroll_box, 20, 0);
    lv_obj_set_style_pad_all(kmsg_scroll_box, 24, 0);

    lbl_kmsg_view = lv_label_create(kmsg_scroll_box);
    lv_label_set_long_mode(lbl_kmsg_view, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl_kmsg_view, lv_pct(100));
    lv_label_set_text(lbl_kmsg_view, "Reading /dev/kmsg...");
    lv_obj_set_style_text_font(lbl_kmsg_view, &roboto_mono_20, 0);
    lv_obj_set_style_text_color(lbl_kmsg_view, lv_color_hex(COL_TEXT_HIGH), 0);
    lv_obj_set_style_text_line_space(lbl_kmsg_view, 6, 0);

    /* ==================== PAGE 3: SETTINGS ==================== */
    lv_obj_t *c_set = make_md2_card(pages[3], COL_CARD);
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

    lv_obj_t *c_pwr = make_md2_card(pages[3], COL_CARD);
    lv_obj_t *pwr_t = lv_label_create(c_pwr);
    lv_label_set_text(pwr_t, LV_SYMBOL_POWER "  Power & Reboot");
    lv_obj_set_style_text_font(pwr_t, &roboto_40, 0);
    lv_obj_set_style_text_color(pwr_t, lv_color_hex(COL_TEXT_HIGH), 0);

    make_md2_btn(c_pwr, "REBOOT FASTBOOT",
                 COL_APPBAR, COL_PRIMARY, COL_PRIMARY, &roboto_40, on_fastboot, 128, NULL);
    make_md2_btn(c_pwr, "REBOOT RECOVERY",
                 COL_APPBAR, COL_SECONDARY, COL_SECONDARY, &roboto_40, on_recovery, 128, NULL);
    make_md2_btn(c_pwr, "POWER OFF",
                 COL_ERROR, COL_TEXT_DARK, 0, &roboto_40, on_poweroff, 128, NULL);

    /* ---- Bottom Navigation Bar with Unanimated Semi-Transparent Circle Ripple ---- */
    lv_obj_t *navbar = lv_obj_create(scr);
    lv_obj_set_pos(navbar, 0, scr_h - navbar_h);
    lv_obj_set_size(navbar, scr_w, navbar_h);
    lv_obj_set_style_bg_color(navbar, lv_color_hex(COL_NAVBAR), 0);
    lv_obj_set_style_bg_opa(navbar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(navbar, 0, 0);
    lv_obj_set_style_radius(navbar, 0, 0);
    lv_obj_set_style_pad_all(navbar, 0, 0);
    lv_obj_set_style_pad_column(navbar, 0, 0);
    lv_obj_set_flex_flow(navbar, LV_FLEX_FLOW_ROW);
    lv_obj_remove_flag(navbar, LV_OBJ_FLAG_SCROLLABLE);

    const char *tab_icons[4] = { LV_SYMBOL_POWER, LV_SYMBOL_DRIVE, LV_SYMBOL_LIST, LV_SYMBOL_SETTINGS };
    const char *tab_names[4] = { "Boot", "Storage", "Logs", "Settings" };

    for (int i = 0; i < 4; i++) {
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

        /* Instant semi-transparent circle (unanimated MD2 ripple) on press/hold */
        nav_ripples[i] = lv_obj_create(nav_btns[i]);
        lv_obj_set_size(nav_ripples[i], 156, 156);
        lv_obj_center(nav_ripples[i]);
        lv_obj_set_style_bg_color(nav_ripples[i], lv_color_hex(COL_PRIMARY), 0);
        lv_obj_set_style_bg_opa(nav_ripples[i], LV_OPA_30, 0);
        lv_obj_set_style_border_width(nav_ripples[i], 0, 0);
        lv_obj_set_style_radius(nav_ripples[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_remove_flag(nav_ripples[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(nav_ripples[i], LV_OBJ_FLAG_HIDDEN);

        nav_inds[i] = lv_obj_create(nav_btns[i]);
        lv_obj_set_size(nav_inds[i], 124, 8);
        lv_obj_align(nav_inds[i], LV_ALIGN_TOP_MID, 0, 0);
        lv_obj_set_style_bg_color(nav_inds[i], lv_color_hex(COL_PRIMARY), 0);
        lv_obj_set_style_border_width(nav_inds[i], 0, 0);
        lv_obj_set_style_radius(nav_inds[i], 4, 0);
        lv_obj_remove_flag(nav_inds[i], LV_OBJ_FLAG_CLICKABLE);

        nav_icons[i] = lv_label_create(nav_btns[i]);
        lv_label_set_text(nav_icons[i], tab_icons[i]);
        lv_obj_set_style_text_font(nav_icons[i], &roboto_40, 0);
        lv_obj_align(nav_icons[i], LV_ALIGN_CENTER, 0, -26);

        nav_labels[i] = lv_label_create(nav_btns[i]);
        lv_label_set_text(nav_labels[i], tab_names[i]);
        lv_obj_set_style_text_font(nav_labels[i], &roboto_28, 0);
        lv_obj_align(nav_labels[i], LV_ALIGN_CENTER, 0, 38);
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
    refresh_emmc_info(1);
    refresh_storage_list();
    poll_kmsg_ui();

    uint32_t last = 0;
    while (action == 0) {
        lv_timer_handler();
        uint32_t now = millis();
        if (now - last >= 500) {
            last = now;

            if (!skip_emmc) refresh_emmc_info(1);

            int usb_ok = sysfs_block_exists("sda1");
            int sd_ok = sysfs_block_exists("mmcblk1p1");

            lv_label_set_text(lbl_usb_status,
                              usb_ok ? "/dev/sda1 — Connected & Bootable"
                                     : "/dev/sda1 — Not connected");
            lv_obj_set_style_text_color(lbl_usb_status,
                                        lv_color_hex(usb_ok ? COL_SECONDARY : COL_TEXT_MED), 0);
            lv_obj_set_style_bg_color(btn_usb,
                                      lv_color_hex(usb_ok ? COL_PRIMARY : COL_BTN_OFF), 0);
            lv_obj_set_style_text_color(lbl_btn_usb,
                                        lv_color_hex(usb_ok ? COL_TEXT_DARK : COL_TEXT_MED), 0);

            lv_label_set_text(lbl_sd_status,
                              sd_ok ? "/dev/mmcblk1p1 — Inserted & Bootable"
                                    : "/dev/mmcblk1p1 — Not inserted");
            lv_obj_set_style_text_color(lbl_sd_status,
                                        lv_color_hex(sd_ok ? COL_SECONDARY : COL_TEXT_MED), 0);
            lv_obj_set_style_bg_color(btn_sd,
                                      lv_color_hex(sd_ok ? COL_PRIMARY : COL_BTN_OFF), 0);
            lv_obj_set_style_text_color(lbl_btn_sd,
                                        lv_color_hex(sd_ok ? COL_TEXT_DARK : COL_TEXT_MED), 0);

            if (active_tab == 1) {
                refresh_storage_list();
            } else if (active_tab == 2) {
                poll_kmsg_ui();
                render_kmsg_view();
            }

            if (auto_boot && usb_ok) action = 1;
            else if (auto_boot && sd_ok) action = 2;
        }
        usleep(1000);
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

    /* Patch /etc/fstab.qcom on vendor partition so second_stage_init mount_all uses USB/SD/PC Stream + RO internal modem/dsp/persist */
    if (action == 1 || action == 2 || action == 6) {
        const char *vdev = (action == 6) ? "/dev/loop1"
                         : ((action == 1) ? "/dev/sda2_v" : "/dev/block/mmcblk1p2");
        if (action == 1) mknod("/dev/sda2_v", S_IFBLK | 0600, makedev(8, 2));
        mkdir("/tmp_v", 0755);
        if (mount(vdev, "/tmp_v", "ext4", 0, NULL) == 0) {
            int vfd = open("/tmp_v/etc/fstab.qcom", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (vfd >= 0) {
                const char *vfstab = (action == 6)
                    ? "/dev/block/loop0 /system ext4 ro,barrier=1 wait,first_stage_mount\n"
                      "/dev/block/loop1 /vendor ext4 ro,barrier=1 wait,first_stage_mount\n"
                      "/dev/block/loop2 /data ext4 noatime,nosuid,nodev,barrier=1 latemount,wait\n"
                      "/dev/block/bootdevice/by-name/modem /vendor/firmware_mnt vfat ro,shortname=lower,uid=1000,gid=1000,dmask=227,fmask=337,context=u:object_r:firmware_file:s0 wait\n"
                      "/dev/block/bootdevice/by-name/dsp /vendor/dsp ext4 ro,nosuid,nodev,noload,barrier=1 wait\n"
                      "/dev/block/bootdevice/by-name/persist /mnt/vendor/persist ext4 ro,nosuid,nodev,noload,barrier=1 wait\n"
                    : ((action == 1)
                    ? "/dev/block/by-name/system /system ext4 ro,barrier=1 wait,first_stage_mount\n"
                      "/dev/block/by-name/vendor /vendor ext4 ro,barrier=1 wait,first_stage_mount\n"
                      "/dev/block/sda4 /data ext4 noatime,nosuid,nodev,barrier=1 latemount,wait\n"
                      "/dev/block/bootdevice/by-name/modem /vendor/firmware_mnt vfat ro,shortname=lower,uid=1000,gid=1000,dmask=227,fmask=337,context=u:object_r:firmware_file:s0 wait\n"
                      "/dev/block/bootdevice/by-name/dsp /vendor/dsp ext4 ro,nosuid,nodev,noload,barrier=1 wait\n"
                      "/dev/block/bootdevice/by-name/persist /mnt/vendor/persist ext4 ro,nosuid,nodev,noload,barrier=1 wait\n"
                    : "/dev/block/mmcblk1p1 /system ext4 ro,barrier=1 wait,first_stage_mount\n"
                      "/dev/block/mmcblk1p2 /vendor ext4 ro,barrier=1 wait,first_stage_mount\n"
                      "/dev/block/mmcblk1p4 /data ext4 noatime,nosuid,nodev,barrier=1 latemount,wait\n"
                      "/dev/block/bootdevice/by-name/modem /vendor/firmware_mnt vfat ro,shortname=lower,uid=1000,gid=1000,dmask=227,fmask=337,context=u:object_r:firmware_file:s0 wait\n"
                      "/dev/block/bootdevice/by-name/dsp /vendor/dsp ext4 ro,nosuid,nodev,noload,barrier=1 wait\n"
                      "/dev/block/bootdevice/by-name/persist /mnt/vendor/persist ext4 ro,nosuid,nodev,noload,barrier=1 wait\n");
                write(vfd, vfstab, strlen(vfstab));
                fsync(vfd);
                close(vfd);
            }
            umount("/tmp_v");
        }
        rmdir("/tmp_v");
    }

    /* Write dynamic fstab.qcom for first_stage_init before execve("/init.real") */
    const char *p1 = (action == 6) ? "/dev/block/loop0"
                   : ((action == 1) ? "/dev/block/by-name/system" : "/dev/block/mmcblk1p1");
    const char *p2 = (action == 6) ? "/dev/block/loop1"
                   : ((action == 1) ? "/dev/block/by-name/vendor" : "/dev/block/mmcblk1p2");
    const char *p4 = (action == 6) ? "/dev/block/loop2"
                   : ((action == 1) ? "/dev/block/sda4" : "/dev/block/mmcblk1p4");
    char fstab_buf[512];
    snprintf(fstab_buf, sizeof(fstab_buf),
             "%s /system ext4 ro,barrier=1 wait,first_stage_mount\n"
             "%s /vendor ext4 ro,barrier=1 wait,first_stage_mount\n"
             "%s /data ext4 noatime,nosuid,nodev,barrier=1 wait\n",
             p1, p2, p4);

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
    if (action != 6) {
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
