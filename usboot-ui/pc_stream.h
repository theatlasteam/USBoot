#ifndef PC_STREAM_H
#define PC_STREAM_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <linux/loop.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <unistd.h>

static int pc_netns_fd = -1;

#define PC_STREAM_PHONE_IP "192.168.42.2"
#define PC_STREAM_HOST_IP  "192.168.42.1"
#define PC_STREAM_PORT     10809

#define USBT_OP_READ   1
#define USBT_OP_WRITE  2
#define USBT_OP_FLUSH  3

static int pc_write_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_TRUNC);
    if (fd < 0) return -1;
    ssize_t len = (ssize_t)strlen(val);
    ssize_t w = write(fd, val, (size_t)len);
    close(fd);
    return (w == len) ? 0 : -1;
}

static int pc_iface_exists(const char *ifname) {
    char p[128];
    snprintf(p, sizeof(p), "/sys/class/net/%s", ifname);
    return access(p, F_OK) == 0;
}

static int pc_bring_up_iface(const char *ifname, const char *ip, const char *mask) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);

    struct sockaddr_in *addr = (struct sockaddr_in *)&ifr.ifr_addr;
    addr->sin_family = AF_INET;
    inet_pton(AF_INET, ip, &addr->sin_addr);
    if (ioctl(fd, SIOCSIFADDR, &ifr) < 0) {
        close(fd);
        return -1;
    }

    inet_pton(AF_INET, mask, &addr->sin_addr);
    ioctl(fd, SIOCSIFNETMASK, &ifr);

    if (ioctl(fd, SIOCGIFFLAGS, &ifr) == 0) {
        ifr.ifr_flags |= IFF_UP | IFF_RUNNING;
        ioctl(fd, SIOCSIFFLAGS, &ifr);
    }

    close(fd);
    return 0;
}

static int pc_find_udc(char *out, size_t sz) {
    DIR *d = opendir("/sys/class/udc");
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] != '.') {
            snprintf(out, sz, "%s", de->d_name);
            closedir(d);
            return 0;
        }
    }
    closedir(d);
    return -1;
}

/*
 * Configures USB RNDIS gadget via configfs (vince uses rndis.rndis / rndis_bam.rndis / gsi.rndis)
 * or legacy android_usb, and brings up rndis0/usb0 at 192.168.42.2/24.
 */
static int pc_stream_setup_usb_net(char *msg, size_t msg_sz) {
    const char *ifaces[] = { "rndis0", "usb0", NULL };
    for (int i = 0; ifaces[i]; i++) {
        if (pc_iface_exists(ifaces[i])) {
            if (pc_bring_up_iface(ifaces[i], PC_STREAM_PHONE_IP, "255.255.255.0") == 0) {
                snprintf(msg, msg_sz, "USB Net (%s) UP at %s", ifaces[i], PC_STREAM_PHONE_IP);
                return 0;
            }
        }
    }

    mkdir("/config", 0755);
    mount("none", "/config", "configfs", 0, NULL);

    if (access("/config/usb_gadget", F_OK) == 0) {
        const char *g = "/config/usb_gadget/g1";
        mkdir(g, 0755);
        pc_write_str("/config/usb_gadget/g1/idVendor", "0x18d1");
        pc_write_str("/config/usb_gadget/g1/idProduct", "0x4ee3");
        pc_write_str("/config/usb_gadget/g1/bcdUSB", "0x0200");
        mkdir("/config/usb_gadget/g1/strings/0x409", 0755);
        pc_write_str("/config/usb_gadget/g1/strings/0x409/serialnumber", "usboot01");
        pc_write_str("/config/usb_gadget/g1/strings/0x409/manufacturer", "USBoot");
        pc_write_str("/config/usb_gadget/g1/strings/0x409/product", "USBoot PC Stream");

        mkdir("/config/usb_gadget/g1/configs/b.1", 0755);
        mkdir("/config/usb_gadget/g1/configs/b.1/strings/0x409", 0755);
        pc_write_str("/config/usb_gadget/g1/configs/b.1/strings/0x409/configuration", "rndis");
        pc_write_str("/config/usb_gadget/g1/configs/b.1/MaxPower", "900");

        /* Try vince's known RNDIS configfs function names */
        const char *funcs[] = { "rndis.rndis", "rndis.usb0", "rndis_bam.rndis", "gsi.rndis", NULL };
        char fpath[160], lpath[160];
        for (int i = 0; funcs[i]; i++) {
            snprintf(fpath, sizeof(fpath), "/config/usb_gadget/g1/functions/%s", funcs[i]);
            if (mkdir(fpath, 0755) == 0 || errno == EEXIST) {
                char p[192];
                snprintf(p, sizeof(p), "%s/class", fpath);    pc_write_str(p, "ef");
                snprintf(p, sizeof(p), "%s/subclass", fpath); pc_write_str(p, "4");
                snprintf(p, sizeof(p), "%s/protocol", fpath); pc_write_str(p, "1");
                snprintf(lpath, sizeof(lpath), "/config/usb_gadget/g1/configs/b.1/%s", funcs[i]);
                if (symlink(fpath, lpath) == 0 || errno == EEXIST) {
                    break;
                }
            }
        }

        char udc[64] = {0};
        if (pc_find_udc(udc, sizeof(udc)) == 0) {
            pc_write_str("/config/usb_gadget/g1/UDC", "");
            usleep(50000);
            pc_write_str("/config/usb_gadget/g1/UDC", udc);
        }
    } else if (access("/sys/class/android_usb/android0", F_OK) == 0) {
        pc_write_str("/sys/class/android_usb/android0/enable", "0");
        pc_write_str("/sys/class/android_usb/android0/idVendor", "18d1");
        pc_write_str("/sys/class/android_usb/android0/idProduct", "4ee3");
        pc_write_str("/sys/class/android_usb/android0/functions", "rndis");
        pc_write_str("/sys/class/android_usb/android0/enable", "1");
    }

    for (int retry = 0; retry < 10; retry++) {
        for (int i = 0; ifaces[i]; i++) {
            if (pc_iface_exists(ifaces[i])) {
                if (pc_bring_up_iface(ifaces[i], PC_STREAM_PHONE_IP, "255.255.255.0") == 0) {
                    snprintf(msg, msg_sz, "USB Net (%s) UP at %s", ifaces[i], PC_STREAM_PHONE_IP);
                    return 0;
                }
            }
        }
        usleep(100000);
    }

    snprintf(msg, msg_sz, "USB RNDIS failed (no rndis0/usb0)");
    return -1;
}

