// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// fabric_mgr.c — FPGA Fabric Load/Unload Manager
// ============================================================================
// Direct sysfs implementation of core_loader.sh logic.
// ============================================================================

#define _GNU_SOURCE  // for PATH_MAX, realpath
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>
#include <libgen.h>

#include "fabric_mgr.h"

#define OVERLAY_NAME    "fpga_load"
#define OVERLAY_PATH    "/sys/kernel/config/device-tree/overlays/" OVERLAY_NAME
#define FIRMWARE_DIR    "/lib/firmware"
#define FPGA_STATE_PATH "/sys/class/fpga_manager/fpga0/state"

// ---------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int dir_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

// Read a sysfs file into a buffer. Returns bytes read, or -1.
static int sysfs_read(const char *path, char *buf, int bufsz)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    int n = (int)fread(buf, 1, bufsz - 1, fp);
    fclose(fp);
    if (n > 0) {
        buf[n] = '\0';
        // Trim trailing newline
        while (n > 0 && (buf[n-1] == '\n' || buf[n-1] == '\r'))
            buf[--n] = '\0';
    }
    return n;
}

// Write data to a sysfs/proc file. Returns 0 on success.
static int sysfs_write(const char *path, const void *data, int len)
{
    FILE *fp = fopen(path, "w");
    if (!fp) {
        fprintf(stderr, "fabric_mgr: cannot write %s: %s\n", path, strerror(errno));
        return -1;
    }
    int n = (int)fwrite(data, 1, len, fp);
    fclose(fp);
    return (n == len) ? 0 : -1;
}

// Copy a file. Returns 0 on success.
static int copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (!in) {
        fprintf(stderr, "fabric_mgr: cannot open %s: %s\n", src, strerror(errno));
        return -1;
    }
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fprintf(stderr, "fabric_mgr: cannot create %s: %s\n", dst, strerror(errno));
        fclose(in);
        return -1;
    }
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fprintf(stderr, "fabric_mgr: write error to %s\n", dst);
            fclose(in);
            fclose(out);
            return -1;
        }
    }
    fclose(in);
    fclose(out);
    return 0;
}

// ---------------------------------------------------------------
// Public API
// ---------------------------------------------------------------

int fabric_unload(void)
{
    if (!dir_exists(OVERLAY_PATH))
        return 0;  // nothing to unload

    printf("fabric_mgr: removing overlay...\n");
    if (rmdir(OVERLAY_PATH) != 0) {
        fprintf(stderr, "fabric_mgr: cannot remove overlay: %s\n", strerror(errno));
        return -1;
    }

    // FPGA manager needs time to fully release after overlay removal
    usleep(2000000);  // 2 seconds (matches core_loader.sh)
    printf("fabric_mgr: overlay removed\n");
    return 0;
}

