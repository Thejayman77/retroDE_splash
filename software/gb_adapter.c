// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// gb_adapter.c — Game Boy core adapter for RetroDE Core Manager
// ============================================================================
// Handles GB/GBC ROM header parsing, config register setup, and metadata.
// All GB-specific logic lives here; coremgr.c is generic.
//
// Bridge config registers (ABI v1.0, GB core):
//   0x020: GB_CONFIG — bit 0 = is_gbc, bits [10:8] = mapper_sel (0=auto)
//   0x024: GB_CART_RAM_OFF — (read-only, cart RAM size from FPGA)
//   0x028: GB_STATUS — (read-only, has_save + speed_mode)
//
// ROM window: 0x100000, max 1MB.
//
// Build: linked into coremgr (not standalone)
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "core_adapter.h"

// ---------------------------------------------------------------
// Bridge layout (GB-specific)
// ---------------------------------------------------------------
#define GB_ROM_OFF          0x100000        // ROM staging window
#define GB_ROM_MAX          (1024U * 1024U) // 1MB bridge window

// ---------------------------------------------------------------
// GB ROM header offsets
// ---------------------------------------------------------------
#define GB_HEADER_TITLE     0x0134
#define GB_HEADER_CGB_FLAG  0x0143
#define GB_HEADER_SGB_FLAG  0x0146
#define GB_HEADER_CART_TYPE 0x0147
#define GB_HEADER_ROM_SIZE  0x0148
#define GB_HEADER_RAM_SIZE  0x0149

// GB private data stored in rom_info.private_data
typedef struct {
    char     title[16];
    uint8_t  cgb_flag;
    uint8_t  sgb_flag;
    uint8_t  cart_type;
    uint8_t  rom_code;
    uint8_t  ram_code;
    int      gbc_mode;
    int      battery;
    uint32_t rom_bytes;
    uint32_t expected_rom;
    uint32_t save_ram;
    uint32_t config_val;
} gb_private_t;

// ---------------------------------------------------------------
// Cart type name lookup
// ---------------------------------------------------------------
static const char *cart_type_name(uint8_t type)
{
    switch (type) {
        case 0x00: return "ROM ONLY";
        case 0x01: return "MBC1";
        case 0x02: return "MBC1+RAM";
        case 0x03: return "MBC1+RAM+BATTERY";
        case 0x05: return "MBC2";
        case 0x06: return "MBC2+BATTERY";
        case 0x08: return "ROM+RAM";
        case 0x09: return "ROM+RAM+BATTERY";
        case 0x0F: return "MBC3+TIMER+BATTERY";
        case 0x10: return "MBC3+TIMER+RAM+BATTERY";
        case 0x11: return "MBC3";
        case 0x12: return "MBC3+RAM";
        case 0x13: return "MBC3+RAM+BATTERY";
        case 0x19: return "MBC5";
        case 0x1A: return "MBC5+RAM";
        case 0x1B: return "MBC5+RAM+BATTERY";
        case 0x1C: return "MBC5+RUMBLE";
        case 0x1D: return "MBC5+RUMBLE+RAM";
        case 0x1E: return "MBC5+RUMBLE+RAM+BATTERY";
        case 0x20: return "MBC6";
        case 0x22: return "MBC7+SENSOR+RUMBLE+RAM+BATTERY";
        case 0xFD: return "TAMA5";
        case 0xFE: return "HuC3";
        case 0xFF: return "HuC1+RAM+BATTERY";
        default:   return "Unknown";
    }
}

static int gb_has_battery(uint8_t cart_type)
{
    switch (cart_type) {
        case 0x03: case 0x06: case 0x09: case 0x0F:
        case 0x10: case 0x13: case 0x1B: case 0x1E:
        case 0x22: case 0xFD: case 0xFF:
            return 1;
        default:
            return 0;
    }
}

static uint32_t rom_size_bytes(uint8_t rom_code)
{
    if (rom_code <= 8)
        return 32768u << rom_code;  // 32KB..8MB
    return 0;
}