/* ==================== USBT Binary TCP Block Protocol ==================== */

static int pc_read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(fd, p + got, len - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static int pc_write_exact(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = write(fd, p + sent, len - sent);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        sent += (size_t)w;
    }
    return 0;
}

static int pc_usbt_rpc(int sock, uint8_t op, uint8_t disk_id,
                       uint64_t offset, uint32_t length, void *data) {
    uint8_t req[14];
    req[0] = op;
    req[1] = disk_id;
    memcpy(req + 2, &offset, 8);
    memcpy(req + 10, &length, 4);

    if (op == USBT_OP_WRITE && length > 0) {
        /* Coalesce header + payload into a single TCP writev() */
        struct iovec iov[2];
        iov[0].iov_base = req;
        iov[0].iov_len = sizeof(req);
        iov[1].iov_base = data;
        iov[1].iov_len = length;
        size_t total = sizeof(req) + length;
        size_t sent = 0;
        while (sent < total) {
            ssize_t w = writev(sock, iov, 2);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) return -EIO;
            sent += (size_t)w;
            if ((size_t)w < iov[0].iov_len) {
                iov[0].iov_base = (uint8_t *)iov[0].iov_base + w;
                iov[0].iov_len -= (size_t)w;
            } else {
                size_t rem = (size_t)w - iov[0].iov_len;
                iov[0].iov_len = 0;
                iov[1].iov_base = (uint8_t *)iov[1].iov_base + rem;
                iov[1].iov_len -= rem;
            }
        }
    } else {
        if (pc_write_exact(sock, req, sizeof(req)) < 0) return -EIO;
    }

    int32_t status = -EIO;
    if (pc_read_exact(sock, &status, 4) < 0) return -EIO;
    if (status < 0) return status;

    if (op == USBT_OP_READ && length > 0) {
        if (pc_read_exact(sock, data, length) < 0) return -EIO;
    }
#ifdef TCP_QUICKACK
    int qa = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_QUICKACK, &qa, sizeof(qa));
#endif
    return status;
}

/* ==================== Minimal Raw /dev/fuse Daemon ==================== */

/* 32 MB direct-mapped in-RAM read cache for read-only /system (disk 0) */
#define PC_CACHE_BLK_SHIFT 18                   /* 256 KB per block */
#define PC_CACHE_BLK_SIZE  (1U << PC_CACHE_BLK_SHIFT)
#define PC_CACHE_SLOTS     128                  /* 128 * 256 KB = 32 MB */

typedef struct {
    uint64_t tag;
    uint32_t valid_len;
    uint8_t  valid;
} pc_cache_slot_t;

static void pc_fill_attr(struct fuse_attr *a, uint64_t ino, uint64_t size) {
    memset(a, 0, sizeof(*a));
    a->ino = ino;
    if (ino == 1) {
        a->mode = S_IFDIR | 0755;
        a->nlink = 2;
        a->size = 4096;
    } else {
        a->mode = S_IFREG | 0666;
        a->nlink = 1;
        a->size = size;
        a->blocks = (size + 511) / 512;
        a->blksize = 4096;
    }
}

static void pc_fuse_reply(int fuse_fd, uint64_t unique, int32_t error,
                          const void *payload, size_t payload_len) {
    struct fuse_out_header out;
    if (payload_len > 262144) payload_len = 262144;
    out.len = (uint32_t)(sizeof(out) + payload_len);
    out.error = error;
    out.unique = unique;

    if (payload_len == 0) {
        (void)write(fuse_fd, &out, sizeof(out));
        return;
    }
    /* Zero-copy scatter-gather writev() directly to /dev/fuse */
    struct iovec iov[2];
    iov[0].iov_base = &out;
    iov[0].iov_len = sizeof(out);
    iov[1].iov_base = (void *)payload;
    iov[1].iov_len = payload_len;
    (void)writev(fuse_fd, iov, 2);
}

static void pc_fuse_udp_dbg(const char *msg) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (s < 0) return;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(10810);
    inet_pton(AF_INET, PC_STREAM_HOST_IP, &dst.sin_addr);
    sendto(s, msg, strlen(msg), MSG_DONTWAIT, (struct sockaddr *)&dst, sizeof(dst));
    close(s);
}

