/*
 * OmniOS - os/apps/install.c
 *
 * omnios-install: the OmniOS Setup application. Started by init on a live
 * boot when there is a disk to install to (Windows-Setup style), it lets
 * the user pick a disk, warns that it will be erased, and installs OmniOS:
 *
 *   1. writes a GPT with a 128 MB EFI System Partition (FAT32, label
 *      OMNIOS_ESP) and an ext2 data partition (label OMNIOS_DATA) that
 *      fills the rest of the disk
 *   2. formats both (BusyBox mkfs.vfat / mkfs.ext2)
 *   3. copies the running kernel to \EFI\OmniOS\bzImage and
 *      \EFI\BOOT\BOOTX64.EFI (the EFI stub boots straight from firmware)
 *   4. seeds the data partition with the folders OmniOS mounts over
 *      /var/lib/omnios, /root and /home at every boot (see omdisk.c)
 *
 * Firmware boots the kernel on the ESP; init mounts OMNIOS_DATA and the
 * desktop starts with the saved settings, apps and files. OmniOS Update
 * writes new kernels to the ESP, so updates persist across reboots too.
 *
 * Usage:
 *   omnios-install              graphical installer ("Try OmniOS" exits 0)
 *   omnios-install --auto [dev] install to the first (or given) disk, no UI
 *   omnios-install --list       list installable disks
 *
 * Exit codes: 0 installed / closed, 1 failed, 3 no disk to install to.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <linux/fs.h>

#include "../lib/omni.h"

#ifndef BLKGETSIZE64
#define BLKGETSIZE64 _IOR(0x12, 114, size_t)
#endif
#ifndef BLKSSZGET
#define BLKSSZGET _IO(0x12, 104)
#endif
#ifndef BLKRRPART
#define BLKRRPART _IO(0x12, 95)
#endif

#define INST_DIR   "/run/omnios-install"
#define INST_ESP   INST_DIR "/esp"
#define INST_DATA  INST_DIR "/data"
#define DATA_LABEL "OMNIOS_DATA"
#define ESP_LABEL  "OMNIOS_ESP"
#define ESP_MIB    128

#define C_BG     0xff0f172a
#define C_PANEL  0xff1e293b
#define C_CARD   0xfff8fafc
#define C_INK    0xff0f172a
#define C_DIM    0xff64748b
#define C_TEXT   0xffe2e8f0
#define C_MUTED  0xff94a3b8
#define C_BLUE   0xff2563eb
#define C_BLUE_H 0xff1d4ed8
#define C_GREEN  0xff16a34a
#define C_RED    0xffdc2626
#define C_BORDER 0xffcbd5e1

struct disk_info {
    char name[32];
    char dev[64];
    unsigned long long bytes;
    char model[64];
};

#define MAX_DISKS 16

/* ------------------------------------------------------------------ */
/* small helpers                                                      */
/* ------------------------------------------------------------------ */

static void put32le(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}

static void put64le(unsigned char *p, uint64_t v)
{
    put32le(p, (uint32_t)v);
    put32le(p + 4, (uint32_t)(v >> 32));
}

static uint32_t crc32_calc(const void *data, size_t n)
{
    const unsigned char *p = data;
    uint32_t c = 0xFFFFFFFFu;
    size_t i;
    int k;
    for (i = 0; i < n; i++) {
        c ^= p[i];
        for (k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
    }
    return ~c;
}

static ssize_t pread_all(int fd, void *buf, size_t n, off_t off)
{
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, (char *)buf + got, n - got, off + (off_t)got);
        if (r <= 0)
            break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static ssize_t pwrite_all(int fd, const void *buf, size_t n, off_t off)
{
    size_t put = 0;
    while (put < n) {
        ssize_t r = pwrite(fd, (const char *)buf + put, n - put, off + (off_t)put);
        if (r <= 0)
            return -1;
        put += (size_t)r;
    }
    return (ssize_t)put;
}

static void read_trim(const char *path, char *out, size_t n)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t r;
    out[0] = '\0';
    if (fd < 0)
        return;
    r = read(fd, out, n - 1);
    close(fd);
    if (r < 0)
        r = 0;
    out[r] = '\0';
    while (r > 0 && (out[r - 1] == '\n' || out[r - 1] == ' ' ||
                     out[r - 1] == '\t' || out[r - 1] == '\r'))
        out[--r] = '\0';
}

static int mkdir_p(const char *path, mode_t mode)
{
    char tmp[512], *p;
    if (strlen(path) >= sizeof(tmp))
        return -1;
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, mode);
            *p = '/';
        }
    }
    return mkdir(tmp, mode) == 0 || errno == EEXIST ? 0 : -1;
}

static int copy_file(const char *src, const char *dst, mode_t mode)
{
    int in = open(src, O_RDONLY | O_CLOEXEC), out;
    unsigned char buf[65536];
    ssize_t r;
    if (in < 0)
        return -1;
    out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (out < 0) {
        close(in);
        return -1;
    }
    while ((r = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < r) {
            ssize_t w = write(out, buf + off, (size_t)(r - off));
            if (w <= 0) {
                close(in);
                close(out);
                unlink(dst);
                return -1;
            }
            off += w;
        }
    }
    if (r < 0 || fsync(out) != 0) {
        close(in);
        close(out);
        unlink(dst);
        return -1;
    }
    close(in);
    close(out);
    chmod(dst, mode);
    return 0;
}

