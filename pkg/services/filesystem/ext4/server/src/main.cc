/*
 * ext4fs server for TuringOS – Phase 3b
 * Copyright (c) 2026 Jason Lee <jasonlee@turingos.org>
 * License: MIT
 *
 * VirtIO on QEMU, dedicated MMC data partition on BBB. Only a newly
 * allocated RAM buffer may be formatted here.
 */

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <initializer_list>

#include <l4/re/env>
#include <l4/re/error_helper>
#include <l4/l4virtio/l4virtio>
#include <l4/re/util/br_manager>
#include <l4/re/util/object_registry>

extern "C" {
#include <ext4_errno.h>
#include <ext4.h>
#include <ext4_mkfs.h>
}

#ifdef BBB_STORAGE
#include "bbb_blockdev.h"
#else
#include "virtio_blockdev.h"
#endif
#include "ext4_ns.h"

static const char *const MOUNT_POINT = "/";

// ----- Helpers -----

static int format_ram(struct ext4_blockdev *bd)
{
    if (l4_boot_verbose())
      printf("[ext4] preparing volatile RAM filesystem\n");

    struct ext4_fs        fs{};
    struct ext4_mkfs_info info;
    memset(&info, 0, sizeof(info));
    info.block_size = 4096;   // 4 KB blocks (standard ext4 block size)
    info.journal    = false;  // skip journal for simplicity

    int r = ext4_mkfs(&fs, bd, &info, F_SET_EXT4);
    if (r != EOK)
        printf("[ext4] mkfs failed: %d\n", r);
    else if (l4_boot_verbose())
        printf("[ext4] Format complete\n");
    return r;
}

static bool ensure_dir(const char *path)
{
    if (ext4_inode_exist(path, EXT4_DE_DIR) == EOK) return true;
    int rc = ext4_dir_mk(path);
    if (rc != EOK) printf("[ext4] cannot create %s (%d)\n", path, rc);
    return rc == EOK;
}

// Seed missing files only. Never truncate an existing local configuration.
static bool seed_file(const char *path, const char *text)
{
    if (ext4_inode_exist(path, EXT4_DE_UNKNOWN) == EOK) return true;
    ext4_file file;
    if (ext4_fopen(&file, path, "ab") != EOK) return false;
    size_t n = 0;
    bool ok = !*text || (ext4_fwrite(&file, text, strlen(text), &n) == EOK && n == strlen(text));
    return ext4_fclose(&file) == EOK && ok;
}

static void prepare_disk()
{
    for (auto dir : {"/etc", "/etc/network", "/root", "/mnt", "/opt", "/apps",
                     "/var", "/var/cache", "/var/log", "/data"})
        ensure_dir(dir);
    bool ok = seed_file("/etc/hostname", "turingos\n");
    ok &= seed_file("/etc/passwd", "root:x:0:0:root:/root:/bin/native_shell\n");
    ok &= seed_file("/syslog.txt", "");
    if (ext4_cache_flush("/") != EOK || !ok)
        puts("[ext4] WARNING: incomplete system directory setup");
}

// ----- Server -----

static L4Re::Util::Registry_server<L4Re::Util::Br_manager_hooks> server;

// ----- main -----

ext4_blockdev *ram_blockdev();

static int mount_volume(ext4_blockdev *device, const char *name)
{
    int rc = ext4_device_register(device, name);
    if (rc != EOK) return rc;
    rc = ext4_mount(name, MOUNT_POINT, false);
    if (rc != EOK) ext4_device_unregister(name);
    return rc;
}

static int mount_ram(const char *name)
{
    auto ram = ram_blockdev();
    if (!ram || format_ram(ram) != EOK) return EIO;
    return mount_volume(ram, name);
}

int main(int argc, char const *const *argv)
{
    if (l4_boot_verbose())
      printf("[ext4] ext4fs server starting\n");

    bool temporary = argc == 2 && !strcmp(argv[1], "--tmp");
    const char *device = "ram-tmp";
    int r;
    if (temporary) {
        r = mount_ram(device);
    } else {
#ifdef BBB_STORAGE
        bool sd = argc == 2 && !strcmp(argv[1], "--bbb-sd");
        if (!sd && (argc != 2 || strcmp(argv[1], "--bbb-emmc"))) return 1;
        device = sd ? "MMC0 microSD" : "MMC1 eMMC";
        auto card = bbb_blockdev(sd);
        r = card ? mount_volume(card, device) : ENODEV;
        if (r != EOK) {
            printf("WARNING: %s unavailable (%d), using volatile RAM only, changes lost on reboot\n",
                   device, r);
            device = "ram-fallback";
            r = mount_ram(device);
        }
#else
        device = "virtio-blk0";
        auto cap = L4Re::Env::env()->get_cap<L4virtio::Device>("blk");
        if (!cap.is_valid()) return 1;
        try {
            virtio_blockdev_init(cap);
        } catch (L4::Runtime_error const &e) {
            printf("[ext4] block device init failed: %s\n", e.str());
            return 1;
        }
        r = mount_volume(virtio_blockdev_get(), device);
#endif
    }
    if (r != EOK) {
        printf("[ext4] cannot mount %s (%d)\n", device, r);
        return 1;
    }

    if (temporary) {
        if (!ensure_dir("/tmp") || !ensure_dir("/run")) return 1;
    } else
        prepare_disk();

    static Ext4_namespace ext4_ns(server.registry(), temporary ? "/tmp" : "/");
    // Register the Namespace server on the "svr" capability so that
    // Ned can hand it out to client tasks as their "ext4" cap.
    auto svr_cap = server.registry()->register_obj(&ext4_ns, "svr");
    if (!svr_cap.is_valid())
    {
        printf("[ext4] WARNING: 'svr' cap not found – no namespace clients\n");
        // Fall through: still useful as a standalone mount.
    }
    else if (l4_boot_verbose())
    {
        printf("[ext4] Namespace server ready on 'svr' cap\n");
    }

    if (!temporary && L4Re::Env::env()->get_cap<void>("data").is_valid()) {
        static Ext4_namespace app_data(server.registry(), "/data");
        if (!server.registry()->register_obj(&app_data, "data").is_valid()) return 1;
    }
    if (temporary) {
        static Ext4_namespace runtime(server.registry(), "/run");
        if (L4Re::Env::env()->get_cap<void>("run").is_valid()
            && !server.registry()->register_obj(&runtime, "run").is_valid()) return 1;
        puts("mounted RAM-backed /tmp and /run");
    } else
        printf("mounted %s at /etc /home /mnt /opt /root /var\n", device);
    if (l4_boot_verbose())
      printf("[ext4] Entering server loop (filesystem stays mounted)\n");
    server.loop();

    // Not reached.
    return 0;
}