static void pc_fuse_daemon_loop(int fuse_fd, int sock_fd, const uint64_t sizes[3]) {
    const size_t buf_sz = 262144 + 4096;
    uint8_t *in_buf = (uint8_t *)malloc(buf_sz);
    uint8_t *io_buf = (uint8_t *)malloc(262144);
    if (!in_buf || !io_buf) _exit(1);

    /* Allocate 32 MB direct-mapped read cache for RO /system (disk 0) */
    uint8_t *ro_cache = (uint8_t *)malloc((size_t)PC_CACHE_SLOTS * PC_CACHE_BLK_SIZE);
    pc_cache_slot_t *ro_meta = (pc_cache_slot_t *)calloc(PC_CACHE_SLOTS, sizeof(pc_cache_slot_t));
    int has_ro_cache = (ro_cache != NULL && ro_meta != NULL);

    for (;;) {
        ssize_t n = read(fuse_fd, in_buf, buf_sz);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            char emsg[96];
            snprintf(emsg, sizeof(emsg), "[USBoot-FUSE] read(fuse_fd) exited: %s\n", strerror(errno));
            pc_fuse_udp_dbg(emsg);
            break;
        }
        if (n < (ssize_t)sizeof(struct fuse_in_header)) continue;

        struct fuse_in_header *ih = (struct fuse_in_header *)in_buf;
        uint8_t *body = in_buf + sizeof(*ih);

        switch (ih->opcode) {
            case FUSE_INIT: {
                struct fuse_init_in *in = (struct fuse_init_in *)body;
                struct fuse_init_out out;
                memset(&out, 0, sizeof(out));
                out.major = FUSE_KERNEL_VERSION;
                out.minor = in->minor < FUSE_KERNEL_MINOR_VERSION ? in->minor : FUSE_KERNEL_MINOR_VERSION;
                out.max_readahead = 262144;
                out.max_write = 262144;
                out.max_background = 64;
                out.congestion_threshold = 48;
                uint32_t want = FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_WRITEBACK_CACHE;
                out.flags = in->flags & want;
                pc_fuse_reply(fuse_fd, ih->unique, 0, &out, sizeof(out));
                break;
            }
            case FUSE_LOOKUP: {
                const char *name = (const char *)body;
                uint64_t ino = 0;
                if (strcmp(name, "system.img") == 0) ino = 2;
                else if (strcmp(name, "vendor.img") == 0) ino = 3;
                else if (strcmp(name, "userdata.img") == 0) ino = 4;

                if (ino == 0) {
                    pc_fuse_reply(fuse_fd, ih->unique, -ENOENT, NULL, 0);
                } else {
                    struct fuse_entry_out eo;
                    memset(&eo, 0, sizeof(eo));
                    eo.nodeid = ino;
                    eo.generation = 1;
                    eo.entry_valid = 60;
                    eo.attr_valid = 60;
                    pc_fill_attr(&eo.attr, ino, sizes[ino - 2]);
                    pc_fuse_reply(fuse_fd, ih->unique, 0, &eo, sizeof(eo));
                }
                break;
            }
            case FUSE_GETATTR:
            case FUSE_SETATTR: {
                if (ih->nodeid < 1 || ih->nodeid > 4) {
                    pc_fuse_reply(fuse_fd, ih->unique, -ENOENT, NULL, 0);
                } else {
                    struct fuse_attr_out ao;
                    memset(&ao, 0, sizeof(ao));
                    ao.attr_valid = 60;
                    pc_fill_attr(&ao.attr, ih->nodeid, ih->nodeid >= 2 ? sizes[ih->nodeid - 2] : 0);
                    pc_fuse_reply(fuse_fd, ih->unique, 0, &ao, sizeof(ao));
                }
                break;
            }
            case FUSE_OPEN: {
                struct fuse_open_out oo;
                memset(&oo, 0, sizeof(oo));
                oo.fh = ih->nodeid;
                oo.open_flags = FOPEN_KEEP_CACHE;
                pc_fuse_reply(fuse_fd, ih->unique, 0, &oo, sizeof(oo));
                break;
            }
            case FUSE_READ: {
                if (ih->nodeid < 2 || ih->nodeid > 4) {
                    pc_fuse_reply(fuse_fd, ih->unique, -EBADF, NULL, 0);
                    break;
                }
                struct fuse_read_in *ri = (struct fuse_read_in *)body;
                uint8_t disk = (uint8_t)(ih->nodeid - 2);
                uint64_t fsz = sizes[disk];
                if (ri->offset >= fsz) {
                    pc_fuse_reply(fuse_fd, ih->unique, 0, NULL, 0);
                    break;
                }
                uint32_t len = ri->size;
                if (ri->offset + len > fsz) len = (uint32_t)(fsz - ri->offset);
                if (len > 262144) len = 262144;

                /* Serve read-only /system (disk 0) through 32 MB in-RAM aligned cache */
                if (disk == 0 && has_ro_cache && len > 0) {
                    uint64_t blk_start = ri->offset >> PC_CACHE_BLK_SHIFT;
                    uint64_t blk_end = (ri->offset + len - 1) >> PC_CACHE_BLK_SHIFT;
                    if (blk_start == blk_end) {
                        uint32_t slot = (uint32_t)(blk_start & (PC_CACHE_SLOTS - 1));
                        uint32_t off_in_blk = (uint32_t)(ri->offset & (PC_CACHE_BLK_SIZE - 1));
                        uint8_t *slot_mem = ro_cache + (size_t)slot * PC_CACHE_BLK_SIZE;
                        if (ro_meta[slot].valid && ro_meta[slot].tag == blk_start &&
                            off_in_blk + len <= ro_meta[slot].valid_len) {
                            pc_fuse_reply(fuse_fd, ih->unique, 0, slot_mem + off_in_blk, len);
                            break;
                        }
                        uint64_t blk_off = blk_start << PC_CACHE_BLK_SHIFT;
                        uint32_t fetch_len = PC_CACHE_BLK_SIZE;
                        if (blk_off + fetch_len > fsz) fetch_len = (uint32_t)(fsz - blk_off);
                        int st = pc_usbt_rpc(sock_fd, USBT_OP_READ, 0, blk_off, fetch_len, slot_mem);
                        if (st < 0) {
                            ro_meta[slot].valid = 0;
                            pc_fuse_reply(fuse_fd, ih->unique, st, NULL, 0);
                        } else {
                            ro_meta[slot].tag = blk_start;
                            ro_meta[slot].valid_len = fetch_len;
                            ro_meta[slot].valid = 1;
                            pc_fuse_reply(fuse_fd, ih->unique, 0, slot_mem + off_in_blk, len);
                        }
                        break;
                    }
                }

                int st = pc_usbt_rpc(sock_fd, USBT_OP_READ, disk, ri->offset, len, io_buf);
                if (st < 0) pc_fuse_reply(fuse_fd, ih->unique, st, NULL, 0);
                else pc_fuse_reply(fuse_fd, ih->unique, 0, io_buf, len);
                break;
            }
            case FUSE_WRITE: {
                if (ih->nodeid < 2 || ih->nodeid > 4) {
                    pc_fuse_reply(fuse_fd, ih->unique, -EBADF, NULL, 0);
                    break;
                }
                struct fuse_write_in *wi = (struct fuse_write_in *)body;
                uint8_t *wdata = body + sizeof(*wi);
                uint8_t disk = (uint8_t)(ih->nodeid - 2);
                int st = pc_usbt_rpc(sock_fd, USBT_OP_WRITE, disk, wi->offset, wi->size, wdata);
                if (st < 0) {
                    pc_fuse_reply(fuse_fd, ih->unique, st, NULL, 0);
                } else {
                    struct fuse_write_out wo;
                    memset(&wo, 0, sizeof(wo));
                    wo.size = wi->size;
                    pc_fuse_reply(fuse_fd, ih->unique, 0, &wo, sizeof(wo));
                }
                break;
            }
            case FUSE_FLUSH:
            case FUSE_FSYNC: {
                if (ih->nodeid >= 3 && ih->nodeid <= 4) {
                    pc_usbt_rpc(sock_fd, USBT_OP_FLUSH, (uint8_t)(ih->nodeid - 2), 0, 0, NULL);
                }
                pc_fuse_reply(fuse_fd, ih->unique, 0, NULL, 0);
                break;
            }
            case FUSE_GETXATTR:
            case FUSE_LISTXATTR:
            case FUSE_SETXATTR:
            case FUSE_REMOVEXATTR: {
                pc_fuse_reply(fuse_fd, ih->unique, -EOPNOTSUPP, NULL, 0);
                break;
            }
            case FUSE_STATFS: {
                struct fuse_statfs_out so;
                memset(&so, 0, sizeof(so));
                so.st.bsize = 4096;
                so.st.frsize = 4096;
                so.st.blocks = (sizes[0] + sizes[1] + sizes[2]) / 4096;
                so.st.namelen = 255;
                pc_fuse_reply(fuse_fd, ih->unique, 0, &so, sizeof(so));
                break;
            }
            case FUSE_RELEASE:
            case FUSE_FORGET: {
                if (ih->opcode != FUSE_FORGET) {
                    pc_fuse_reply(fuse_fd, ih->unique, 0, NULL, 0);
                }
                break;
            }
            default: {
                char umsg[96];
                snprintf(umsg, sizeof(umsg), "[USBoot-FUSE] unhandled opcode=%u node=%llu\n",
                         ih->opcode, (unsigned long long)ih->nodeid);
                pc_fuse_udp_dbg(umsg);
                pc_fuse_reply(fuse_fd, ih->unique, -ENOSYS, NULL, 0);
                break;
            }
        }
    }
    _exit(0);
}