/* atomically replace dst with a copy of src (same file system) */
static int copy_file_atomic(const char *src, const char *dst, mode_t mode)
{
    char tmp[600];
    if (snprintf(tmp, sizeof(tmp), "%s.new", dst) >= (int)sizeof(tmp))
        return -1;
    unlink(tmp);
    if (copy_file(src, tmp, mode) != 0)
        return -1;
    if (rename(tmp, dst) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* write data to path atomically, fsync before rename */
static int write_file_atomic(const char *path, const void *data, size_t n, mode_t mode)
{
    char tmp[600];
    int fd;
    if (snprintf(tmp, sizeof(tmp), "%s.new", path) >= (int)sizeof(tmp))
        return -1;
    unlink(tmp);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0)
        return -1;
    if (write(fd, data, n) != (ssize_t)n || fsync(fd) != 0) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static int run_tool(char *const argv[])
{
    pid_t pid = fork();
    int st;
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int fd = open("/dev/null", O_RDWR);
        char path[128];
        if (fd >= 0) {
            dup2(fd, 0);
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2)
                close(fd);
        }
        snprintf(path, sizeof(path), "/bin/%s", argv[0]);
        execv(path, argv);
        snprintf(path, sizeof(path), "/sbin/%s", argv[0]);
        execv(path, argv);
        execvp(argv[0], argv);
        _exit(127);
    }
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* ------------------------------------------------------------------ */
/* disks                                                              */
/* ------------------------------------------------------------------ */

static int is_live_iso(const char *name)
{
    char dev[128];
    unsigned char buf[2048];
    int fd;
    ssize_t r;
    DIR *d;
    struct dirent *de;

    snprintf(dev, sizeof(dev), "/dev/%s", name);
    fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        r = pread_all(fd, buf, sizeof(buf), 16 * 2048);
        close(fd);
        if (r == (ssize_t)sizeof(buf) && memcmp(buf + 1, "CD001", 5) == 0 &&
            memcmp(buf + 40, "OMNIOS", 6) == 0)
            return 1;
    }
    /* partition devices of the disk (the live USB stick's ISO) */
    {
        char sp[128];
        snprintf(sp, sizeof(sp), "/sys/block/%s", name);
        d = opendir(sp);
        if (d) {
            while ((de = readdir(d)) != NULL) {
                char dp[160], pb[2048];
                if (strncmp(de->d_name, name, strlen(name)) != 0)
                    continue;
                snprintf(dp, sizeof(dp), "/dev/%s", de->d_name);
                fd = open(dp, O_RDONLY | O_CLOEXEC);
                if (fd < 0)
                    continue;
                r = pread_all(fd, pb, sizeof(pb), 16 * 2048);
                close(fd);
                if (r == (ssize_t)sizeof(pb) && memcmp(pb + 1, "CD001", 5) == 0 &&
                    memcmp(pb + 40, "OMNIOS", 6) == 0) {
                    closedir(d);
                    return 1;
                }
            }
            closedir(d);
        }
    }
    return 0;
}

static int list_disks(struct disk_info *out, int max)
{
    DIR *d = opendir("/sys/block");
    struct dirent *de;
    int n = 0;
    if (!d)
        return 0;
    while ((de = readdir(d)) != NULL && n < max) {
        const char *name = de->d_name;
        char path[256], buf[128];
        unsigned long long size;
        if (name[0] == '.' || strncmp(name, "loop", 4) == 0 ||
            strncmp(name, "ram", 3) == 0 || strncmp(name, "sr", 2) == 0 ||
            strncmp(name, "zram", 4) == 0 || strncmp(name, "dm-", 3) == 0 ||
            strncmp(name, "md", 2) == 0 || strncmp(name, "nbd", 3) == 0)
            continue;
        snprintf(path, sizeof(path), "/sys/block/%s/removable", name);
        read_trim(path, buf, sizeof(buf));
        if (strcmp(buf, "1") == 0)
            continue;
        snprintf(path, sizeof(path), "/sys/block/%s/size", name);
        read_trim(path, buf, sizeof(buf));
        size = strtoull(buf, NULL, 10);
        if (size < 256 * 1024)              /* at least 128 MB */
            continue;
        snprintf(out[n].name, sizeof(out[n].name), "%s", name);
        snprintf(out[n].dev, sizeof(out[n].dev), "/dev/%s", name);
        out[n].bytes = size * 512ULL;
        snprintf(path, sizeof(path), "/sys/block/%s/device/model", name);
        read_trim(path, out[n].model, sizeof(out[n].model));
        if (!out[n].model[0])
            snprintf(path, sizeof(path), "/sys/block/%s/device/name", name);
        if (!out[n].model[0]) {
            read_trim(path, out[n].model, sizeof(out[n].model));
            if (!out[n].model[0])
                snprintf(out[n].model, sizeof(out[n].model),
                         strncmp(name, "nvme", 4) == 0 ? "NVMe disk" :
                         strncmp(name, "vd", 2) == 0 ? "Virtual disk" :
                         strncmp(name, "sd", 2) == 0 ? "SATA/SCSI disk" : "Disk");
        }
        n++;
    }
    closedir(d);
    return n;
}

/* ------------------------------------------------------------------ */
/* GPT                                                                */
/* ------------------------------------------------------------------ */