int fabric_load(const char *rbf_path)
{
    if (!file_exists(rbf_path)) {
        fprintf(stderr, "fabric_mgr: RBF not found: %s\n", rbf_path);
        return -1;
    }

    // Extract filename
    char path_copy[512];
    strncpy(path_copy, rbf_path, sizeof(path_copy) - 1);
    path_copy[sizeof(path_copy) - 1] = '\0';
    const char *rbf_name = basename(path_copy);

    // Unload existing overlay first
    if (fabric_unload() != 0)
        return -1;

    // Copy RBF to firmware search path
    char fw_path[768];
    snprintf(fw_path, sizeof(fw_path), "%s/%s", FIRMWARE_DIR, rbf_name);

    // Avoid unnecessary copy if already there (realpath comparison)
    char real_src[PATH_MAX], real_dst[PATH_MAX];
    int need_copy = 1;
    if (realpath(rbf_path, real_src) && realpath(fw_path, real_dst)) {
        if (strcmp(real_src, real_dst) == 0)
            need_copy = 0;
    }

    if (need_copy) {
        if (copy_file(rbf_path, fw_path) != 0)
            return -1;
        printf("fabric_mgr: copied %s to %s\n", rbf_name, FIRMWARE_DIR);
    }

    // Create and compile overlay DTS
    char dts_path[256], dtbo_path[256];
    snprintf(dts_path, sizeof(dts_path), "/tmp/fpga_%d.dts", getpid());
    snprintf(dtbo_path, sizeof(dtbo_path), "/tmp/fpga_%d.dtbo", getpid());

    {
        FILE *fp = fopen(dts_path, "w");
        if (!fp) {
            fprintf(stderr, "fabric_mgr: cannot create DTS: %s\n", strerror(errno));
            return -1;
        }
        fprintf(fp,
            "/dts-v1/;\n"
            "/plugin/;\n"
            "\n"
            "/{\n"
            "    fragment@0 {\n"
            "        target-path = \"/fpga-region\";\n"
            "        __overlay__ {\n"
            "            firmware-name = \"%s\";\n"
            "        };\n"
            "    };\n"
            "};\n", rbf_name);
        fclose(fp);
    }

    // Compile DTS → DTBO
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "dtc -O dtb -o %s %s 2>/dev/null", dtbo_path, dts_path);
    if (system(cmd) != 0) {
        fprintf(stderr, "fabric_mgr: dtc failed\n");
        unlink(dts_path);
        return -1;
    }
    unlink(dts_path);

    // Read compiled DTBO
    FILE *dtbo_fp = fopen(dtbo_path, "rb");
    if (!dtbo_fp) {
        fprintf(stderr, "fabric_mgr: cannot read DTBO\n");
        unlink(dtbo_path);
        return -1;
    }
    fseek(dtbo_fp, 0, SEEK_END);
    long dtbo_size = ftell(dtbo_fp);
    fseek(dtbo_fp, 0, SEEK_SET);
    char *dtbo_data = malloc(dtbo_size);
    if (!dtbo_data || (long)fread(dtbo_data, 1, dtbo_size, dtbo_fp) != dtbo_size) {
        fprintf(stderr, "fabric_mgr: cannot read DTBO data\n");
        fclose(dtbo_fp);
        free(dtbo_data);
        unlink(dtbo_path);
        return -1;
    }
    fclose(dtbo_fp);
    unlink(dtbo_path);

    // Create overlay directory
    printf("fabric_mgr: loading %s...\n", rbf_name);
    if (mkdir(OVERLAY_PATH, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "fabric_mgr: cannot create overlay dir: %s\n", strerror(errno));
        free(dtbo_data);
        return -1;
    }

    // Apply overlay
    char dtbo_sysfs[512];
    snprintf(dtbo_sysfs, sizeof(dtbo_sysfs), "%s/dtbo", OVERLAY_PATH);
    if (sysfs_write(dtbo_sysfs, dtbo_data, (int)dtbo_size) != 0) {
        fprintf(stderr, "fabric_mgr: overlay apply failed\n");
        free(dtbo_data);
        rmdir(OVERLAY_PATH);
        return -1;
    }
    free(dtbo_data);

    // Verify
    char status_buf[64];
    char overlay_status[256];
    snprintf(overlay_status, sizeof(overlay_status), "%s/status", OVERLAY_PATH);

    if (sysfs_read(overlay_status, status_buf, sizeof(status_buf)) > 0) {
        if (strcmp(status_buf, "applied") != 0) {
            fprintf(stderr, "fabric_mgr: overlay status: %s (expected 'applied')\n", status_buf);
            return -1;
        }
    }

    const char *fpga_state = fabric_status();
    printf("fabric_mgr: fabric loaded (fpga0: %s)\n", fpga_state);

    // Post-apply settle delay: overlay "applied" and fpga_state "operating"
    // come back immediately, but EMIF calibration takes additional time to
    // complete on the FPGA side. The old workflow (core_loader.sh + separate
    // loader invocation) had natural human/process delay here; the unified
    // daemon hits the bridge too quickly. Give the fabric 2 seconds to settle.
    printf("fabric_mgr: post-apply settle (2000ms)...\n");
    usleep(2000000);
    return 0;
}

const char *fabric_status(void)
{
    static char buf[64];
    if (sysfs_read(FPGA_STATE_PATH, buf, sizeof(buf)) > 0)
        return buf;
    return "unknown";
}