static int pc_attach_loop(int loop_idx, const char *file_path, int ro, uint64_t size,
                          char *err_msg, size_t err_sz) {
    char ldev[32], sys_dev[64], dev_str[32] = {0};
    unsigned int maj = 7, min = (unsigned int)(loop_idx * 8);
    snprintf(sys_dev, sizeof(sys_dev), "/sys/class/block/loop%d/dev", loop_idx);
    int sfd = open(sys_dev, O_RDONLY);
    if (sfd >= 0) {
        ssize_t n = read(sfd, dev_str, sizeof(dev_str) - 1);
        close(sfd);
        if (n > 0) sscanf(dev_str, "%u:%u", &maj, &min);
    }

    snprintf(ldev, sizeof(ldev), "/dev/loop%d", loop_idx);
    unlink(ldev);
    mknod(ldev, S_IFBLK | 0600, makedev(maj, min));

    int ffd = open(file_path, ro ? O_RDONLY : O_RDWR);
    if (ffd < 0) {
        snprintf(err_msg, err_sz, "open(%s) failed: %s", file_path, strerror(errno));
        return -1;
    }

    int lfd = open(ldev, O_RDWR);
    if (lfd < 0) {
        snprintf(err_msg, err_sz, "open(%s %u:%u) failed: %s", ldev, maj, min, strerror(errno));
        close(ffd);
        return -1;
    }

    ioctl(lfd, LOOP_CLR_FD, 0);
    if (ioctl(lfd, LOOP_SET_FD, ffd) < 0) {
        snprintf(err_msg, err_sz, "LOOP_SET_FD(%s) failed: %s", ldev, strerror(errno));
        close(lfd);
        close(ffd);
        return -1;
    }

    struct loop_info64 info;
    memset(&info, 0, sizeof(info));
    info.lo_offset = 0;
    info.lo_sizelimit = size;
    info.lo_flags = ro ? LO_FLAGS_READ_ONLY : 0;
    snprintf((char *)info.lo_file_name, LO_NAME_SIZE, "%s", file_path);
    ioctl(lfd, LOOP_SET_STATUS64, &info);

    close(lfd);
    close(ffd);

    char q_path[96];
    snprintf(q_path, sizeof(q_path), "/sys/block/loop%d/queue/read_ahead_kb", loop_idx);
    pc_write_str(q_path, ro ? "1024" : "512");
    snprintf(q_path, sizeof(q_path), "/sys/block/loop%d/queue/rotational", loop_idx);
    pc_write_str(q_path, "0");
    snprintf(q_path, sizeof(q_path), "/sys/block/loop%d/queue/nr_requests", loop_idx);
    pc_write_str(q_path, "256");
    return 0;
}