/* canonical GUID text -> 16 bytes in GPT (mixed-endian) order */
static int guid_parse(const char *s, unsigned char out[16])
{
    unsigned char raw[16];
    int hi = 0, val = 0, digits = 0;
    for (; *s; s++) {
        char c = *s;
        if (c == '-')
            continue;
        if (c >= '0' && c <= '9')
            val = val * 16 + (c - '0');
        else if (c >= 'a' && c <= 'f')
            val = val * 16 + (c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            val = val * 16 + (c - 'A' + 10);
        else
            return -1;
        if (++digits % 2 == 0) {
            if (hi >= 16)
                return -1;
            raw[hi++] = (unsigned char)val;
            val = 0;
        }
    }
    if (hi != 16)
        return -1;
    out[0] = raw[3]; out[1] = raw[2]; out[2] = raw[1]; out[3] = raw[0];
    out[4] = raw[5]; out[5] = raw[4];
    out[6] = raw[7]; out[7] = raw[6];
    memcpy(out + 8, raw + 8, 8);
    return 0;
}

static void guid_new(unsigned char out[16])
{
    char buf[64];
    int fd = open("/proc/sys/kernel/random/uuid", O_RDONLY | O_CLOEXEC);
    ssize_t r = -1;
    if (fd >= 0) {
        r = read(fd, buf, sizeof(buf) - 1);
        close(fd);
    }
    if (r > 0) {
        buf[r] = '\0';
        if (guid_parse(buf, out) == 0)
            return;
    }
    {
        static uint64_t s = 0;
        int i;
        s = (uint64_t)time(NULL) * 6364136223846793005ULL + (uint64_t)getpid() + 1;
        for (i = 0; i < 16; i++) {
            s = s * 6364136223846793005ULL + 1442695040888963407ULL;
            out[i] = (unsigned char)(s >> 33);
        }
        out[7] = (out[7] & 0x0F) | 0x40;     /* version 4 */
        out[8] = (out[8] & 0x3F) | 0x80;     /* variant */
    }
}

static void gpt_entry(unsigned char *e, const char *type_guid,
                      const unsigned char guid[16], uint64_t first,
                      uint64_t last, const char *name)
{
    int i;
    memset(e, 0, 128);
    guid_parse(type_guid, e);
    memcpy(e + 16, guid, 16);
    put64le(e + 32, first);
    put64le(e + 40, last);
    put64le(e + 48, 0);
    for (i = 0; name[i] && i < 35; i++) {
        e[56 + i * 2] = (unsigned char)name[i];
        e[56 + i * 2 + 1] = 0;
    }
}

static void gpt_header(unsigned char *h, uint64_t cur, uint64_t backup,
                       uint64_t first_usable, uint64_t last_usable,
                       uint64_t entries_lba, uint32_t entries_crc,
                       const unsigned char disk_guid[16])
{
    uint32_t crc;
    memset(h, 0, 92);
    memcpy(h, "EFI PART", 8);
    put32le(h + 8, 0x00010000);
    put32le(h + 12, 92);
    put32le(h + 16, 0);
    put32le(h + 20, 0);
    put64le(h + 24, cur);
    put64le(h + 32, backup);
    put64le(h + 40, first_usable);
    put64le(h + 48, last_usable);
    memcpy(h + 56, disk_guid, 16);
    put64le(h + 72, entries_lba);
    put32le(h + 80, 128);
    put32le(h + 84, 128);
    put32le(h + 88, entries_crc);
    crc = crc32_calc(h, 92);
    put32le(h + 16, crc);
}

static int partition_name(const char *dev, int idx, char *out, size_t n)
{
    size_t l = strlen(dev);
    char last = l ? dev[l - 1] : 0;
    if (last >= '0' && last <= '9')
        snprintf(out, n, "%sp%d", dev, idx);
    else
        snprintf(out, n, "%s%d", dev, idx);
    return access(out, F_OK) == 0 ? 0 : -1;
}

/* make sure /dev/<part> exists (devtmpfs normally creates it) */
static int ensure_part_node(const char *partdev)
{
    char path[160], buf[64], *colon;
    int tries;
    const char *base = strrchr(partdev, '/');
    if (!base)
        return -1;
    base++;
    for (tries = 0; tries < 60; tries++) {
        if (access(partdev, F_OK) == 0)
            return 0;
        usleep(50000);
    }
    snprintf(path, sizeof(path), "/sys/class/block/%s/dev", base);
    read_trim(path, buf, sizeof(buf));
    colon = strchr(buf, ':');
    if (!colon)
        return -1;
    *colon = '\0';
    if (mknod(partdev, S_IFBLK | 0600, makedev((unsigned)atoi(buf),
                                               (unsigned)atoi(colon + 1))) != 0)
        return -1;
    return 0;
}

/* write a GPT with ESP (p1) and data (p2); returns 0 or -1 */
static int write_gpt(int fd, unsigned long ssz,
                     uint64_t *p1_start, uint64_t *p1_end,
                     uint64_t *p2_start, uint64_t *p2_end)
{
    uint64_t total = 0, align = (1024 * 1024) / ssz;
    uint64_t first_usable, last_usable, p1_size;
    unsigned char *entries, mbr[512], hdr[512], disk_guid[16], g1[16], g2[16];
    uint32_t ecrc;

    if (ioctl(fd, BLKGETSIZE64, &total) != 0 || total < 64ULL * 1024 * 1024)
        return -1;
    {
        uint64_t sectors = total / ssz;
        if (sectors < align * 2 + 34 + (ESP_MIB * 1024 * 1024) / ssz)
            return -1;
    }
    first_usable = align;
    last_usable = total / ssz - 34;
    p1_size = ((uint64_t)ESP_MIB * 1024 * 1024) / ssz;
    *p1_start = first_usable;
    *p1_end = *p1_start + p1_size - 1;
    *p2_start = *p1_end + 1;
    *p2_end = last_usable;
    if (*p2_end <= *p2_start)
        return -1;

    entries = calloc(1, 128 * 128);
    if (!entries)
        return -1;
    guid_new(disk_guid);
    guid_new(g1);
    guid_new(g2);
    gpt_entry(entries + 0,   "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", g1,
              *p1_start, *p1_end, "OMNIOS_ESP");
    gpt_entry(entries + 128, "0FC63DAF-8483-4772-8E79-3D69D8477DE4", g2,
              *p2_start, *p2_end, "OMNIOS_DATA");
    ecrc = crc32_calc(entries, 128 * 128);

    memset(mbr, 0, sizeof(mbr));
    mbr[446] = 0x00;
    mbr[447] = 0x00; mbr[448] = 0x02; mbr[449] = 0x00;
    mbr[450] = 0xEE;
    mbr[451] = 0xFF; mbr[452] = 0xFF; mbr[453] = 0xFF;
    put32le(mbr + 454, 1);
    {
        uint64_t n = total / ssz - 1;
        put32le(mbr + 458, n > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)n);
    }
    mbr[510] = 0x55;
    mbr[511] = 0xAA;

    if (pwrite_all(fd, mbr, sizeof(mbr), 0) != (ssize_t)sizeof(mbr)) {
        free(entries);
        return -1;
    }
    /* the header is at LBA 1; entries start at LBA 2 */
    if (pwrite_all(fd, entries, 128 * 128, (off_t)(2 * ssz)) != (ssize_t)(128 * 128)) {
        free(entries);
        return -1;
    }
    /* backup entries at last usable + 1 (disk_sectors - 33) */
    if (pwrite_all(fd, entries, 128 * 128, (off_t)((last_usable + 1) * ssz)) !=
        (ssize_t)(128 * 128)) {
        free(entries);
        return -1;
    }
    free(entries);

    gpt_header(hdr, 1, total / ssz - 1, first_usable, last_usable, 2, ecrc, disk_guid);
    if (pwrite_all(fd, hdr, 92, (off_t)(1 * ssz)) != 92)
        return -1;
    gpt_header(hdr, total / ssz - 1, 1, first_usable, last_usable,
               last_usable + 1, ecrc, disk_guid);
    if (pwrite_all(fd, hdr, 92, (off_t)((total / ssz - 1) * ssz)) != 92)
        return -1;
    fsync(fd);
    return 0;
}