static uint32_t ram_size_bytes(uint8_t ram_code)
{
    switch (ram_code) {
        case 0: return 0;
        case 1: return 2048;     // 2KB (unofficial)
        case 2: return 8192;     // 8KB
        case 3: return 32768;    // 32KB
        case 4: return 131072;   // 128KB
        case 5: return 65536;    // 64KB
        default: return 0;
    }
}

static int is_gbc_rom(uint8_t cgb_flag)
{
    return (cgb_flag == 0x80 || cgb_flag == 0xC0);
}

// ---------------------------------------------------------------
// Adapter: parse_rom
// ---------------------------------------------------------------
static int gb_parse_rom(const char *path, rom_info_t *info)
{
    memset(info, 0, sizeof(*info));

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        perror("fopen ROM");
        return -1;
    }

    fseek(fp, 0, SEEK_END);
    long file_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);

    if (file_size < 0x150) {
        fprintf(stderr, "Error: ROM too small (%ld bytes, need at least 336)\n", file_size);
        fclose(fp);
        return -1;
    }

    if ((uint32_t)file_size > GB_ROM_MAX) {
        fprintf(stderr, "Error: ROM too large (%ld bytes, max %u = 1MB bridge window)\n"
                "  ROMs >1MB need bank register support (future enhancement).\n",
                file_size, GB_ROM_MAX);
        fclose(fp);
        return -1;
    }

    uint8_t *rom_data = (uint8_t *)malloc((size_t)file_size);
    if (!rom_data) {
        fprintf(stderr, "Error: failed to allocate %ld bytes for ROM\n", file_size);
        fclose(fp);
        return -1;
    }

    if (fread(rom_data, 1, (size_t)file_size, fp) != (size_t)file_size) {
        fprintf(stderr, "Error: ROM read truncated\n");
        free(rom_data);
        fclose(fp);
        return -1;
    }
    fclose(fp);

    // Parse GB header
    uint8_t cgb_flag  = rom_data[GB_HEADER_CGB_FLAG];
    uint8_t sgb_flag  = rom_data[GB_HEADER_SGB_FLAG];
    uint8_t cart_type = rom_data[GB_HEADER_CART_TYPE];
    uint8_t rom_code  = rom_data[GB_HEADER_ROM_SIZE];
    uint8_t ram_code  = rom_data[GB_HEADER_RAM_SIZE];

    int gbc_mode        = is_gbc_rom(cgb_flag);
    int battery         = gb_has_battery(cart_type);
    uint32_t expected_rom = rom_size_bytes(rom_code);
    uint32_t save_ram     = ram_size_bytes(ram_code);

    // Extract title (up to 15 chars, 0x134-0x142)
    char title[16];
    memset(title, 0, sizeof(title));
    int title_len = (cgb_flag == 0x80 || cgb_flag == 0xC0) ? 15 : 16;
    memcpy(title, rom_data + GB_HEADER_TITLE, title_len);
    for (int i = 0; i < title_len; i++)
        if (title[i] < 0x20 || title[i] > 0x7E)
            title[i] = '\0';

    // GB_CONFIG register:
    //   bit 0: is_gbc
    //   bits [10:8]: mapper_sel (0 = auto-detect from ROM header in cart.v)
    uint32_t config_val = 0;
    if (gbc_mode)
        config_val |= 1;  // is_gbc = 1

    // Config registers:
    //   config[0] = GB_CONFIG (0x020)
    info->config[0] = config_val;
    info->num_config = 1;

    // Single ROM region
    info->regions[0].bridge_offset = GB_ROM_OFF;
    info->regions[0].data = rom_data;
    info->regions[0].size = (uint32_t)file_size;
    info->regions[0].label = "Cart ROM";
    info->num_regions = 1;

    // Save info
    if (battery && save_ram > 0) {
        info->save_size = save_ram;
        info->has_battery = 1;
    } else {
        info->save_size = 0;
        info->has_battery = 0;
    }

    // Display name — prefer ROM title, fall back to filename
    if (title[0]) {
        snprintf(info->display_name, sizeof(info->display_name), "%s", title);
    } else {
        const char *bn = strrchr(path, '/');
        bn = bn ? bn + 1 : path;
        snprintf(info->display_name, sizeof(info->display_name), "%s", bn);
    }

    // Savestate metadata
    info->ss_meta_u32[0] = (uint32_t)cart_type;
    info->ss_meta_u32[1] = (uint32_t)file_size;
    info->ss_meta_u32[2] = expected_rom;
    info->ss_meta_u32[3] = save_ram;

    // Store private data for print_info
    gb_private_t *priv = (gb_private_t *)info->private_data;
    memcpy(priv->title, title, sizeof(title));
    priv->cgb_flag    = cgb_flag;
    priv->sgb_flag    = sgb_flag;
    priv->cart_type   = cart_type;
    priv->rom_code    = rom_code;
    priv->ram_code    = ram_code;
    priv->gbc_mode    = gbc_mode;
    priv->battery     = battery;
    priv->rom_bytes   = (uint32_t)file_size;
    priv->expected_rom = expected_rom;
    priv->save_ram    = save_ram;
    priv->config_val  = config_val;

    return 0;
}