static int pc_move_iface_to_netns(const char *ifname, int target_ns_fd) {
    unsigned int idx = if_nametoindex(ifname);
    if (idx == 0) return -1;

    int nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    if (nl < 0) return -1;

    struct {
        struct nlmsghdr nh;
        struct ifinfomsg ifi;
        struct rtattr rta;
        int ns_fd;
    } req;
    memset(&req, 0, sizeof(req));
    req.nh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg)) + RTA_LENGTH(sizeof(int));
    req.nh.nlmsg_type = RTM_SETLINK;
    req.nh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    req.nh.nlmsg_seq = 1;
    req.ifi.ifi_family = AF_UNSPEC;
    req.ifi.ifi_index = (int)idx;
    req.rta.rta_type = IFLA_NET_NS_FD;
    req.rta.rta_len = RTA_LENGTH(sizeof(int));
    req.ns_fd = target_ns_fd;

    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;

    int ret = -1;
    if (sendto(nl, &req, req.nh.nlmsg_len, 0, (struct sockaddr *)&sa, sizeof(sa)) == (ssize_t)req.nh.nlmsg_len) {
        char resp[256];
        ssize_t n = recv(nl, resp, sizeof(resp), 0);
        if (n >= (ssize_t)sizeof(struct nlmsghdr)) {
            struct nlmsghdr *rh = (struct nlmsghdr *)resp;
            if (rh->nlmsg_type == NLMSG_ERROR && n >= (ssize_t)(sizeof(struct nlmsghdr) + sizeof(struct nlmsgerr))) {
                struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(rh);
                if (err->error == 0) ret = 0;
            }
        }
    }
    close(nl);
    return ret;
}

static void pc_isolate_usb_netns(int *out_orig_ns) {
    *out_orig_ns = open("/proc/self/ns/net", O_RDONLY);
    if (*out_orig_ns < 0) return;

    if (pc_netns_fd < 0) {
        const char *ifaces[] = { "rndis0", "usb0", NULL };
        const char *found = NULL;
        for (int i = 0; ifaces[i]; i++) {
            if (pc_iface_exists(ifaces[i])) {
                found = ifaces[i];
                break;
            }
        }
        if (found && unshare(CLONE_NEWNET) == 0) {
            int new_ns = open("/proc/self/ns/net", O_RDONLY);
            setns(*out_orig_ns, CLONE_NEWNET);
            if (new_ns >= 0) {
                if (pc_move_iface_to_netns(found, new_ns) == 0) {
                    pc_netns_fd = new_ns;
                } else {
                    close(new_ns);
                }
            }
        }
    }

    if (pc_netns_fd >= 0) {
        if (setns(pc_netns_fd, CLONE_NEWNET) == 0) {
            const char *ifaces[] = { "rndis0", "usb0", NULL };
            for (int i = 0; ifaces[i]; i++) {
                if (pc_bring_up_iface(ifaces[i], PC_STREAM_PHONE_IP, "255.255.255.0") == 0) {
                    break;
                }
            }
            pc_fuse_udp_dbg("[USBoot-NetNS] Isolated USB RNDIS in private netns (netd-proof)\n");
        }
    }
}

static void pc_restore_netns(int orig_ns) {
    if (orig_ns >= 0) {
        setns(orig_ns, CLONE_NEWNET);
        close(orig_ns);
    }
}

/*
 * Connects to usboot_stream.py on host:port, mounts /debug_ramdisk backed by the PC,
 * and attaches /dev/loop0 (system), /dev/loop1 (vendor), /dev/loop2 (userdata).
 */
