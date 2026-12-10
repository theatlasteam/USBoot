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

    if (pc_write_exact(sock, req, sizeof(req)) < 0) return -EIO;
    if (op == USBT_OP_WRITE && length > 0) {
        if (pc_write_exact(sock, data, length) < 0) return -EIO;
    }

    int32_t status = -EIO;
    if (pc_read_exact(sock, &status, 4) < 0) return -EIO;
    if (status < 0) return status;

    if (op == USBT_OP_READ && length > 0) {
        if (pc_read_exact(sock, data, length) < 0) return -EIO;
    }
    return status;
}

/* ==================== Minimal Raw /dev/fuse Daemon ==================== */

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
    out.len = (uint32_t)(sizeof(out) + payload_len);
    out.error = error;
    out.unique = unique;

    if (payload_len == 0) {
        (void)write(fuse_fd, &out, sizeof(out));
        return;
    }
    /* Single atomic writev-equivalent buffer */
    static uint8_t reply_buf[sizeof(struct fuse_out_header) + 262144];
    if (payload_len > 262144) payload_len = 262144;
    out.len = (uint32_t)(sizeof(out) + payload_len);
    memcpy(reply_buf, &out, sizeof(out));
    memcpy(reply_buf + sizeof(out), payload, payload_len);
    (void)write(fuse_fd, reply_buf, out.len);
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
                out.max_background = 32;
                out.congestion_threshold = 24;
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

    char ra_path[96];
    snprintf(ra_path, sizeof(ra_path), "/sys/block/loop%d/queue/read_ahead_kb", loop_idx);
    pc_write_str(ra_path, ro ? "512" : "256");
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
    int sbuf = 1024 * 1024;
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

#endif /* PC_STREAM_H */