/* ------------------------------------------------------------------ */
/* installing                                                         */
/* ------------------------------------------------------------------ */

typedef void (*progress_fn)(int pct, const char *what);

static void set_label_ext(const char *dev, const char *label)
{
    unsigned char vol[16];
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return;
    memset(vol, 0, sizeof(vol));
    strncpy((char *)vol, label, sizeof(vol) - 1);
    (void)pwrite_all(fd, vol, sizeof(vol), 1024 + 0x78);
    fsync(fd);
    close(fd);
}

static void set_label_fat(const char *dev, const char *label)
{
    unsigned char bs[512];
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    int off;
    if (fd < 0)
        return;
    if (pread_all(fd, bs, sizeof(bs), 0) != (ssize_t)sizeof(bs)) {
        close(fd);
        return;
    }
    if (memcmp(bs + 82, "FAT32", 5) == 0)
        off = 71;
    else if (memcmp(bs + 54, "FAT", 3) == 0)
        off = 43;
    else {
        close(fd);
        return;
    }
    memset(bs + off, ' ', 11);
    memcpy(bs + off, label, strlen(label) > 11 ? 11 : strlen(label));
    (void)pwrite_all(fd, bs, sizeof(bs), 0);
    fsync(fd);
    close(fd);
}

static void read_version(char *out, size_t n)
{
    char line[256], name[64], ver[64];
    FILE *f = fopen("/etc/omnios-release", "r");
    snprintf(out, n, "unknown");
    if (!f)
        return;
    if (fgets(line, sizeof(line), f) &&
        sscanf(line, "%63s %63s", name, ver) == 2 && ver[0])
        snprintf(out, n, "%s", ver);
    fclose(f);
}