static int pc_stream_connect_and_attach(const char *host, int port, char *msg, size_t msg_sz) {
    int orig_ns = -1;
    pc_isolate_usb_netns(&orig_ns);

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        snprintf(msg, msg_sz, "Socket error: %s", strerror(errno));
        pc_restore_netns(orig_ns);
        return -1;
    }

    int one = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef TCP_QUICKACK
    setsockopt(sock, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#endif
    int sbuf = 2 * 1024 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &sbuf, sizeof(sbuf));
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sbuf, sizeof(sbuf));

    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, host, &sin.sin_addr);

    if (connect(sock, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
        snprintf(msg, msg_sz, "Cannot reach PC CLI at %s:%d (%s)", host, port, strerror(errno));
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }

    /* Handshake */
    if (pc_write_exact(sock, "USBT", 4) < 0) {
        snprintf(msg, msg_sz, "Handshake write failed");
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }
    uint8_t hdr[28];
    if (pc_read_exact(sock, hdr, sizeof(hdr)) < 0 || memcmp(hdr, "USBT", 4) != 0) {
        snprintf(msg, msg_sz, "Invalid PC CLI handshake");
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }

    uint64_t sizes[3];
    memcpy(&sizes[0], hdr + 4, 8);
    memcpy(&sizes[1], hdr + 12, 8);
    memcpy(&sizes[2], hdr + 20, 8);
    if (sizes[0] == 0 || sizes[1] == 0 || sizes[2] == 0) {
        snprintf(msg, msg_sz, "PC CLI reported empty image size");
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }

    /* Clear timeouts for long-running block I/O */
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    mknod("/dev/fuse", S_IFCHR | 0666, makedev(10, 229));
    int fuse_fd = open("/dev/fuse", O_RDWR);
    if (fuse_fd < 0) {
        snprintf(msg, msg_sz, "Failed to open /dev/fuse (%s)", strerror(errno));
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }

    mkdir("/debug_ramdisk", 0755);
    char mopts[160];
    snprintf(mopts, sizeof(mopts),
             "fd=%d,rootmode=40000,user_id=0,group_id=0,allow_other,max_read=262144", fuse_fd);
    if (mount("usboot_pc", "/debug_ramdisk", "fuse", MS_NODEV | MS_NOSUID, mopts) < 0) {
        snprintf(msg, msg_sz, "FUSE mount failed (%s)", strerror(errno));
        close(fuse_fd);
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        snprintf(msg, msg_sz, "Fork failed");
        close(fuse_fd);
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }
    if (pid == 0) {
        setsid();
        for (int fd = 3; fd < 64; fd++) {
            if (fd != fuse_fd && fd != sock) close(fd);
        }
        pc_fuse_daemon_loop(fuse_fd, sock, sizes);
        _exit(0);
    }

    /* Parent returns to root netns so Android netd never sees rndis0 */
    pc_restore_netns(orig_ns);
    close(fuse_fd);
    close(sock);
    usleep(100000);

    if (pc_attach_loop(0, "/debug_ramdisk/system.img", 1, sizes[0], msg, msg_sz) < 0 ||
        pc_attach_loop(1, "/debug_ramdisk/vendor.img", 0, sizes[1], msg, msg_sz) < 0 ||
        pc_attach_loop(2, "/debug_ramdisk/userdata.img", 0, sizes[2], msg, msg_sz) < 0) {
        return -1;
    }

    snprintf(msg, msg_sz, "PC Stream attached! loop0/1/2 ready");
    return 0;
}

/* ==================== Experimental: Load-to-RAM & Unplug Engine ==================== */
#include <sys/wait.h>
#include <time.h>

typedef void (*pc_ram_progress_cb_t)(int pct, const char *stage, uint64_t done_bytes,
                                     uint64_t total_bytes, double mbps);

static int pc_ram_sys_is_erofs = 0;
static int pc_ram_vnd_is_erofs = 0;

static uint64_t pc_get_mem_total_bytes(void) {
    FILE *fp = fopen("/proc/meminfo", "r");
    if (!fp) return 0;
    char line[128];
    uint64_t kb = 0;
    while (fgets(line, sizeof(line), fp)) {
        if (sscanf(line, "MemTotal: %llu kB", (unsigned long long *)&kb) == 1) break;
    }
    fclose(fp);
    return kb * 1024ULL;
}

static int pc_is_all_zero(const uint8_t *buf, size_t len) {
    const uint64_t *p = (const uint64_t *)buf;
    size_t n64 = len / 8;
    for (size_t i = 0; i < n64; i++) {
        if (p[i] != 0) return 0;
    }
    for (size_t i = n64 * 8; i < len; i++) {
        if (buf[i] != 0) return 0;
    }
    return 1;
}

static int pc_check_erofs_magic(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    uint32_t magic = 0;
    ssize_t n = pread(fd, &magic, sizeof(magic), 1024);
    close(fd);
    return (n == 4 && magic == 0xE0F5E1E2U);
}

