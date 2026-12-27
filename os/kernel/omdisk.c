/*
 * OmniOS - os/kernel/omdisk.c
 *
 * Persistent disk support for the boot core (ominit):
 *   - find the OMNIOS_DATA ext2 partition (volume label) on any disk
 *   - mount it and bind its folders over /var/lib/omnios, /root and /home
 *   - mount the OMNIOS_ESP FAT32 EFI System Partition at /run/omnios/esp
 *     (OmniOS Update writes new kernels there)
 *   - tell whether there is a disk the installer could use
 *
 * Nothing here is needed for a diskless (live ISO / initramfs) boot: the
 * checks simply find no labelled partition and return 0.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "ominit.h"

#define DATA_LABEL "OMNIOS_DATA"
#define ESP_LABEL  "OMNIOS_ESP"
#define RUN_DIR    "/run/omnios"
#define DATA_MNT   RUN_DIR "/data"
#define ESP_MNT    RUN_DIR "/esp"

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

/* 1 if the block device carries an ext2/3/4 file system with this label */
static int ext_label_is(const char *dev, const char *label)
{
    unsigned char sb[1024];
    char vol[17];
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    ssize_t r;
    int i;

    if (fd < 0)
        return 0;
    r = pread_all(fd, sb, sizeof(sb), 1024);
    close(fd);
    if (r != (ssize_t)sizeof(sb) || sb[0x38] != 0x53 || sb[0x39] != 0xEF)
        return 0;
    memcpy(vol, sb + 0x78, 16);
    vol[16] = '\0';
    for (i = 15; i >= 0 && (vol[i] == ' ' || vol[i] == '\0'); i--)
        vol[i] = '\0';
    return strcmp(vol, label) == 0;
}

/* 1 if the block device is a FAT file system with this label */
static int fat_label_is(const char *dev, const char *label)
{
    unsigned char bs[512];
    char vol[12];
    int fd = open(dev, O_RDONLY | O_CLOEXEC);
    ssize_t r;
    int off, i;

    if (fd < 0)
        return 0;
    r = pread_all(fd, bs, sizeof(bs), 0);
    close(fd);
    if (r != (ssize_t)sizeof(bs) || bs[510] != 0x55 || bs[511] != 0xAA)
        return 0;
    if (memcmp(bs + 82, "FAT32", 5) == 0)
        off = 71;                    /* FAT32: bsVolLab at 0x47 */
    else if (memcmp(bs + 54, "FAT", 3) == 0)
        off = 43;                    /* FAT12/16: bsVolLab at 0x2B */
    else
        return 0;
    memcpy(vol, bs + off, 11);
    vol[11] = '\0';
    for (i = 10; i >= 0 && (vol[i] == ' ' || vol[i] == '\0'); i--)
        vol[i] = '\0';
    return strcmp(vol, label) == 0;
}

/* find a partition device with the given label; returns 1 when found */
static int find_partition(const char *label, int is_fat, char *out, size_t n)
{
    DIR *d = opendir("/sys/class/block");
    struct dirent *de;
    char path[256], part[64], dev[64];

    if (!d)
        return 0;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), "/sys/class/block/%s/partition", de->d_name);
        if (access(path, F_OK) != 0)
            continue;
        snprintf(part, sizeof(part), "/dev/%s", de->d_name);
        if (is_fat ? fat_label_is(part, label) : ext_label_is(part, label)) {
            snprintf(out, n, "%s", part);
            closedir(d);
            return 1;
        }
        (void)dev;
    }
    closedir(d);
    return 0;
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

static int bind_over(const char *src, const char *dst)
{
    mkdir_p(dst, 0755);
    if (mount(src, dst, NULL, MS_BIND, NULL) != 0) {
        omni_log("OmniOS init: WARN couldn't bind %s over %s (%s)\n",
                 src, dst, strerror(errno));
        return -1;
    }
    return 0;
}