static int seed_dirs(const char *data, const char *version, const char *dev,
                     const char *p1, const char *p2, char *err, size_t en)
{
    char p[512], conf[512];
    static const char *const dirs[] = {
        "var-lib-omnios", "var-lib-omnios/update", "var-lib-omnios/defender",
        "root", "root/Desktop", "root/Documents", "root/Downloads",
        "root/Pictures", "root/Apps",
        "home", "home/omnios", "home/omnios/Desktop", "home/omnios/Documents",
        "home/omnios/Downloads", "home/omnios/Pictures", "home/omnios/Apps",
        NULL
    };
    int i;
    for (i = 0; dirs[i]; i++) {
        snprintf(p, sizeof(p), "%s/%s", data, dirs[i]);
        if (mkdir_p(p, 0755) != 0) {
            snprintf(err, en, "Couldn't create %s on the data partition: %s",
                     dirs[i], strerror(errno));
            return -1;
        }
    }
    snprintf(p, sizeof(p), "%s/var-lib-omnios/defender", data);
    chmod(p, 0700);

    /* the initial password file */
    snprintf(p, sizeof(p), "%s/var-lib-omnios/shadow", data);
    if (access("/etc/shadow", R_OK) == 0) {
        copy_file("/etc/shadow", p, 0600);
    } else {
        int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd >= 0) {
            const char *sh = "root::20000:0:99999:7:::\n";
            (void)!write(fd, sh, strlen(sh));
            close(fd);
        }
    }

    /* defender definitions shipped in the live image, if any */
    if (access("/var/lib/omnios/defender/defs.txt", R_OK) == 0) {
        snprintf(p, sizeof(p), "%s/var-lib-omnios/defender/defs.txt", data);
        copy_file("/var/lib/omnios/defender/defs.txt", p, 0600);
    }

    snprintf(conf, sizeof(conf),
             "# OmniOS installed system (written by omnios-install)\n"
             "version=%s\n"
             "disk=%s\n"
             "boot_partition=%s\n"
             "data_partition=%s\n"
             "installed=%ld\n",
             version, dev, p1, p2, (long)time(NULL));
    snprintf(p, sizeof(p), "%s/var-lib-omnios/install.conf", data);
    if (write_file_atomic(p, conf, strlen(conf), 0644) != 0) {
        snprintf(err, en, "Couldn't write install.conf: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static int copy_kernel_to_esp(const char *src, const char *esp, char *err, size_t en)
{
    char dst[512];
    struct stat st;

    if (stat(src, &st) != 0 || st.st_size < 4096) {
        snprintf(err, en, "The OmniOS kernel image (%s) is missing.", src);
        return -1;
    }
    snprintf(dst, sizeof(dst), "%s/EFI", esp);
    mkdir_p(dst, 0755);
    snprintf(dst, sizeof(dst), "%s/EFI/BOOT", esp);
    mkdir_p(dst, 0755);
    snprintf(dst, sizeof(dst), "%s/EFI/OmniOS", esp);
    mkdir_p(dst, 0755);

    snprintf(dst, sizeof(dst), "%s/EFI/OmniOS/bzImage", esp);
    if (copy_file_atomic(src, dst, 0644) != 0) {
        snprintf(err, en, "Couldn't copy the kernel to the boot partition: %s",
                 strerror(errno));
        return -1;
    }
    /* UEFI firmware runs \EFI\BOOT\BOOTX64.EFI; the EFI stub kernel is
     * that executable itself */
    snprintf(dst, sizeof(dst), "%s/EFI/BOOT/BOOTX64.EFI", esp);
    if (copy_file_atomic(src, dst, 0644) != 0) {
        snprintf(err, en, "Couldn't write the boot loader (%s): %s",
                 dst, strerror(errno));
        return -1;
    }
    {
        int fd = open(esp, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd >= 0) {
            fsync(fd);
            close(fd);
        }
    }
    return 0;
}

static const char *kernel_source(void)
{
    const char *e = getenv("OMNI_INSTALL_KERNEL");
    if (e && *e)
        return e;
    if (access("/boot/omnios-bzImage", R_OK) == 0)
        return "/boot/omnios-bzImage";
    if (access("/run/omnios/esp/EFI/OmniOS/bzImage", R_OK) == 0)
        return "/run/omnios/esp/EFI/OmniOS/bzImage";
    return "/boot/omnios-bzImage";
}

static int install_to(const char *dev, progress_fn progress, char *err, size_t en)
{
    int fd = -1, mounted_esp = 0, mounted_data = 0, r = -1;
    unsigned long ssz = 512;
    uint64_t p1s = 0, p1e = 0, p2s = 0, p2e = 0;
    char p1[96], p2[96], version[64];
    char *vfat_argv[8];
    char *ext_argv[8];
    const char *ksrc;
    int rc;

    if (progress)
        progress(2, "Partitioning the disk");
    fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, en, "Couldn't open %s: %s", dev, strerror(errno));
        return -1;
    }
    if (ioctl(fd, BLKSSZGET, &ssz) != 0 || ssz < 512 || ssz > 4096)
        ssz = 512;
    if (write_gpt(fd, ssz, &p1s, &p1e, &p2s, &p2e) != 0) {
        snprintf(err, en, "Couldn't write the partition table to %s (the disk may be too small).", dev);
        close(fd);
        return -1;
    }
    (void)p1s; (void)p1e; (void)p2s; (void)p2e;
    ioctl(fd, BLKRRPART, 0);
    close(fd);
    fd = -1;

    if (partition_name(dev, 1, p1, sizeof(p1)) != 0) {
        /* devtmpfs may not have created the node yet; poll for it */
        char last[4];
        size_t l = strlen(dev);
        last[0] = l ? dev[l - 1] : 0;
        if (last[0] >= '0' && last[0] <= '9')
            snprintf(p1, sizeof(p1), "%sp1", dev);
        else
            snprintf(p1, sizeof(p1), "%s1", dev);
    }
    if (partition_name(dev, 2, p2, sizeof(p2)) != 0) {
        char last[4];
        size_t l = strlen(dev);
        last[0] = l ? dev[l - 1] : 0;
        if (last[0] >= '0' && last[0] <= '9')
            snprintf(p2, sizeof(p2), "%sp2", dev);
        else
            snprintf(p2, sizeof(p2), "%s2", dev);
    }
    if (ensure_part_node(p1) != 0 || ensure_part_node(p2) != 0) {
        snprintf(err, en, "The new partitions (%s, %s) didn't appear.", p1, p2);
        return -1;
    }

    if (progress)
        progress(15, "Formatting the EFI System Partition");
    vfat_argv[0] = "mkfs.vfat"; vfat_argv[1] = "-F"; vfat_argv[2] = "32";
    vfat_argv[3] = "-n"; vfat_argv[4] = ESP_LABEL; vfat_argv[5] = p1;
    vfat_argv[6] = NULL;
    rc = run_tool(vfat_argv);
    if (rc != 0) {
        vfat_argv[0] = "mkfs.vfat"; vfat_argv[1] = "-F"; vfat_argv[2] = "32";
        vfat_argv[3] = p1; vfat_argv[4] = NULL;
        rc = run_tool(vfat_argv);
    }
    set_label_fat(p1, ESP_LABEL);
    if (rc != 0) {
        snprintf(err, en, "Couldn't format the EFI System Partition (mkfs.vfat failed).");
        return -1;
    }

    if (progress)
        progress(30, "Formatting the data partition");
    ext_argv[0] = "mkfs.ext2"; ext_argv[1] = "-F"; ext_argv[2] = "-L";
    ext_argv[3] = DATA_LABEL; ext_argv[4] = p2; ext_argv[5] = NULL;
    rc = run_tool(ext_argv);
    if (rc != 0) {
        ext_argv[0] = "mkfs.ext2"; ext_argv[1] = "-F"; ext_argv[2] = p2;
        ext_argv[3] = NULL;
        rc = run_tool(ext_argv);
    }
    set_label_ext(p2, DATA_LABEL);
    if (rc != 0) {
        snprintf(err, en, "Couldn't format the data partition (mkfs.ext2 failed).");
        return -1;
    }

    mkdir_p(INST_DIR, 0755);
    mkdir_p(INST_ESP, 0755);
    mkdir_p(INST_DATA, 0755);
    if (mount(p1, INST_ESP, "vfat", 0, NULL) != 0) {
        snprintf(err, en, "Couldn't mount the EFI System Partition: %s", strerror(errno));
        return -1;
    }
    mounted_esp = 1;
    if (mount(p2, INST_DATA, "ext4", 0, NULL) != 0 &&
        mount(p2, INST_DATA, "ext2", 0, NULL) != 0) {
        snprintf(err, en, "Couldn't mount the data partition: %s", strerror(errno));
        goto out;
    }
    mounted_data = 1;

    if (progress)
        progress(45, "Copying the OmniOS system");
    ksrc = kernel_source();
    if (copy_kernel_to_esp(ksrc, INST_ESP, err, en) != 0)
        goto out;

    if (progress)
        progress(75, "Preparing your files");
    read_version(version, sizeof(version));
    if (seed_dirs(INST_DATA, version, dev, p1, p2, err, en) != 0)
        goto out;

    if (progress)
        progress(95, "Finishing");
    sync();
    r = 0;
out:
    sync();
    if (mounted_data) {
        umount(INST_DATA);
        mounted_data = 0;
    }
    if (mounted_esp) {
        umount(INST_ESP);
        mounted_esp = 0;
    }
    if (r == 0 && progress)
        progress(100, "Installed");
    return r;
}

/* ------------------------------------------------------------------ */
/* tiny framebuffer GUI                                               */
/* ------------------------------------------------------------------ */

static struct osfb g_fb;
static struct raster g_r;
static int g_sw, g_sh;

static void fill(int x, int y, int w, int h, uint32_t c)
{
    raster_fill(&g_r, x, y, w, h, c);
}

static void box(int x, int y, int w, int h, uint32_t fillc, uint32_t border)
{
    fill(x, y, w, h, border);
    fill(x + 1, y + 1, w - 2, h - 2, fillc);
}

static int text_w(const char *s, int scale)
{
    return (int)strlen(s) * 8 * scale;
}

static void text(int x, int y, const char *s, int scale, uint32_t c)
{
    int x0 = x;
    for (; *s; s++) {
        const unsigned char *gl;
        int gx, gy;
        if (*s == '\n') {
            x = x0;
            y += 10 * scale;
            continue;
        }
        gl = omni_glyph8(*s == '\t' ? ' ' : (unsigned char)*s);
        if (*s != ' ') {
            for (gy = 0; gy < 8; gy++)
                for (gx = 0; gx < 8; gx++)
                    if ((gl[gy] >> gx) & 1)
                        fill(x + gx * scale, y + gy * scale, scale, scale, c);
        }
        x += 8 * scale;
    }
}