static int pc_stream_disk_to_file(int sock, uint8_t disk_id, const char *stage,
                                  const char *dst_path, uint64_t size,
                                  uint64_t *io_done, uint64_t grand_total,
                                  uint64_t start_ns, pc_ram_progress_cb_t cb,
                                  char *msg, size_t msg_sz) {
    int fd = open(dst_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        snprintf(msg, msg_sz, "Failed to create %s (%s)", dst_path, strerror(errno));
        return -1;
    }
    if (ftruncate(fd, (off_t)size) < 0) {
        snprintf(msg, msg_sz, "Out of RAM sizing %s (%s)", dst_path, strerror(errno));
        close(fd);
        return -1;
    }

    const uint32_t chunk_sz = 2 * 1024 * 1024; /* 2 MB pipelined chunks for max USB RNDIS throughput */
    uint8_t *buf = (uint8_t *)malloc(chunk_sz);
    if (!buf) {
        snprintf(msg, msg_sz, "Malloc failed for RAM stream buffer");
        close(fd);
        return -1;
    }

    uint64_t off = 0;
    uint64_t next_off = 0;
    uint64_t last_cb_bytes = 0;

    /* Helper to queue an OP_READ request (14-byte header) */
    uint8_t req_hdr[14];
    int inflight = 0;
    uint32_t inflight_len = 0;

    /* Queue first request (OP_READ_SPARSE = 4 skips all-zero chunks over USB!) */
    if (next_off < size) {
        uint32_t req = (size - next_off > chunk_sz) ? chunk_sz : (uint32_t)(size - next_off);
        req_hdr[0] = 4; /* OP_READ_SPARSE */
        req_hdr[1] = disk_id;
        memcpy(req_hdr + 2, &next_off, 8);
        memcpy(req_hdr + 10, &req, 4);
        if (pc_write_exact(sock, req_hdr, 14) < 0) {
            snprintf(msg, msg_sz, "Stream send error on %s", stage);
            free(buf);
            close(fd);
            return -1;
        }
        inflight = 1;
        inflight_len = req;
        next_off += req;
    }

    while (inflight) {
        uint32_t cur_len = inflight_len;
        uint64_t cur_off = off;

        /* Receive current chunk header: st==0 (data follows), st==2 (all-zero sparse hole, 0 bytes!) */
        int32_t st = -1;
        if (pc_read_exact(sock, &st, 4) < 0 || (st != 0 && st != 2)) {
            snprintf(msg, msg_sz, "Stream read error on %s at %llu MB (st=%d)",
                     stage, (unsigned long long)(cur_off / (1024ULL * 1024ULL)), st);
            free(buf);
            close(fd);
            return -1;
        }
        if (st == 0) {
            if (pc_read_exact(sock, buf, cur_len) < 0) {
                snprintf(msg, msg_sz, "Stream payload error on %s at %llu MB",
                         stage, (unsigned long long)(cur_off / (1024ULL * 1024ULL)));
                free(buf);
                close(fd);
                return -1;
            }
        }

        /* Pipeline: immediately send NEXT request BEFORE writing to tmpfs / repainting UI! */
        if (next_off < size) {
            uint32_t nreq = (size - next_off > chunk_sz) ? chunk_sz : (uint32_t)(size - next_off);
            req_hdr[0] = 4; /* OP_READ_SPARSE */
            req_hdr[1] = disk_id;
            memcpy(req_hdr + 2, &next_off, 8);
            memcpy(req_hdr + 10, &nreq, 4);
            if (pc_write_exact(sock, req_hdr, 14) < 0) {
                snprintf(msg, msg_sz, "Stream send error on %s", stage);
                free(buf);
                close(fd);
                return -1;
            }
            inflight = 1;
            inflight_len = nreq;
            next_off += nreq;
        } else {
            inflight = 0;
        }

        /* Write only non-zero chunks (sparse holes cost 0 bytes RAM in tmpfs!) */
        if (st == 0 && !pc_is_all_zero(buf, cur_len)) {
            if (pwrite(fd, buf, cur_len, (off_t)cur_off) != (ssize_t)cur_len) {
                snprintf(msg, msg_sz, "RAM full while writing %s (%s)", stage, strerror(errno));
                free(buf);
                close(fd);
                return -1;
            }
        }
        off += cur_len;
        *io_done += cur_len;
        if (cb && (*io_done - last_cb_bytes >= 8 * 1024 * 1024 || off >= size)) {
            last_cb_bytes = *io_done;
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
            double secs = (now_ns > start_ns) ? (double)(now_ns - start_ns) / 1e9 : 0.001;
            double mbps = ((double)(*io_done) / (1024.0 * 1024.0)) / secs;
            int pct = grand_total > 0 ? (int)((*io_done * 100ULL) / grand_total) : 0;
            if (pct > 99 && *io_done < grand_total) pct = 99;
            cb(pct, stage, *io_done, grand_total, mbps);
        }
    }

    free(buf);
    close(fd);
    return 0;
}

/*
 * Streams system/vendor/userdata from PC Stream into RAM (tmpfs), attaches loop0/1/2,
 * resizes userdata in RAM, and closes TCP so the user can unplug USB completely!
 */
static int pc_stream_load_to_ram(const char *host, int port, uint32_t target_userdata_mb,
                                 pc_ram_progress_cb_t cb, char *msg, size_t msg_sz) {
    int orig_ns = -1;
    pc_isolate_usb_netns(&orig_ns);

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        snprintf(msg, msg_sz, "Socket error: %s", strerror(errno));
        pc_restore_netns(orig_ns);
        return -1;
    }

    int one = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef TCP_QUICKACK
    setsockopt(sock, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof(one));