/* mount the installed system's persistent storage; 1 when found */
int omni_disk_mount(void)
{
    char data_dev[64], esp_dev[64], src[256];

    mkdir_p(RUN_DIR, 0755);
    if (!find_partition(DATA_LABEL, 0, data_dev, sizeof(data_dev)))
        return 0;

    mkdir_p(DATA_MNT, 0755);
    if (mount(data_dev, DATA_MNT, "ext4", 0, NULL) != 0 &&
        mount(data_dev, DATA_MNT, "ext2", 0, NULL) != 0) {
        omni_log("OmniOS init: WARN couldn't mount %s (%s); continuing without persistence\n",
                 data_dev, strerror(errno));
        return 0;
    }

    snprintf(src, sizeof(src), "%s/var-lib-omnios", DATA_MNT);
    mkdir_p(src, 0755);
    mkdir_p("/var/lib/omnios", 0755);
    bind_over(src, "/var/lib/omnios");

    snprintf(src, sizeof(src), "%s/root", DATA_MNT);
    mkdir_p(src, 0755);
    mkdir_p("/root", 0755);
    bind_over(src, "/root");

    snprintf(src, sizeof(src), "%s/home", DATA_MNT);
    mkdir_p(src, 0755);
    mkdir_p("/home", 0755);
    bind_over(src, "/home");

    /* the password lives on the data partition too (account.c uses the
     * path from OMNI_SHADOW; the file is replaced by rename, so a file
     * bind mount would pin the old inode) */
    if (!getenv("OMNI_SHADOW"))
        setenv("OMNI_SHADOW", "/var/lib/omnios/shadow", 1);
    setenv("OMNI_INSTALLED", "1", 1);

    if (find_partition(ESP_LABEL, 1, esp_dev, sizeof(esp_dev))) {
        mkdir_p(ESP_MNT, 0755);
        if (mount(esp_dev, ESP_MNT, "vfat", 0, "rw") == 0)
            omni_log("OmniOS init: installed system on %s, boot partition %s\n",
                     data_dev, esp_dev);
        else
            omni_log("OmniOS init: WARN couldn't mount update partition %s (%s)\n",
                     esp_dev, strerror(errno));
    } else {
        omni_log("OmniOS init: installed system on %s (no boot partition found)\n",
                 data_dev);
    }
    return 1;
}

static int is_live_disk(const char *disk)
{
    char dev[128], path[320];
    unsigned char buf[2048];
    int fd;
    ssize_t r;

    snprintf(dev, sizeof(dev), "/dev/%s", disk);
    fd = open(dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    /* ISO9660 primary volume descriptor at sector 16 has "CD001" and
     * "OMNIOS_..." as the volume id; a USB-written live ISO reads so */
    r = pread_all(fd, buf, sizeof(buf), 16 * 2048);
    close(fd);
    if (r == (ssize_t)sizeof(buf) && memcmp(buf + 1, "CD001", 5) == 0 &&
        memcmp(buf + 40, "OMNIOS", 6) == 0)
        return 1;
    /* or one of the disk's partitions is the ISO */
    snprintf(path, sizeof(path), "/sys/block/%s", disk);
    {
        DIR *d = opendir(path);
        struct dirent *de;
        if (d) {
            while ((de = readdir(d)) != NULL) {
                char pp[320], devp[128];
                if (strncmp(de->d_name, disk, strlen(disk)) != 0 ||
                    de->d_name[0] == '.')
                    continue;
                snprintf(pp, sizeof(pp), "/dev/%s", de->d_name);
                snprintf(devp, sizeof(devp), "%s", pp);
                fd = open(devp, O_RDONLY | O_CLOEXEC);
                if (fd < 0)
                    continue;
                r = pread_all(fd, buf, sizeof(buf), 16 * 2048);
                close(fd);
                if (r == (ssize_t)sizeof(buf) && memcmp(buf + 1, "CD001", 5) == 0 &&
                    memcmp(buf + 40, "OMNIOS", 6) == 0) {
                    closedir(d);
                    return 1;
                }
            }
            closedir(d);
        }
    }
    return 0;
}

/* 1 if there is a writable disk the installer can offer */
int omni_disk_has_target(void)
{
    DIR *d = opendir("/sys/block");
    struct dirent *de;
    int found = 0;
    char path[320], buf[64];

    if (!d)
        return 0;
    while ((de = readdir(d)) != NULL && !found) {
        const char *n = de->d_name;
        if (n[0] == '.' || strncmp(n, "loop", 4) == 0 || strncmp(n, "ram", 3) == 0 ||
            strncmp(n, "sr", 2) == 0 || strncmp(n, "zram", 4) == 0 ||
            strncmp(n, "dm-", 3) == 0 || strncmp(n, "md", 2) == 0 ||
            strncmp(n, "nbd", 3) == 0)
            continue;
        snprintf(path, sizeof(path), "/sys/block/%s/removable", n);
        read_trim(path, buf, sizeof(buf));
        if (strcmp(buf, "1") == 0)
            continue;
        snprintf(path, sizeof(path), "/sys/block/%s/size", n);
        read_trim(path, buf, sizeof(buf));
        if (atoll(buf) < (256 * 1024))       /* API 256 MB in 512-byte sectors */
            continue;
        if (is_live_disk(n))
            continue;
        found = 1;
    }
    closedir(d);
    return found;
}
