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

/* light Windows 11-style Setup palette (plain 0xRRGGBB) */
#define C_BG_TOP   0xeaf2fc
#define C_BG_BOT   0xf6f9fd
#define C_CARD     0xffffff
#define C_CARD_BD  0xdde4ee
#define C_INK      0x1b1f24
#define C_DIM      0x5f6b7a
#define C_TEXT     0x1f2937
#define C_MUTE     0x7c8796
#define C_BLUE     0x0067c0
#define C_BLUE_H   0x005a9e
#define C_BLUE_SOFT 0xdbeafe
#define C_GREEN    0x107c10
#define C_RED      0xc42b1c
#define C_RED_H    0xa32618
#define C_RED_SOFT 0xfdf2f1
#define C_RED_LINE 0xf3c6c1
#define C_RULE     0xe6eaf0
#define C_DISC_OFF 0xdde3ec
#define C_FIELD    0xf2f6fb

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
/* framebuffer GUI: a modern, light Windows 11-style Setup            */
/* ------------------------------------------------------------------ */

static struct osfb g_fb;
static struct raster g_r;
static int g_sw, g_sh;

static void fill(int x, int y, int w, int h, uint32_t c)
{
    raster_fill(&g_r, x, y, w, h, c);
}

/* filled rounded rectangle */
static void rrect(int x, int y, int w, int h, int r, uint32_t c)
{
    int yy;

    if (w <= 0 || h <= 0)
        return;
    if (r < 0)
        r = 0;
    if (r > w / 2)
        r = w / 2;
    if (r > h / 2)
        r = h / 2;
    if (r == 0) {
        fill(x, y, w, h, c);
        return;
    }
    for (yy = 0; yy < h; yy++) {
        int row = yy < h - yy - 1 ? yy : h - 1 - yy;
        int inset = 0;
        if (row < r) {
            int dy = r - row;
            while (inset < r && (r - inset) * (r - inset) + dy * dy > r * r)
                inset++;
        }
        fill(x + inset, y + yy, w - 2 * inset, 1, c);
    }
}

/* rounded rectangle with a (t-pixel, at least 1) border */
static void rbox(int x, int y, int w, int h, int r, int t, uint32_t fillc,
                 uint32_t border)
{
    rrect(x, y, w, h, r, border);
    if (t < 1)
        t = 1;
    if (w > 2 * t && h > 2 * t) {
        int ir = r - t;
        if (ir < 0)
            ir = 0;
        rrect(x + t, y + t, w - 2 * t, h - 2 * t, ir, fillc);
    }
}

/* filled circle of radius r (about 2r - 1 pixels across) */
static void disc(int cx, int cy, int r, uint32_t c)
{
    int dy;

    if (r <= 0)
        return;
    for (dy = -r + 1; dy <= r - 1; dy++) {
        int dx = 0;
        while (dx * dx + dy * dy < r * r)
            dx++;
        fill(cx - dx + 1, cy + dy, dx * 2 - 1, 1, c);
    }
}

/* 1-pixel Bresenham line */
static void line(int x0, int y0, int x1, int y1, uint32_t c)
{
    int dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int dy = y1 > y0 ? y1 - y0 : y0 - y1;
    int sx = x0 < x1 ? 1 : -1;
    int sy = y0 < y1 ? 1 : -1;
    int err = dx - dy;

    for (;;) {
        fill(x0, y0, 1, 1, c);
        if (x0 == x1 && y0 == y1)
            break;
        {
            int e2 = 2 * err;
            if (e2 > -dy) {
                err -= dy;
                x0 += sx;
            }
            if (e2 < dx) {
                err += dx;
                y0 += sy;
            }
        }
    }
}

/* a thick line: drawn t times side by side */
static void line_t(int x0, int y0, int x1, int y1, int t, uint32_t c)
{
    int i, j;

    if (t < 1)
        t = 1;
    for (j = 0; j < t; j++)
        for (i = 0; i < t; i++)
            line(x0 + i - t / 2, y0 + j - t / 2,
                 x1 + i - t / 2, y1 + j - t / 2, c);
}

static void draw_check(int cx, int cy, int s, int t, uint32_t c)
{
    line_t(cx - s, cy, cx - s / 3, cy + s * 2 / 3, t, c);
    line_t(cx - s / 3, cy + s * 2 / 3, cx + s, cy - s * 2 / 3, t, c);
}