#endif
    int sbuf = 2 * 1024 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &sbuf, sizeof(sbuf));
    setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &sbuf, sizeof(sbuf));

    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, host, &sin.sin_addr);

    if (connect(sock, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
        snprintf(msg, msg_sz, "Cannot reach PC Server at %s:%d — start usboot_stream.py with *-ram.img",
                 host, port);
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }

    if (pc_write_exact(sock, "USBT", 4) < 0) {
        snprintf(msg, msg_sz, "Handshake write failed");
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }
    uint8_t hdr[28];
    if (pc_read_exact(sock, hdr, sizeof(hdr)) < 0 || memcmp(hdr, "USBT", 4) != 0) {
        snprintf(msg, msg_sz, "Invalid PC Server handshake");
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }

    uint64_t sizes[3];
    memcpy(&sizes[0], hdr + 4, 8);
    memcpy(&sizes[1], hdr + 12, 8);
    memcpy(&sizes[2], hdr + 20, 8);
    if (sizes[0] == 0 || sizes[1] == 0 || sizes[2] == 0) {
        snprintf(msg, msg_sz, "PC Server reported empty image size");
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }

    uint64_t mem_total = pc_get_mem_total_bytes();
    uint64_t total_need = sizes[0] + sizes[1] + sizes[2];
    if (sizes[2] > 2048ULL * 1024ULL * 1024ULL) {
        snprintf(msg, msg_sz, "userdata.img is %llu MB — pass userdata-ram.img (1 GB sparse) for RAM Boot!",
                 (unsigned long long)(sizes[2] / (1024ULL * 1024ULL)));
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }
    if (mem_total > 0 && (sizes[0] + sizes[1]) > (mem_total * 75ULL) / 100ULL) {
        snprintf(msg, msg_sz, "system+vendor (%llu MB) too big for RAM (%llu MB) — use system-ram.img!",
                 (unsigned long long)((sizes[0] + sizes[1]) / (1024ULL * 1024ULL)),
                 (unsigned long long)(mem_total / (1024ULL * 1024ULL)));
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }

    tv.tv_sec = 15;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    mkdir("/debug_ramdisk", 0755);
    umount2("/debug_ramdisk", MNT_DETACH);
    if (mount("tmpfs", "/debug_ramdisk", "tmpfs", MS_NOSUID | MS_NODEV, "size=3072m,mode=0755") < 0) {
        snprintf(msg, msg_sz, "RAM tmpfs mount failed (%s)", strerror(errno));
        close(sock);
        pc_restore_netns(orig_ns);
        return -1;
    }

    struct timespec ts0;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    uint64_t start_ns = (uint64_t)ts0.tv_sec * 1000000000ULL + (uint64_t)ts0.tv_nsec;
    uint64_t done = 0;

    if (pc_stream_disk_to_file(sock, 0, "system", "/debug_ramdisk/system.img", sizes[0],
                               &done, total_need, start_ns, cb, msg, msg_sz) < 0 ||
        pc_stream_disk_to_file(sock, 1, "vendor", "/debug_ramdisk/vendor.img", sizes[1],
                               &done, total_need, start_ns, cb, msg, msg_sz) < 0 ||
        pc_stream_disk_to_file(sock, 2, "userdata", "/debug_ramdisk/userdata.img", sizes[2],
                               &done, total_need, start_ns, cb, msg, msg_sz) < 0) {
        close(sock);
        pc_restore_netns(orig_ns);
        umount2("/debug_ramdisk", MNT_DETACH);
        return -1;
    }

    /* All bytes are now in RAM! Close PC connection completely. */
    close(sock);
    pc_restore_netns(orig_ns);

    pc_ram_sys_is_erofs = pc_check_erofs_magic("/debug_ramdisk/system.img");
    pc_ram_vnd_is_erofs = pc_check_erofs_magic("/debug_ramdisk/vendor.img");

    /* Grow sparse userdata.img in tmpfs to user-selected virtual capacity BEFORE attaching loop2 */
    uint64_t ud_final = (uint64_t)target_userdata_mb * 1024ULL * 1024ULL;
    if (ud_final < sizes[2]) ud_final = sizes[2];
    if (ud_final > sizes[2]) {
        truncate("/debug_ramdisk/userdata.img", (off_t)ud_final);
        if (cb) cb(100, "expanding /data", total_need, total_need, 0.0);
        if (access("/system/bin/e2fsck", X_OK) == 0) {
            pid_t cpid = fork();
            if (cpid == 0) {
                int dn = open("/dev/null", O_RDWR);
                if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); close(dn); }
                char *cargv[] = { "/system/bin/e2fsck", "-p", "-f", "/debug_ramdisk/userdata.img", NULL };
                execv("/system/bin/e2fsck", cargv);
                _exit(127);
            }
            if (cpid > 0) waitpid(cpid, NULL, 0);
        }
        if (access("/system/bin/resize2fs", X_OK) == 0) {
            pid_t rpid = fork();
            if (rpid == 0) {
                int dn = open("/dev/null", O_RDWR);
                if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); close(dn); }
                char *rargv[] = { "/system/bin/resize2fs", "-f", "/debug_ramdisk/userdata.img", NULL };
                execv("/system/bin/resize2fs", rargv);
                _exit(127);
            }
            if (rpid > 0) waitpid(rpid, NULL, 0);
        }
    }

    if (pc_attach_loop(0, "/debug_ramdisk/system.img", 1, sizes[0], msg, msg_sz) < 0 ||
        pc_attach_loop(1, "/debug_ramdisk/vendor.img", pc_ram_vnd_is_erofs ? 1 : 0, sizes[1], msg, msg_sz) < 0 ||
        pc_attach_loop(2, "/debug_ramdisk/userdata.img", 0, ud_final, msg, msg_sz) < 0) {
        return -1;
    }

    snprintf(msg, msg_sz, "Loaded %llu MB into RAM (/data=%u MB)! Safe to unplug USB cable now.",
             (unsigned long long)(total_need / (1024ULL * 1024ULL)),
             (unsigned int)(ud_final / (1024ULL * 1024ULL)));
    return 0;
}

#endif /* PC_STREAM_H */