static void text_center(int cx, int y, const char *s, int scale, uint32_t c)
{
    text(cx - text_w(s, scale) / 2, y, s, scale, c);
}

static void fmt_gb(char *out, size_t n, unsigned long long bytes)
{
    unsigned long long gb10 = bytes / 1000000000ULL;
    if (gb10 >= 100)
        snprintf(out, n, "%llu GB", gb10);
    else
        snprintf(out, n, "%.1f GB", (double)bytes / 1000000000.0);
}

static int hit(int px, int py, int x, int y, int w, int h)
{
    return px >= x && py >= y && px < x + w && py < y + h;
}

enum { ST_PICK, ST_CONFIRM, ST_BUSY, ST_DONE, ST_FAIL };
static int g_state = ST_PICK;
static struct disk_info g_disks[MAX_DISKS];
static int g_ndisks, g_sel;
static int g_px, g_py, g_moved;
static char g_msg[256];
static int g_progress;

/* button geometry, recomputed in render and click handling */
static void buttons(int state, int *bx, int *by, int *bw, int *bh, int *n)
{
    int w = g_sw, y = g_sh - 84;
    if (state == ST_PICK) {
        *bw = 190; *bh = 44;
        bx[0] = w / 2 - 200; by[0] = y; bx[1] = w / 2 + 10; by[1] = y;
        *n = 2;
    } else if (state == ST_CONFIRM) {
        *bw = 230; *bh = 44;
        bx[0] = w / 2 - 245; by[0] = y; bx[1] = w / 2 + 15; by[1] = y;
        *n = 2;
    } else if (state == ST_DONE) {
        *bw = 190; *bh = 44;
        bx[0] = w / 2 - 200; by[0] = y; bx[1] = w / 2 + 10; by[1] = y;
        *n = 2;
    } else if (state == ST_FAIL) {
        *bw = 190; *bh = 44;
        bx[0] = w / 2 - 95; by[0] = y; bx[1] = 0; by[1] = y;
        *n = 1;
    } else {
        *n = 0;
    }
}