// ---------------------------------------------------------------
// Adapter: print_info
// ---------------------------------------------------------------
static void gb_print_info(const rom_info_t *info)
{
    const gb_private_t *priv = (const gb_private_t *)info->private_data;

    printf("Title:     %s\n", priv->title[0] ? priv->title : "(none)");
    printf("CGB flag:  0x%02X (%s)\n", priv->cgb_flag,
           priv->cgb_flag == 0xC0 ? "GBC only" :
           priv->cgb_flag == 0x80 ? "GBC compatible" : "DMG only");
    printf("SGB flag:  0x%02X\n", priv->sgb_flag);
    printf("Cart type: 0x%02X (%s)\n", priv->cart_type, cart_type_name(priv->cart_type));
    printf("ROM size:  %u KB (code=%d, file=%u KB)\n",
           priv->expected_rom / 1024, priv->rom_code, priv->rom_bytes / 1024);
    printf("RAM size:  %u KB (code=%d)\n", priv->save_ram / 1024, priv->ram_code);
    printf("Battery:   %s\n", priv->battery ? "YES" : "no");
    printf("Mode:      %s\n", priv->gbc_mode ? "GBC" : "DMG");
    printf("GB_CONFIG: 0x%08X (is_gbc=%d, mapper_sel=0/auto)\n",
           priv->config_val, priv->gbc_mode);
}

// ---------------------------------------------------------------
// Adapter: get_save_size_from_header (quick check, no full parse)
// ---------------------------------------------------------------
static int gb_get_save_size_from_header(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    // Need at least 0x14A bytes to read RAM size
    uint8_t hdr[0x150];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fclose(fp);
        return -1;
    }
    fclose(fp);

    uint8_t cart_type = hdr[GB_HEADER_CART_TYPE];
    uint8_t ram_code  = hdr[GB_HEADER_RAM_SIZE];

    if (!gb_has_battery(cart_type))
        return 0;

    return (int)ram_size_bytes(ram_code);
}

// ---------------------------------------------------------------
// Adapter: free_info
// ---------------------------------------------------------------
static void gb_free_info(rom_info_t *info)
{
    for (int i = 0; i < info->num_regions; i++) {
        free(info->regions[i].data);
        info->regions[i].data = NULL;
    }
    info->num_regions = 0;
}

// ---------------------------------------------------------------
// GB adapter instance
// ---------------------------------------------------------------
static const char *gb_exts[] = { ".gb", ".gbc", NULL };

core_adapter_t gb_adapter = {
    .name           = "GameBoy",
    .file_exts      = gb_exts,
    .save_ext       = ".srm",
    .core_build_id  = 1,
    .parse_rom      = gb_parse_rom,
    .print_info     = gb_print_info,
    .get_save_size_from_header = gb_get_save_size_from_header,
    .free_info      = gb_free_info,
    .get_menu_items     = NULL,
    .get_video_settings = NULL,
};