static void draw_cross(int cx, int cy, int s, int t, uint32_t c)
{
    line_t(cx - s, cy - s, cx + s, cy + s, t, c);
    line_t(cx + s, cy - s, cx - s, cy + s, t, c);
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

static void text_right(int rx, int y, const char *s, int scale, uint32_t c)
{
    text(rx - text_w(s, scale), y, s, scale, c);
}

/* draw s at the largest scale (up to pref) that fits in w pixels */
static void text_fit(int x, int y, int w, const char *s, int pref, uint32_t c)
{
    int sc = pref;

    if (w < 8)
        w = 8;
    while (sc > 1 && text_w(s, sc) > w)
        sc--;
    text(x, y, s, sc, c);
}

static int vtext_y(int y, int h, int scale)
{
    return y + (h - 8 * scale) / 2;
}

/* copy at most maxc characters of s, ending in ".." when cut */
static void fit_copy(char *out, size_t on, const char *s, int maxc)
{
    int n = (int)strlen(s);

    if (maxc < 1)
        maxc = 1;
    if (n <= maxc)
        snprintf(out, on, "%s", s);
    else if (maxc <= 2)
        snprintf(out, on, "%.*s", maxc, s);
    else
        snprintf(out, on, "%.*s..", maxc - 2, s);
}

/* how many characters of s go on the next wrapped line (maxc wide) */
static int wrap_take(const char *s, int maxc)
{
    int len = (int)strlen(s), take;

    if (len <= maxc)
        return len;
    take = maxc;
    while (take > 0 && s[take] != ' ')
        take--;
    if (take <= 0)
        take = maxc;
    return take;
}

/* word-wrapped text; returns the number of lines drawn */
static int wrap_text(int x, int y, int w, const char *s, int scale, int line_h,
                     uint32_t c, int max_lines)
{
    int lines = 0, maxc = w / (8 * scale);

    if (maxc < 1)
        maxc = 1;
    while (*s && lines < max_lines) {
        int take = wrap_take(s, maxc);
        char buf[256];
        int n = take > (int)sizeof(buf) - 1 ? (int)sizeof(buf) - 1 : take;

        memcpy(buf, s, (size_t)n);
        buf[n] = '\0';
        while (n > 0 && buf[n - 1] == ' ')
            buf[--n] = '\0';
        text(x, y, buf, scale, c);
        y += line_h;
        lines++;
        if (take >= (int)strlen(s))
            break;
        s += take;
        while (*s == ' ')
            s++;
    }
    return lines;
}

static int wrap_count(const char *s, int w, int scale)
{
    int lines = 0, maxc = w / (8 * scale);

    if (maxc < 1)
        maxc = 1;
    while (*s) {
        int take = wrap_take(s, maxc);
        lines++;
        if (take >= (int)strlen(s))
            break;
        s += take;
        while (*s == ' ')
            s++;
    }
    return lines;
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

/* the mouse pointer: a crisp arrow with a dark outline */
static const char *const g_cursor_rows[] = {
    "X...........",
    "XX..........",
    "XWX.........",
    "XWWX........",
    "XWWWX.......",
    "XWWWWX......",
    "XWWWWWX.....",
    "XWWWWWWX....",
    "XWWWWWWWX...",
    "XWWWWWWWWX..",
    "XWWWWWWWWWX.",
    "XWWWWWWWWWWX",
    "XWWWWWXXXXXX",
    "XWWXWWX.....",
    "XWX.XWWX....",
    "XX..XWWX....",
    "X....XWWX...",
    ".....XWWX...",
    "......XX....",
};

static void draw_cursor(int x, int y)
{
    int r, c;

    for (r = 0; r < (int)(sizeof(g_cursor_rows) / sizeof(g_cursor_rows[0])); r++) {
        const char *row = g_cursor_rows[r];
        for (c = 0; row[c]; c++) {
            if (row[c] == 'X')
                fill(x + c, y + r, 1, 1, 0x101418);
            else if (row[c] == 'W')
                fill(x + c, y + r, 1, 1, 0xffffff);
        }
    }
}

enum { ST_PICK, ST_CONFIRM, ST_BUSY, ST_DONE, ST_FAIL };
static int g_state = ST_PICK;
static struct disk_info g_disks[MAX_DISKS];
static int g_ndisks, g_sel, g_disk_top;
static int g_px, g_py, g_moved;
static char g_msg[256];
static int g_progress;

/* all clickable geometry, shared by rendering and hit-testing */
struct layout {
    int card_x, card_y, card_w, card_h;
    int body_x, body_y, body_w, body_h;
    int foot_y, foot_h;
    int stepper_y;
    int bx[2], by[2], bw[2], bh, bn;    /* footer buttons                 */
    int disk_x, disk_y, disk_w, disk_h, disk_step, disk_vis;
    int sum_x, sum_y, sum_w, sum_h;     /* Pick page summary card         */
    int btn_hot, disk_hot;              /* hovered button / disk, or -1   */
};
static struct layout g_lay;

static const char *btn_label(int state, int idx)
{
    if (state == ST_PICK)
        return idx == 0 ? "Try OmniOS" : "Install OmniOS";
    if (state == ST_CONFIRM)
        return idx == 0 ? "Back" : "Erase disk and install";
    if (state == ST_DONE)
        return idx == 0 ? "Close" : "Restart now";
    if (state == ST_FAIL)
        return "Close";
    return "";
}

static int btn_count(int state)
{
    if (state == ST_BUSY)
        return 0;
    if (state == ST_FAIL)
        return 1;
    return 2;
}

static void layout(void)
{
    int margin = g_sw < 900 ? 16 : 32;
    int cw, ch, pad, right, i, avail;

    cw = g_sw - 2 * margin;
    if (cw > 920)
        cw = 920;
    if (cw < 320)
        cw = g_sw;
    ch = g_sh - 2 * margin;
    if (ch > 600)
        ch = 600;
    if (ch < 320)
        ch = g_sh;

    memset(&g_lay, 0, sizeof(g_lay));
    g_lay.card_x = (g_sw - cw) / 2;
    g_lay.card_y = (g_sh - ch) / 2;
    g_lay.card_w = cw;
    g_lay.card_h = ch;
    pad = cw < 640 ? 22 : 32;
    g_lay.body_x = g_lay.card_x + pad;
    g_lay.body_w = cw - 2 * pad;
    g_lay.foot_h = 66;
    g_lay.foot_y = g_lay.card_y + ch - g_lay.foot_h;
    g_lay.stepper_y = g_lay.card_y + 100;
    g_lay.body_y = g_lay.card_y + 166;
    g_lay.body_h = g_lay.foot_y - g_lay.body_y - 8;
    if (g_lay.body_h < 120)
        g_lay.body_h = 120;

    /* footer buttons, right aligned; index 1 is the primary action */
    g_lay.bn = btn_count(g_state);
    g_lay.bh = 40;
    right = g_lay.card_x + cw - pad;
    for (i = g_lay.bn - 1; i >= 0; i--) {
        const char *lbl = btn_label(g_state, i);
        g_lay.bw[i] = text_w(lbl, 2) + 44;
        if (g_lay.bw[i] < 132)
            g_lay.bw[i] = 132;
        g_lay.bx[i] = right - g_lay.bw[i];
        right = g_lay.bx[i] - 12;
        g_lay.by[i] = g_lay.foot_y + (g_lay.foot_h - g_lay.bh) / 2;
    }

    /* disk list and summary card on the Pick page */
    if (g_state == ST_PICK) {
        int sw;
        g_lay.disk_x = g_lay.body_x;
        g_lay.disk_w = g_lay.body_w * 55 / 100;
        if (g_lay.body_w - g_lay.disk_w - 20 < 220)
            g_lay.disk_w = g_lay.body_w - 240;
        if (g_lay.disk_w < 220)
            g_lay.disk_w = g_lay.body_w;
        g_lay.disk_y = g_lay.body_y + 36;
        g_lay.disk_h = 62;
        g_lay.disk_step = 72;
        avail = g_lay.body_y + g_lay.body_h - g_lay.disk_y;
        if (avail >= g_lay.disk_h)
            g_lay.disk_vis = (avail - g_lay.disk_h) / g_lay.disk_step + 1;
        else
            g_lay.disk_vis = 1;
        if (g_lay.disk_vis < 1)
            g_lay.disk_vis = 1;
        sw = g_lay.body_w - g_lay.disk_w - 20;
        if (sw >= 200) {
            g_lay.sum_x = g_lay.disk_x + g_lay.disk_w + 20;
            g_lay.sum_y = g_lay.body_y;
            g_lay.sum_w = sw;
            g_lay.sum_h = g_lay.body_h;
        }
    }
}

static void ensure_disk_visible(void)
{
    if (g_lay.disk_vis < 1)
        return;
    if (g_sel < g_disk_top)
        g_disk_top = g_sel;
    if (g_sel >= g_disk_top + g_lay.disk_vis)
        g_disk_top = g_sel - g_lay.disk_vis + 1;
    if (g_disk_top > g_ndisks - g_lay.disk_vis)
        g_disk_top = g_ndisks - g_lay.disk_vis;
    if (g_disk_top < 0)
        g_disk_top = 0;
}

static void draw_disk_icon(int x, int y, int s, int active)
{
    int iw = s * 62 / 100, ih = s * 42 / 100;
    int ix = x + (s - iw) / 2, iy = y + (s - ih) / 2;

    rrect(x, y, s, s, s / 4, active ? C_BLUE_SOFT : 0xeef2f7);
    rrect(ix, iy, iw, ih, 3, active ? C_BLUE : 0x7b8ea6);
    fill(ix + iw * 18 / 100, iy + ih * 58 / 100, iw * 46 / 100, 2,
         active ? 0xdbeafe : 0xe8edf4);
    fill(ix + iw * 76 / 100, iy + ih * 58 / 100, 3, 3, 0xffffff);
}

static void draw_header(void)
{
    int x = g_lay.card_x, y = g_lay.card_y;
    int pad = g_lay.body_x - x;
    char v[64], sub[128];
    int ss;

    /* the blue OmniOS tile */
    rrect(x + pad, y + 24, 46, 46, 12, C_BLUE);
    text_center(x + pad + 23, y + 24 + 7, "O", 4, 0xffffff);

    text(x + pad + 62, y + 22, "Install OmniOS", 3, C_INK);
    read_version(v, sizeof(v));
    if (v[0])
        snprintf(sub, sizeof(sub), "OmniOS %s  -  Live image", v);
    else
        snprintf(sub, sizeof(sub), "Live image and setup");
    ss = text_w(sub, 2) <= g_lay.card_w - (pad + 62) - pad ? 2 : 1;
    text(x + pad + 62, ss == 2 ? y + 52 : y + 56, sub, ss, C_DIM);
}

static void draw_stepper(void)
{
    static const char *const names[3] = { "Disk", "Confirm", "Install" };
    int ls = 2, gap = 40, cw = 26, total = 0, cur, i;
    int cy = g_lay.stepper_y + 14;
    int xs[3], ws[3], x;

    if (g_state == ST_PICK)
        cur = 0;
    else if (g_state == ST_CONFIRM)
        cur = 1;
    else if (g_state == ST_DONE)
        cur = 3;
    else
        cur = 2;

    for (i = 0; i < 3; i++)
        total += cw + 10 + text_w(names[i], 2) + (i < 2 ? gap : 0);
    if (total > g_lay.body_w) {
        ls = 1;
        gap = 24;
        total = 0;
        for (i = 0; i < 3; i++)
            total += cw + 8 + text_w(names[i], ls) + (i < 2 ? gap : 0);
    }
    x = g_lay.body_x + (g_lay.body_w - total) / 2;
    for (i = 0; i < 3; i++) {
        xs[i] = x;
        ws[i] = cw + (ls == 2 ? 10 : 8) + text_w(names[i], ls);
        x += ws[i] + gap;
    }

    /* connectors between the steps */
    for (i = 0; i < 2; i++)
        line_t(xs[i] + ws[i] + 6, cy, xs[i + 1] - 6, cy, 2,
               i < cur ? C_BLUE : 0xd5dbe5);

    for (i = 0; i < 3; i++) {
        int cx = xs[i] + cw / 2;
        char num[4];
        uint32_t col;

        if (i == 2 && g_state == ST_FAIL) {
            disc(cx, cy, 13, C_RED);
            text_center(cx, cy - 8, "!", 2, 0xffffff);
        } else if (i < cur) {
            disc(cx, cy, 13, C_BLUE);
            draw_check(cx, cy, 5, 2, 0xffffff);
        } else if (i == cur) {
            disc(cx, cy, 13, C_BLUE);
            snprintf(num, sizeof(num), "%d", i + 1);
            text_center(cx, cy - 8, num, 2, 0xffffff);
        } else {
            disc(cx, cy, 13, C_DISC_OFF);
            snprintf(num, sizeof(num), "%d", i + 1);
            text_center(cx, cy - 8, num, 2, C_MUTE);
        }
        if (i == 2 && g_state == ST_FAIL)
            col = C_RED;
        else
            col = i <= cur ? C_INK : C_MUTE;
        text(xs[i] + cw + (ls == 2 ? 10 : 8), cy - 4 * ls, names[i], ls, col);
    }
}

static void draw_summary(void)
{
    static const char *const bullets[] = {
        "Erase everything on the selected disk",
        "Create a 128 MB EFI boot partition",
        "Format a data partition for your files",
        "Copy the OmniOS system to the disk",
    };
    int sx = g_lay.sum_x, sy = g_lay.sum_y, sw = g_lay.sum_w, sh = g_lay.sum_h;
    int x = sx + 18, w = sw - 36, y = sy + 16, i;
    const struct disk_info *d = &g_disks[g_sel];
    char sz[32], line[200], tmp[128];
    int note_lines, note_y, lim;

    rbox(sx, sy, sw, sh, 12, 1, 0xf8fafd, C_CARD_BD);
    text(x, y, "Selected disk", 1, C_MUTE);
    y += 14;
    fit_copy(tmp, sizeof(tmp), d->dev, w / 16 > 1 ? w / 16 : 1);
    text(x, y, tmp, 2, C_INK);
    y += 24;
    fmt_gb(sz, sizeof(sz), d->bytes);
    snprintf(line, sizeof(line), "%s  -  %s", d->model[0] ? d->model : "Disk", sz);
    fit_copy(tmp, sizeof(tmp), line, w / 8 > 1 ? w / 8 : 1);
    text(x, y, tmp, 1, C_DIM);
    y += 12;
    fill(x, y, w, 1, C_RULE);
    y += 14;
    y += wrap_text(x, y, w, "Installing OmniOS will:", 2, 24, C_INK, 3) * 24 + 4;

    note_lines = wrap_count("You can keep using the live image with Try OmniOS.",
                            w, 1);
    if (note_lines > 2)
        note_lines = 2;
    note_y = sy + sh - 14 - note_lines * 13;
    lim = note_y - 8;

    for (i = 0; i < (int)(sizeof(bullets) / sizeof(bullets[0])); i++) {
        int avail = (lim - y) / 13, lines;
        if (avail < 1)
            break;
        if (avail > 3)
            avail = 3;
        disc(x + 4, y + 4, 3, C_BLUE);
        lines = wrap_text(x + 16, y, w - 16, bullets[i], 1, 13, C_TEXT, avail);
        y += lines * 13 + 7;
    }
    if (note_y > y + 4)
        wrap_text(x, note_y, w, "You can keep using the live image with Try OmniOS.",
                  1, 13, C_DIM, note_lines);
}

static void draw_pick(void)
{
    int x = g_lay.body_x, y = g_lay.body_y, w = g_lay.body_w;
    int i;

    text_fit(x, y + 6, w, "Where do you want to install OmniOS?", 2, C_INK);

    if (g_ndisks == 0)
        text(x, g_lay.disk_y + 8, "No disk was found to install OmniOS on.", 2, C_DIM);

    for (i = g_disk_top; i < g_ndisks && i < g_disk_top + g_lay.disk_vis; i++) {
        const struct disk_info *d = &g_disks[i];
        int sel = i == g_sel, hot = i == g_lay.disk_hot;
        int rx = g_lay.disk_x, ry = g_lay.disk_y + (i - g_disk_top) * g_lay.disk_step;
        int rw = g_lay.disk_w, rh = g_lay.disk_h;
        int text_x = rx + 90, text_px = rw - 90 - 14;
        uint32_t rowbg = sel ? 0xeaf3fd : hot ? C_FIELD : C_CARD;
        char sz[32], meta[160], tmp[128];

        if (sel)
            rbox(rx, ry, rw, rh, 10, 2, rowbg, C_BLUE);
        else if (hot)
            rbox(rx, ry, rw, rh, 10, 1, rowbg, 0xcbd5e1);
        else
            rbox(rx, ry, rw, rh, 10, 1, rowbg, C_CARD_BD);

        /* radio button */
        if (sel) {
            disc(rx + 22, ry + rh / 2, 10, C_BLUE);
            disc(rx + 22, ry + rh / 2, 6, 0xffffff);
            disc(rx + 22, ry + rh / 2, 4, C_BLUE);
        } else {
            disc(rx + 22, ry + rh / 2, 10, 0xb6c1cf);
            disc(rx + 22, ry + rh / 2, 8, rowbg);
        }
        draw_disk_icon(rx + 42, ry + (rh - 38) / 2, 38, sel);

        fit_copy(tmp, sizeof(tmp), d->dev, text_px / 16 > 1 ? text_px / 16 : 1);
        text(text_x, ry + 11, tmp, 2, C_INK);
        fmt_gb(sz, sizeof(sz), d->bytes);
        snprintf(meta, sizeof(meta), "%s  -  %s", d->model[0] ? d->model : "Disk", sz);
        fit_copy(tmp, sizeof(tmp), meta, text_px / 8 > 1 ? text_px / 8 : 1);
        text(text_x, ry + 37, tmp, 1, C_DIM);
    }

    /* scroll bar for a long disk list */
    if (g_ndisks > g_lay.disk_vis) {
        int tx = g_lay.disk_x + g_lay.disk_w + 6;
        int track_h = (g_lay.disk_vis - 1) * g_lay.disk_step + g_lay.disk_h;
        int th = track_h * g_lay.disk_vis / g_ndisks;
        int ty;
        if (th < 28)
            th = 28;
        ty = g_lay.disk_y + (track_h - th) * g_disk_top /
             (g_ndisks - g_lay.disk_vis);
        rrect(tx, g_lay.disk_y, 5, track_h, 2, 0xe3e8f0);
        rrect(tx, ty, 5, th, 2, 0xb8c3d2);
    }

    if (g_lay.sum_w >= 200)
        draw_summary();
}

static void draw_confirm(void)
{
    static const char *const info[] = {
        "OmniOS will be installed to this disk and your computer will start from it.",
        "A 128 MB EFI System Partition and a data partition for your files will be created.",
        "Other operating systems and all files on this disk will be removed.",
    };
    int x = g_lay.body_x, y = g_lay.body_y, w = g_lay.body_w;
    int bottom = g_lay.body_y + g_lay.body_h, i, rw;
    const struct disk_info *d = &g_disks[g_sel];
    char sz[32], meta[200], tmp[256];
    int lines, wh;

    /* warning badge + heading */
    disc(x + 22, y + 18, 21, C_RED);
    text_center(x + 22, y + 18 - 12, "!", 3, 0xffffff);
    text_fit(x + 56, y + 9, w - 56, "Erase this disk and install OmniOS?", 2, C_INK);
    y += 52;

    /* the disk that will be erased */
    rw = w - 72 - 14 - (w >= 440 ? 150 : 0);
    if (rw < 48)
        rw = 48;
    rbox(x, y, w, 78, 12, 1, 0xf8fafd, C_CARD_BD);
    draw_disk_icon(x + 18, y + 19, 40, 1);
    fit_copy(tmp, sizeof(tmp), d->dev, rw / 16 > 1 ? rw / 16 : 1);
    text(x + 72, y + 16, tmp, 2, C_INK);
    fmt_gb(sz, sizeof(sz), d->bytes);
    snprintf(meta, sizeof(meta), "%s  -  %s", d->model[0] ? d->model : "Disk", sz);
    fit_copy(tmp, sizeof(tmp), meta, rw / 8 > 1 ? rw / 8 : 1);
    text(x + 72, y + 43, tmp, 1, C_DIM);
    if (w >= 440) {
        int pw = text_w("Will be erased", 1) + 20;
        rrect(x + w - 18 - pw, y + 27, pw, 24, 12, 0xfde7e5);
        text_center(x + w - 18 - pw / 2, y + 27 + 8, "Will be erased", 1, C_RED);
    }
    y += 78 + 18;

    /* warning card */
    snprintf(tmp, sizeof(tmp),
             "Everything on this disk will be permanently deleted, including files from other operating systems. This can't be undone.");
    wh = wrap_count(tmp, w - 44, 2) * 24 + 28;
    rbox(x, y, w, wh, 12, 1, C_RED_SOFT, C_RED_LINE);
    rrect(x + 12, y + 14, 4, wh - 28, 2, C_RED);
    wrap_text(x + 28, y + 14, w - 44, tmp, 2, 24, 0x7a1f17, 8);
    y += wh + 18;

    /* what happens next */
    for (i = 0; i < (int)(sizeof(info) / sizeof(info[0])); i++) {
        int avail = (bottom - y) / 13;
        if (avail < 1)
            break;
        if (avail > 3)
            avail = 3;
        disc(x + 5, y + 4, 4, C_BLUE);
        lines = wrap_text(x + 18, y, w - 18, info[i], 1, 13, C_DIM, avail);
        y += lines * 13 + 7;
    }
}

static void draw_busy(void)
{
    static const char *const stg[4] = {
        "Partition the disk",
        "Format the partitions",
        "Copy OmniOS and prepare files",
        "Finish up",
    };
    int x = g_lay.body_x, y = g_lay.body_y, w = g_lay.body_w;
    int pct = g_progress, stage, i, cy;
    char pc[16], msg[300];

    if (pct < 0)
        pct = 0;
    if (pct > 100)
        pct = 100;
    if (pct >= 100)
        stage = 4;
    else if (pct >= 95)
        stage = 3;
    else if (pct >= 45)
        stage = 2;
    else if (pct >= 15)
        stage = 1;
    else
        stage = 0;

    text_fit(x, y + 2, w, "Installing OmniOS", 3, C_INK);
    y += 48;

    snprintf(pc, sizeof(pc), "%d%%", pct);
    text_right(x + w, y, pc, 2, C_BLUE);
    snprintf(msg, sizeof(msg), "%s", g_msg[0] ? g_msg : "Preparing...");
    text_fit(x, y + 4, w - text_w(pc, 2) - 16, msg, 2, C_DIM);
    y += 28;
    rrect(x, y, w, 12, 6, 0xe4e9f0);
    if (pct > 0) {
        int pw = w * pct / 100;
        if (pw < 12)
            pw = 12;
        rrect(x, y, pw, 12, 6, C_BLUE);
    }
    y += 12 + 28;

    for (i = 0; i < 4; i++) {
        int sy = y + i * 42;
        int done = i < stage, active = i == stage && stage < 4;
        uint32_t col = done || active ? C_INK : C_MUTE;
        if (sy + 38 > g_lay.body_y + g_lay.body_h - 24)
            break;
        if (active)
            rrect(x - 8, sy, w + 16, 36, 8, C_BLUE_SOFT);
        cy = sy + 16;
        if (done) {
            disc(x + 14, cy, 12, C_BLUE);
            draw_check(x + 14, cy, 5, 2, 0xffffff);
        } else if (active) {
            disc(x + 14, cy, 12, C_BLUE);
            text_center(x + 14, cy - 8, ">", 2, 0xffffff);
        } else {
            disc(x + 14, cy, 12, C_DISC_OFF);
            disc(x + 14, cy, 4, 0xc5cedb);
        }
        text_fit(x + 38, cy - 8, w - 44, stg[i], 2, col);
    }
    text_fit(x, g_lay.body_y + g_lay.body_h - 16, w,
             "This can take a few minutes. Don't turn off your computer.", 1,
             C_MUTE);
}

static void draw_done(void)
{
    static const char *const lines[2] = {
        "Starts OmniOS from its EFI boot partition.",
        "Keeps your files, apps and updates on the data partition.",
    };
    int x = g_lay.body_x, w = g_lay.body_w, iw = w - 40;
    const struct disk_info *d = &g_disks[g_sel];
    char sz[32], tmp[200], meta[200];
    int i, l1, l2, card_h, top, card_y, iy, avail;

    l1 = wrap_count(lines[0], iw - 22, 1);
    l2 = wrap_count(lines[1], iw - 22, 1);
    card_h = 106 + (l1 + l2) * 13;
    if (card_h > g_lay.body_h - 80)
        card_h = g_lay.body_h - 80;
    if (card_h < 80)
        card_h = 80;
    top = g_lay.body_y + (g_lay.body_h - (80 + card_h)) / 2;
    if (top < g_lay.body_y)
        top = g_lay.body_y;

    disc(x + 28, top + 26, 27, C_GREEN);
    draw_check(x + 28, top + 26, 11, 4, 0xffffff);
    text_fit(x + 72, top + 4, w - 72, "OmniOS is installed", 3, C_INK);
    text_fit(x + 72, top + 38, w - 72, "Setup finished and your disk is ready.", 2, C_DIM);

    card_y = top + 80;
    rbox(x, card_y, w, card_h, 12, 1, 0xf8fafd, C_CARD_BD);

    iy = card_y + 16;
    text(x + 20, iy, "Installed to", 1, C_MUTE);
    iy += 14;
    fmt_gb(sz, sizeof(sz), d->bytes);
    snprintf(tmp, sizeof(tmp), "%s  (%s)", d->dev, sz);
    fit_copy(meta, sizeof(meta), tmp, iw / 16 > 1 ? iw / 16 : 1);
    text(x + 20, iy, meta, 2, C_INK);
    iy += 26;
    fit_copy(meta, sizeof(meta), d->model[0] ? d->model : "Disk",
             iw / 8 > 1 ? iw / 8 : 1);
    text(x + 20, iy, meta, 1, C_DIM);
    iy += 16;
    fill(x + 20, iy, iw, 1, C_RULE);
    iy += 12;

    for (i = 0; i < 2; i++) {
        avail = (card_y + card_h - 10 - iy) / 13;
        if (avail < 1)
            break;
        disc(x + 28, iy + 5, 6, C_GREEN);
        draw_check(x + 28, iy + 5, 3, 1, 0xffffff);
        iy += wrap_text(x + 42, iy, iw - 22, lines[i], 1, 13, C_TEXT, avail) * 13 + 8;
    }
}

static void draw_fail(void)
{
    const char *msg = g_msg[0] ? g_msg : "The installation failed.";
    int x = g_lay.body_x, w = g_lay.body_w, txtw = w - 40;
    int lines = wrap_count(msg, txtw, 2), card_h, top, y, avail;

    if (lines > 6)
        lines = 6;
    card_h = lines * 24 + 28;
    top = g_lay.body_y + (g_lay.body_h - (80 + card_h + 30)) / 2;
    if (top < g_lay.body_y)
        top = g_lay.body_y;

    disc(x + 28, top + 26, 27, C_RED);
    draw_cross(x + 28, top + 26, 9, 4, 0xffffff);
    text_fit(x + 72, top + 4, w - 72, "Installation failed", 3, C_INK);
    text_fit(x + 72, top + 38, w - 72, "OmniOS couldn't be installed.", 2, C_DIM);
    y = top + 80;

    rbox(x, y, w, card_h, 12, 1, C_RED_SOFT, C_RED_LINE);
    wrap_text(x + 20, y + 14, txtw, msg, 2, 24, 0x7a1f17, lines);
    y += card_h + 14;

    avail = (g_lay.body_y + g_lay.body_h - y) / 13;
    if (avail > 0)
        wrap_text(x, y, w,
                  "Nothing was changed on the disk, or the disk may be damaged. Check that the disk is connected, then close Setup and try again.",
                  1, 13, C_DIM, avail);
}

static void draw_footer(void)
{
    static const char *const captions[] = {
        "Select a disk, then choose Install OmniOS.",
        "This action is permanent and can't be undone.",
        "Please keep your computer on.",
        "You can close Setup or restart your computer now.",
        ""
    };
    int i, y = g_lay.foot_y;
    int limit = g_lay.body_x + g_lay.body_w;

    fill(g_lay.body_x, y, g_lay.body_w, 1, C_RULE);
    for (i = 0; i < g_lay.bn; i++)
        if (g_lay.bx[i] < limit)
            limit = g_lay.bx[i];
    if (captions[g_state][0]) {
        int maxc = (limit - 16 - g_lay.body_x) / 8;
        char cap[128];
        if (maxc >= 6) {
            fit_copy(cap, sizeof(cap), captions[g_state], maxc);
            text(g_lay.body_x, vtext_y(y, g_lay.foot_h, 1), cap, 1, C_DIM);
        }
    }
    for (i = 0; i < g_lay.bn; i++) {
        int bx = g_lay.bx[i], by = g_lay.by[i], bw = g_lay.bw[i], bh = g_lay.bh;
        int primary = (g_state == ST_PICK && i == 1) ||
                      (g_state == ST_CONFIRM && i == 1) ||
                      (g_state == ST_DONE && i == 1) ||
                      (g_state == ST_FAIL && i == 0);
        int danger = g_state == ST_CONFIRM && i == 1;
        int hot = g_lay.btn_hot == i;
        uint32_t bg, fg;

        if (danger) {
            bg = hot ? C_RED_H : C_RED;
            fg = 0xffffff;
            rrect(bx, by, bw, bh, 8, bg);
        } else if (primary) {
            bg = hot ? C_BLUE_H : C_BLUE;
            fg = 0xffffff;
            rrect(bx, by, bw, bh, 8, bg);
        } else {
            bg = hot ? 0xf1f5fa : C_CARD;
            fg = C_INK;
            rbox(bx, by, bw, bh, 8, 1, bg, 0xc7d0dc);
        }
        text_center(bx + bw / 2, by + (bh - 16) / 2, btn_label(g_state, i), 2, fg);
    }
}

static void render(void)
{
    int i;

    layout();

    /* hovered button / disk row */
    g_lay.btn_hot = -1;
    for (i = 0; i < g_lay.bn; i++)
        if (hit(g_px, g_py, g_lay.bx[i], g_lay.by[i], g_lay.bw[i], g_lay.bh))
            g_lay.btn_hot = i;
    g_lay.disk_hot = -1;
    if (g_state == ST_PICK) {
        for (i = g_disk_top; i < g_ndisks && i < g_disk_top + g_lay.disk_vis; i++) {
            int ry = g_lay.disk_y + (i - g_disk_top) * g_lay.disk_step;
            if (hit(g_px, g_py, g_lay.disk_x, ry, g_lay.disk_w, g_lay.disk_h))
                g_lay.disk_hot = i;
        }
    }

    raster_gradient_v(&g_r, 0, 0, g_sw, g_sh, C_BG_TOP, C_BG_BOT);

    /* a soft shadow behind the card */
    rrect(g_lay.card_x - 8, g_lay.card_y - 2, g_lay.card_w + 16, g_lay.card_h + 14,
          24, 0xe6edf7);
    rrect(g_lay.card_x - 4, g_lay.card_y + 1, g_lay.card_w + 8, g_lay.card_h + 9,
          20, 0xdce6f2);
    rrect(g_lay.card_x - 1, g_lay.card_y + 3, g_lay.card_w + 2, g_lay.card_h + 5,
          16, 0xd3dfee);
    rbox(g_lay.card_x, g_lay.card_y, g_lay.card_w, g_lay.card_h, 14, 1, C_CARD,
         C_CARD_BD);

    draw_header();
    draw_stepper();
    fill(g_lay.body_x, g_lay.card_y + 148, g_lay.body_w, 1, C_RULE);

    switch (g_state) {
    case ST_PICK:    draw_pick();    break;
    case ST_CONFIRM: draw_confirm(); break;
    case ST_BUSY:    draw_busy();    break;
    case ST_DONE:    draw_done();    break;
    default:         draw_fail();    break;
    }
    draw_footer();
    draw_cursor(g_px, g_py);
}

static void ui_progress(int pct, const char *what)
{
    if (pct < 0)
        pct = 0;
    if (pct > 100)
        pct = 100;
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
    g_disk_top = 0;
    g_state = ST_PICK;
    layout();
    ensure_disk_visible();

    omni_devs_open(&devs);
    n = omni_devs_nfds(&devs);
    render();

    while (!quit) {
        int clicked = -1, j;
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
                if ((e.key == 4 || e.key == 5) && e.pressed) {
                    /* the wheel scrolls a long disk list */
                    if (g_state == ST_PICK && g_ndisks > g_lay.disk_vis) {
                        g_disk_top += e.key == 4 ? -1 : 1;
                        if (g_disk_top > g_ndisks - g_lay.disk_vis)
                            g_disk_top = g_ndisks - g_lay.disk_vis;
                        if (g_disk_top < 0)
                            g_disk_top = 0;
                        render();
                    }
                } else if (e.key == 1 && e.pressed) {
                    layout();
                    if (g_state == ST_PICK) {
                        /* click a disk row */
                        for (j = g_disk_top; j < g_ndisks &&
                             j < g_disk_top + g_lay.disk_vis; j++) {
                            int ry = g_lay.disk_y + (j - g_disk_top) * g_lay.disk_step;
                            if (hit(g_px, g_py, g_lay.disk_x, ry, g_lay.disk_w,
                                    g_lay.disk_h))
                                g_sel = j;
                        }
                    }
                    for (j = 0; j < g_lay.bn; j++)
                        if (hit(g_px, g_py, g_lay.bx[j], g_lay.by[j], g_lay.bw[j],
                                g_lay.bh))
                            clicked = j;
                    if (clicked >= 0) {
                        int was = g_state;
                        quit = ui_action(clicked, 0);
                        if (g_state != was) {
                            g_disk_top = 0;
                            layout();
                            ensure_disk_visible();
                        }
                    }
                    render();
                }
            } else if (e.type == 1 && e.pressed) {
                if (e.key == OMNI_KEY_UP && g_sel > 0) {
                    g_sel--;
                    layout();
                    ensure_disk_visible();
                    render();
                } else if (e.key == OMNI_KEY_DOWN && g_sel + 1 < g_ndisks) {
                    g_sel++;
                    layout();
                    ensure_disk_visible();
                    render();
                } else if (e.key == OMNI_KEY_HOME && g_sel != 0) {
                    g_sel = 0;
                    layout();
                    ensure_disk_visible();
                    render();
                } else if (e.key == OMNI_KEY_END && g_sel != g_ndisks - 1) {
                    g_sel = g_ndisks - 1;
                    layout();
                    ensure_disk_visible();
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
                        g_disk_top = 0;
                        layout();
                        ensure_disk_visible();
                        render();
                    } else if (g_state == ST_PICK) {
                        quit = 1;
                    } else if (g_state == ST_DONE || g_state == ST_FAIL) {
                        quit = 1;
                    }
                } else if (e.key == OMNI_KEY_TAB && g_state == ST_PICK) {
                    g_sel = (g_sel + 1) % g_ndisks;
                    layout();
                    ensure_disk_visible();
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