static void render(void)
{
    int bx[2], by[2], bw = 0, bh = 0, n = 0, i;
    int cx = g_sw / 2;

    fill(0, 0, g_sw, g_sh, C_BG);
    fill(0, 0, g_sw, 78, C_PANEL);
    text(36, 20, "Install OmniOS", 3, C_TEXT);
    {
        char v[80];
        read_version(v, sizeof(v));
        text(36, 50, "Set up OmniOS on your computer", 1, C_MUTED);
        if (v[0]) {
            char line[120];
            snprintf(line, sizeof(line), "OmniOS %s  -  live image", v);
            text(g_sw - 36 - text_w(line, 1), 32, line, 1, C_MUTED);
        }
    }

    if (g_state == ST_PICK) {
        int lx = 36, ly = 104, lw = g_sw / 2 - 20, row_h = 56;
        text(lx, ly - 24, "Where do you want to install OmniOS?", 2, C_TEXT);
        fill(lx, ly, lw, 2, 0x334155);
        for (i = 0; i < g_ndisks; i++) {
            char sz[32], line[128];
            int y = ly + 12 + i * row_h;
            int hot = hit(g_px, g_py, lx, y, lw, row_h - 6);
            if (i == g_sel || hot)
                box(lx, y, lw, row_h - 6, i == g_sel ? 0x1d4ed8 : 0x1e293b,
                    i == g_sel ? 0x60a5fa : 0x334155);
            fmt_gb(sz, sizeof(sz), g_disks[i].bytes);
            snprintf(line, sizeof(line), "%s  (%s)", g_disks[i].dev, sz);
            text(lx + 16, y + 12, line, 2, C_TEXT);
            text(lx + 16, y + 32, g_disks[i].model, 1, C_MUTED);
            if (i == g_sel)
                text(lx + lw - 26, y + 18, ">", 2, C_TEXT);
        }
        if (g_ndisks == 0)
            text(lx, ly + 28, "No disk was found to install OmniOS on.", 2, C_MUTED);
        /* info card on the right */
        {
            int ix = g_sw / 2 + 24, iy = 86;
            box(ix, iy, g_sw - ix - 36, g_sh - iy - 116, C_PANEL, 0x334155);
            text(ix + 22, iy + 20, "Installing OmniOS will:", 2, C_TEXT);
            text(ix + 22, iy + 58, "- erase the selected disk", 1, C_MUTED);
            text(ix + 22, iy + 78, "- create an EFI boot partition", 1, C_MUTED);
            text(ix + 22, iy + 98, "- format a data partition for your files", 1, C_MUTED);
            text(ix + 22, iy + 118, "- copy the OmniOS system to the disk", 1, C_MUTED);
            text(ix + 22, iy + 162, "After installation, OmniOS starts from this", 1, C_MUTED);
            text(ix + 22, iy + 182, "disk, with your files and updates kept.", 1, C_MUTED);
            text(ix + 22, iy + 230, "Pick a disk, then choose Install OmniOS.", 1, C_MUTED);
            text(ix + 22, iy + 250, "Choose Try OmniOS to keep using the live image.", 1, C_MUTED);
        }
        buttons(ST_PICK, bx, by, &bw, &bh, &n);
        box(bx[0], by[0], bw, bh, 0x334155, 0x64748b);
        text_center(bx[0] + bw / 2, by[0] + 14, "Try OmniOS", 2, C_TEXT);
        box(bx[1], by[1], bw, bh, C_BLUE, 0x93c5fd);
        text_center(bx[1] + bw / 2, by[1] + 14, "Install OmniOS", 2, 0xffffff);
    } else if (g_state == ST_CONFIRM) {
        char sz[32], line[160];
        int cw = 760, x = cx - cw / 2, y = 150;
        fmt_gb(sz, sizeof(sz), g_disks[g_sel].bytes);
        box(x, y, cw, 300, C_PANEL, 0xf59e0b);
        text(x + 30, y + 28, "Erase this disk and install OmniOS?", 3, C_TEXT);
        snprintf(line, sizeof(line), "%s  (%s)  %s", g_disks[g_sel].dev, sz,
                 g_disks[g_sel].model);
        text(x + 30, y + 92, line, 2, 0xfbbf24);
        text(x + 30, y + 142, "Everything on the disk will be permanently deleted,", 1, C_TEXT);
        text(x + 30, y + 160, "including files from other operating systems.", 1, C_TEXT);
        text(x + 30, y + 200, "OmniOS will be installed to this disk and the computer", 1, C_MUTED);
        text(x + 30, y + 218, "will start OmniOS from it.", 1, C_MUTED);
        text(x + 30, y + 256, "Esc: go back", 1, C_MUTED);
        buttons(ST_CONFIRM, bx, by, &bw, &bh, &n);
        box(bx[0], by[0], bw, bh, 0x334155, 0x64748b);
        text_center(bx[0] + bw / 2, by[0] + 14, "Cancel", 2, C_TEXT);
        box(bx[1], by[1], bw, bh, C_RED, 0xfca5a5);
        text_center(bx[1] + bw / 2, by[1] + 14, "Erase and install", 2, 0xffffff);
    } else if (g_state == ST_BUSY) {
        int cw = 760, x = cx - cw / 2, y = 220;
        box(x, y, cw, 230, C_PANEL, 0x334155);
        text(x + 30, y + 26, "Installing OmniOS", 3, C_TEXT);
        text(x + 30, y + 84, g_msg, 2, C_MUTED);
        fill(x + 30, y + 138, cw - 60, 18, 0x0f172a);
        if (g_progress > 0)
            fill(x + 30, y + 138, (cw - 60) * g_progress / 100, 18, C_BLUE);
        {
            char pc[16];
            snprintf(pc, sizeof(pc), "%d%%", g_progress);
            text(x + 30, y + 170, pc, 2, C_MUTED);
            text(x + cw - 30 - text_w("Please wait...", 1), y + 176,
                 "Please wait...", 1, C_MUTED);
        }
    } else {
        int success = g_state == ST_DONE;
        int cw = 760, x = cx - cw / 2, y = 190;
        box(x, y, cw, 250, C_PANEL, success ? C_GREEN : C_RED);
        text(x + 30, y + 30, success ? "OmniOS is installed" : "Installation failed",
             3, success ? 0x86efac : 0xfca5a5);
        text(x + 30, y + 100, g_msg, 1, C_TEXT);
        if (success) {
            char sz[32], line[160];
            fmt_gb(sz, sizeof(sz), g_disks[g_sel].bytes);
            snprintf(line, sizeof(line), "%s (%s) now starts OmniOS from its EFI boot partition.",
                     g_disks[g_sel].dev, sz);
            text(x + 30, y + 126, line, 1, C_MUTED);
            text(x + 30, y + 146, "Your files, apps and updates will be kept on the data partition.", 1, C_MUTED);
        } else {
            text(x + 30, y + 130, "Nothing was changed on the disk, or the disk may be damaged.", 1, C_MUTED);
        }
        buttons(g_state, bx, by, &bw, &bh, &n);
        if (success) {
            box(bx[0], by[0], bw, bh, 0x334155, 0x64748b);
            text_center(bx[0] + bw / 2, by[0] + 14, "Close", 2, C_TEXT);
            box(bx[1], by[1], bw, bh, C_BLUE, 0x93c5fd);
            text_center(bx[1] + bw / 2, by[1] + 14, "Restart now", 2, 0xffffff);
        } else {
            box(bx[0], by[0], bw, bh, C_BLUE, 0x93c5fd);
            text_center(bx[0] + bw / 2, by[0] + 14, "Close", 2, 0xffffff);
        }
    }

    /* pointer: a small arrow */
    {
        int j;
        for (j = 0; j < 16; j++)
            fill(g_px + j, g_py + j, 2, 2, 0xf8fafc);
        fill(g_px, g_py, 2, 16, 0xf8fafc);
        fill(g_px, g_py, 10, 2, 0xf8fafc);
        fill(g_px + 2, g_py + 2, 2, 12, 0x0f172a);
    }
}

static void ui_progress(int pct, const char *what)
{
    g_progress = pct;
    snprintf(g_msg, sizeof(g_msg), "%s...", what);
    render();
}

static int do_install(void)
{
    char err[300] = "";
    g_state = ST_BUSY;
    g_progress = 0;
    snprintf(g_msg, sizeof(g_msg), "Preparing...");
    render();
    if (install_to(g_disks[g_sel].dev, ui_progress, err, sizeof(err)) != 0) {
        g_state = ST_FAIL;
        snprintf(g_msg, sizeof(g_msg), "%s", err[0] ? err : "The installation failed.");
        render();
        return -1;
    }
    g_state = ST_DONE;
    snprintf(g_msg, sizeof(g_msg), "Restart your computer to start OmniOS, or continue using the live image.");
    render();
    return 0;
}

static int restart_now(void)
{
    sync();
    sleep(1);
    reboot(RB_AUTOBOOT);
    /* if the kernel refused (e.g. an unprivileged test), stay here */
    return -1;
}

static int ui_action(int button_index, int key)
{
    (void)key;
    if (g_state == ST_DONE) {
        if (button_index == 0)
            return 1;                    /* Close */
        if (button_index == 1) {
            restart_now();
            return 1;
        }
        return 0;
    }
    if (g_state == ST_FAIL) {
        if (button_index == 0)
            return 1;
        return 0;
    }
    if (g_state == ST_PICK) {
        if (button_index == 1 && g_ndisks > 0) {
            g_state = ST_CONFIRM;
            render();
            return 0;
        }
        if (button_index == 0)
            return 1;
        return 0;
    }
    if (g_state == ST_CONFIRM) {
        if (button_index == 1) {
            do_install();
            return 0;
        }
        if (button_index == 0) {
            g_state = ST_PICK;
            render();
            return 0;
        }
        return 0;
    }
    return 0;
}

static int run_gui(void)
{
    struct omni_devs devs;
    struct omni_input e;
    struct pollfd pfds[24];
    int n, i, quit = 0;

    g_ndisks = list_disks(g_disks, MAX_DISKS);
    for (i = 0; i < g_ndisks; i++)
        if (is_live_iso(g_disks[i].name)) {
            int j;
            for (j = i; j + 1 < g_ndisks; j++)
                g_disks[j] = g_disks[j + 1];
            g_ndisks--;
            i--;
        }
    if (g_ndisks == 0) {
        printf("omnios-install: no disk to install to\n");
        return 3;
    }

    osfb_wait("/dev/fb0", 50, 200);
    if (osfb_open(&g_fb, "/dev/fb0") < 0) {
        fprintf(stderr, "omnios-install: can't open /dev/fb0: %s\n", strerror(errno));
        return 1;
    }
    g_r = fb_raster(&g_fb);
    g_sw = g_r.w;
    g_sh = g_r.h;
    g_px = g_sw / 2;
    g_py = g_sh / 2;
    g_moved = 1;
    g_sel = 0;

    omni_devs_open(&devs);
    n = omni_devs_nfds(&devs);
    render();

    while (!quit) {
        int bx[2], by[2], bw, bh, bn, clicked = -1, j;
        if (n > 0) {
            omni_devs_fill(&devs, pfds);
            if (poll(pfds, (nfds_t)n, 500) < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            for (i = 0; i < n; i++)
                if (pfds[i].revents & POLLIN)
                    omni_devs_drain(&devs, i);
        } else {
            poll(NULL, 0, 200);
        }
        buttons(g_state, bx, by, &bw, &bh, &bn);
        while (omni_input_next(&e) == 0) {
            if (e.type == 2) {
                g_px += e.dx;
                g_py += e.dy;
                if (g_px < 0) g_px = 0;
                if (g_py < 0) g_py = 0;
                if (g_px >= g_sw) g_px = g_sw - 1;
                if (g_py >= g_sh) g_py = g_sh - 1;
                g_moved = 1;
            } else if (e.type == 4) {
                g_px = (int)((long)e.dx * (g_sw - 1) / 65535);
                g_py = (int)((long)e.dy * (g_sh - 1) / 65535);
                g_moved = 1;
            } else if (e.type == 3) {
                if (e.key == 1 && e.pressed) {
                    if (g_state == ST_PICK) {
                        /* click a disk row */
                        int lx = 36, ly = 104, lw = g_sw / 2 - 20, row_h = 56;
                        for (j = 0; j < g_ndisks; j++)
                            if (hit(g_px, g_py, lx, ly + 12 + j * row_h, lw, row_h - 6))
                                g_sel = j;
                    }
                    for (j = 0; j < bn; j++)
                        if (hit(g_px, g_py, bx[j], by[j], bw, bh))
                            clicked = j;
                    if (clicked >= 0)
                        quit = ui_action(clicked, 0);
                    render();
                }
            } else if (e.type == 1 && e.pressed) {
                if (e.key == OMNI_KEY_UP && g_sel > 0) {
                    g_sel--;
                    render();
                } else if (e.key == OMNI_KEY_DOWN && g_sel + 1 < g_ndisks) {
                    g_sel++;
                    render();
                } else if (e.key == OMNI_KEY_ENTER || e.key == OMNI_KEY_KPENTER) {
                    if (g_state == ST_CONFIRM)
                        do_install();
                    else if (g_state == ST_PICK)
                        quit = ui_action(1, 0);
                    else if (g_state == ST_DONE)
                        quit = ui_action(1, 0);
                    else if (g_state == ST_FAIL)
                        quit = ui_action(0, 0);
                    else
                        render();
                } else if (e.key == OMNI_KEY_ESC) {
                    if (g_state == ST_CONFIRM) {
                        g_state = ST_PICK;
                        render();
                    } else if (g_state == ST_PICK) {
                        quit = 1;
                    } else if (g_state == ST_DONE || g_state == ST_FAIL) {
                        quit = 1;
                    }
                } else if (e.key == OMNI_KEY_TAB && g_state == ST_PICK) {
                    g_sel = (g_sel + 1) % g_ndisks;
                    render();
                }
            }
        }
        if (g_moved) {
            render();
            g_moved = 0;
        }
    }
    omni_devs_close(&devs);
    osfb_close(&g_fb);
    return 0;
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    int i, auto_mode = 0, list_mode = 0, reboot_after = 0;
    const char *want = NULL;
    char err[300] = "";

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--auto") == 0)
            auto_mode = 1;
        else if (strcmp(argv[i], "--list") == 0)
            list_mode = 1;
        else if (strcmp(argv[i], "--reboot") == 0)
            reboot_after = 1;
        else if (!want)
            want = argv[i];
    }
    signal(SIGPIPE, SIG_IGN);

    if (list_mode || auto_mode) {
        int nd = list_disks(g_disks, MAX_DISKS), j, pick = -1;
        for (j = 0; j < nd; j++) {
            if (is_live_iso(g_disks[j].name)) {
                int k;
                for (k = j; k + 1 < nd; k++)
                    g_disks[k] = g_disks[k + 1];
                nd--;
                j--;
            }
        }
        if (list_mode) {
            for (j = 0; j < nd; j++) {
                char sz[32];
                fmt_gb(sz, sizeof(sz), g_disks[j].bytes);
                printf("%s %s %s\n", g_disks[j].dev, sz, g_disks[j].model);
            }
            return 0;
        }
        if (want) {
            for (j = 0; j < nd; j++)
                if (strcmp(g_disks[j].dev, want) == 0 ||
                    strcmp(g_disks[j].name, want) == 0)
                    pick = j;
            if (pick < 0) {
                fprintf(stderr, "omnios-install: no such disk: %s\n", want);
                return 3;
            }
        } else if (nd > 0) {
            pick = 0;
        }
        if (pick < 0) {
            fprintf(stderr, "omnios-install: no disk to install to\n");
            return 3;
        }
        printf("omnios-install: installing OmniOS to %s (%s)\n",
               g_disks[pick].dev, g_disks[pick].model);
        fflush(stdout);
        if (install_to(g_disks[pick].dev, NULL, err, sizeof(err)) != 0) {
            fprintf(stderr, "omnios-install: %s\n", err);
            return 1;
        }
        printf("omnios-install: installed to %s\n", g_disks[pick].dev);
        fflush(stdout);
        if (reboot_after) {
            sync();
            sleep(1);
            reboot(RB_AUTOBOOT);
        }
        return 0;
    }
    return run_gui();
}
