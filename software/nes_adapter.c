// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2025-2026 retroDE contributors
// ============================================================================
// nes_adapter.c — NES core adapter for RetroDE Core Manager
// ============================================================================
// Handles iNES/NES 2.0 ROM parsing, mapper flag generation, and config
// register setup. All NES-specific logic lives here; coremgr.c is generic.
//
// Build: linked into coremgr (not standalone)
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "input_common.h"
#include "core_adapter.h"

// ---------------------------------------------------------------
// Bridge window layout (NES-specific offsets within 2MB bridge)
// ---------------------------------------------------------------
#define NES_PRG_OFF       0x100000        // PRG ROM window (512KB)
#define NES_CHR_OFF       0x180000        // CHR ROM window (512KB)
#define PRG_WINDOW_MAX    (512U * 1024U)
#define CHR_WINDOW_MAX    (512U * 1024U)
#define SAVE_MAX          65536           // 64KB max save BRAM

// ---------------------------------------------------------------
// iNES header (16 bytes)
// ---------------------------------------------------------------
typedef struct {
    uint8_t magic[4];       // "NES\x1A"
    uint8_t prg_pages;      // PRG ROM size in 16KB units
    uint8_t chr_pages;      // CHR ROM size in 8KB units
    uint8_t flags6;         // Mapper lower nibble, mirroring, battery, trainer
    uint8_t flags7;         // Mapper upper nibble, NES 2.0 identifier
    uint8_t flags8;         // PRG RAM size (iNES 1.0) or mapper/submapper (NES 2.0)
    uint8_t flags9;         // TV system (iNES 1.0) or upper CHR/PRG (NES 2.0)
    uint8_t flags10;        // TV system, PRG RAM
    uint8_t padding[5];     // Zero-filled
} ines_header_t;

// NES-specific private data stored in rom_info.private_data
typedef struct {
    int      mapper;
    int      mirroring;
    int      four_screen;
    int      has_trainer;
    int      is_nes20;
    int      has_ext_audio;
    uint32_t prg_bytes;
    uint32_t chr_bytes;
    uint32_t misc_bytes;
    uint64_t mapper_flags;
    int      prg_pages_eff;
    int      chr_pages_eff;
} nes_private_t;

static int is_nes20(const ines_header_t *hdr)
{
    return (hdr->flags7 & 0x0C) == 0x08;
}

static int get_mapper(const ines_header_t *hdr)
{
    int mapper = (hdr->flags6 >> 4) | (hdr->flags7 & 0xF0);
    if (is_nes20(hdr))
        mapper |= ((hdr->flags8 & 0x0F) << 8);
    return mapper;
}

static int get_save_size(const ines_header_t *hdr)
{
    int has_battery = (hdr->flags6 >> 1) & 1;
    if (!has_battery) return 0;

    if (is_nes20(hdr)) {
        int nvram_shift = (hdr->flags10 >> 4) & 0x0F;
        if (nvram_shift == 0) return 0;
        int size = 64 << nvram_shift;
        return (size > SAVE_MAX) ? SAVE_MAX : size;
    } else {
        int pages = hdr->flags8;
        if (pages == 0) pages = 1;
        int size = pages * 8192;
        return (size > SAVE_MAX) ? SAVE_MAX : size;
    }
}

// Build mapper_flags[63:0] matching MiSTer NES core format.
static uint64_t build_mapper_flags(const ines_header_t *hdr,
                                   int prg_pages_eff, int chr_pages_eff)
{
    uint64_t flags = 0;

    int mapper = get_mapper(hdr);
    int mirroring = hdr->flags6 & 1;
    int has_battery = (hdr->flags6 >> 1) & 1;
    int four_screen = (hdr->flags6 >> 3) & 1;
    int has_chr_ram = (chr_pages_eff == 0) ? 1 : 0;
    int nes20 = is_nes20(hdr);

    int prg_exp = 0;
    if (prg_pages_eff > 1) {
        int temp = prg_pages_eff - 1;
        while (temp > 0) { prg_exp++; temp >>= 1; }
    }

    int chr_exp = 0;
    if (chr_pages_eff > 1) {
        int temp = chr_pages_eff - 1;
        while (temp > 0) { chr_exp++; temp >>= 1; }
    }

    flags |= (mapper & 0xFF);
    flags |= ((uint64_t)(prg_exp & 7) << 8);
    flags |= ((uint64_t)(chr_exp & 7) << 11);
    flags |= ((uint64_t)mirroring << 14);
    flags |= ((uint64_t)has_chr_ram << 15);
    flags |= ((uint64_t)four_screen << 16);
    if (nes20) {
        flags |= ((uint64_t)((mapper >> 8) & 0x0F) << 17);
        int submapper = (hdr->flags8 >> 4) & 0x0F;
        flags |= ((uint64_t)submapper << 21);
    }
    flags |= ((uint64_t)has_battery << 25);

    if (nes20) {
        flags |= ((uint64_t)(hdr->flags10 & 0x0F) << 26);
        flags |= ((uint64_t)((hdr->flags10 >> 4) & 0x0F) << 31);
        flags |= ((uint64_t)1 << 35);
    }

    return flags;
}

// Page mask for cart.sv: next_power_of_2(num_2kb_pages) - 1
static uint32_t compute_page_mask(int num_2k_pages)
{
    if (num_2k_pages <= 1) return 0;
    uint32_t mask = 1;
    while (mask < (uint32_t)num_2k_pages) mask <<= 1;
    return mask - 1;
}

static int has_expansion_audio(int mapper)
{
    switch (mapper) {
        case 24: case 26:   // VRC6
        case 85:            // VRC7 (OPLL)
        case 19:            // Namco 163
        case 69:            // Sunsoft 5B (FME-7)
        case 20:            // FDS
        case 5:             // MMC5
            return 1;
        default:
            return 0;
    }
}

// ---------------------------------------------------------------
// Adapter: parse_rom
// ---------------------------------------------------------------
static int nes_parse_rom(const char *path, rom_info_t *info)
{
    memset(info, 0, sizeof(*info));

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        perror("fopen ROM");
        return -1;
    }

    ines_header_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        fprintf(stderr, "Error: couldn't read iNES header\n");
        fclose(fp);
        return -1;
    }

    if (memcmp(hdr.magic, "NES\x1A", 4) != 0) {
        fprintf(stderr, "Error: not a valid iNES file (bad magic)\n");
        fclose(fp);
        return -1;
    }

    int mapper = get_mapper(&hdr);
    int has_trainer = (hdr.flags6 >> 2) & 1;
    int mirroring = hdr.flags6 & 1;
    int four_screen = (hdr.flags6 >> 3) & 1;
    int has_battery = (hdr.flags6 >> 1) & 1;
    int save_size = get_save_size(&hdr);

    // Compute PRG/CHR sizes
    uint32_t prg_bytes, chr_bytes;
    if (is_nes20(&hdr)) {
        int prg_msb = hdr.flags9 & 0x0F;
        int chr_msb = (hdr.flags9 >> 4) & 0x0F;
        if (prg_msb == 0x0F) {
            unsigned e = hdr.prg_pages >> 2;
            unsigned m = (hdr.prg_pages & 3) * 2 + 1;
            if (e >= 31) {
                fprintf(stderr, "Error: PRG exponent %u out of range\n", e);
                fclose(fp); return -1;
            }
            prg_bytes = (1U << e) * m;
        } else {
            prg_bytes = ((prg_msb << 8) | hdr.prg_pages) * 16384U;
        }
        if (chr_msb == 0x0F) {
            unsigned e = hdr.chr_pages >> 2;
            unsigned m = (hdr.chr_pages & 3) * 2 + 1;
            if (e >= 31) {
                fprintf(stderr, "Error: CHR exponent %u out of range\n", e);
                fclose(fp); return -1;
            }
            chr_bytes = (1U << e) * m;
        } else {
            chr_bytes = ((chr_msb << 8) | hdr.chr_pages) * 8192U;
        }
    } else {
        prg_bytes = hdr.prg_pages * 16384U;
        chr_bytes = hdr.chr_pages * 8192U;
    }

    // Validate against bridge windows
    if (prg_bytes > PRG_WINDOW_MAX) {
        fprintf(stderr, "Error: PRG %uKB exceeds 512KB bridge window\n", prg_bytes / 1024);
        fclose(fp); return -1;
    }
    if (chr_bytes > CHR_WINDOW_MAX) {
        fprintf(stderr, "Error: CHR %uKB exceeds 512KB bridge window\n", chr_bytes / 1024);
        fclose(fp); return -1;
    }

    int prg_pages_eff = (prg_bytes > 0) ? (prg_bytes + 16383) / 16384 : 0;
    int chr_pages_eff = (chr_bytes > 0) ? (chr_bytes + 8191) / 8192 : 0;

    // NES 2.0 misc ROM detection
    uint32_t misc_bytes = 0;
    if (is_nes20(&hdr)) {
        int misc_areas = hdr.padding[3] & 0x03;
        if (misc_areas > 0) {
            long saved_pos = ftell(fp);
            fseek(fp, 0, SEEK_END);
            long file_size = ftell(fp);
            fseek(fp, saved_pos, SEEK_SET);
            long header_and_trainer = 16 + (has_trainer ? 512 : 0);
            long known_data = header_and_trainer + prg_bytes + chr_bytes;
            if (file_size > known_data)
                misc_bytes = (uint32_t)(file_size - known_data);
        }
    }

    // Skip trainer
    if (has_trainer)
        fseek(fp, 512, SEEK_CUR);

    // Read ROM data into region buffers
    int ri = 0;

    if (prg_bytes > 0) {
        info->regions[ri].data = (uint8_t *)malloc(prg_bytes);
        if (!info->regions[ri].data) {
            fprintf(stderr, "Error: failed to allocate %u bytes for PRG\n", prg_bytes);
            fclose(fp); return -1;
        }
        if (fread(info->regions[ri].data, 1, prg_bytes, fp) != prg_bytes) {
            fprintf(stderr, "Error: PRG read truncated\n");
            free(info->regions[ri].data);
            fclose(fp); return -1;
        }
        info->regions[ri].bridge_offset = NES_PRG_OFF;
        info->regions[ri].size = prg_bytes;
        info->regions[ri].label = "PRG ROM";
        ri++;
    }

    if (chr_bytes > 0) {
        info->regions[ri].data = (uint8_t *)malloc(chr_bytes);
        if (!info->regions[ri].data) {
            fprintf(stderr, "Error: failed to allocate %u bytes for CHR\n", chr_bytes);
            // Free previously allocated regions
            for (int j = 0; j < ri; j++) free(info->regions[j].data);
            fclose(fp); return -1;
        }
        if (fread(info->regions[ri].data, 1, chr_bytes, fp) != chr_bytes) {
            fprintf(stderr, "Error: CHR read truncated\n");
            for (int j = 0; j <= ri; j++) free(info->regions[j].data);
            fclose(fp); return -1;
        }
        info->regions[ri].bridge_offset = NES_CHR_OFF;
        info->regions[ri].size = chr_bytes;
        info->regions[ri].label = "CHR ROM";
        ri++;
    }

    fclose(fp);
    info->num_regions = ri;

    // Build config registers (0x020–0x03C)
    uint64_t mapper_flags = build_mapper_flags(&hdr, prg_pages_eff, chr_pages_eff);
    uint32_t prg_mask = compute_page_mask((prg_bytes + 2047) / 2048);
    uint32_t chr_mask = (chr_bytes > 0) ? compute_page_mask((chr_bytes + 2047) / 2048)
                                        : compute_page_mask(4);  // CHR RAM: 8KB = 4 pages

    info->config[0] = (uint32_t)(mapper_flags & 0xFFFFFFFF);   // 0x020: mapper_flags[31:0]
    info->config[1] = (uint32_t)(mapper_flags >> 32);           // 0x024: mapper_flags[63:32]
    info->config[2] = prg_bytes;                                 // 0x028: prg_size
    info->config[3] = chr_bytes;                                 // 0x02C: chr_size
    info->config[4] = prg_mask;                                  // 0x030: prg_mask
    info->config[5] = chr_mask;                                  // 0x034: chr_mask
    info->config[6] = misc_bytes;                                // 0x038: misc_size

    // Build SYS_AUDIO (0x03C)
    int ext_audio = has_expansion_audio(mapper);
    uint32_t sys_audio = 0;
    sys_audio |= (0 << 2);   // sys_type = NTSC
    sys_audio |= (1 << 4);   // int_audio = enabled
    if (ext_audio)
        sys_audio |= (1 << 5);
    info->config[7] = sys_audio;                                 // 0x03C: SYS_AUDIO
    info->num_config = 8;

    // Save info
    info->save_size = (uint32_t)save_size;
    info->has_battery = has_battery;

    // Display name (from filename)
    const char *bn = strrchr(path, '/');
    bn = bn ? bn + 1 : path;
    snprintf(info->display_name, sizeof(info->display_name), "%s", bn);

    // Savestate metadata (stored in ss_header for backward compat)
    info->ss_meta_u32[0] = (uint32_t)mapper;
    info->ss_meta_u32[1] = prg_bytes;
    info->ss_meta_u32[2] = chr_bytes;
    info->ss_meta_u32[3] = (uint32_t)save_size;
    info->ss_meta_u64    = mapper_flags;

    // Store NES-specific data for print_info
    nes_private_t *priv = (nes_private_t *)info->private_data;
    priv->mapper        = mapper;
    priv->mirroring     = mirroring;
    priv->four_screen   = four_screen;
    priv->has_trainer   = has_trainer;
    priv->is_nes20      = is_nes20(&hdr);
    priv->has_ext_audio = ext_audio;
    priv->prg_bytes     = prg_bytes;
    priv->chr_bytes     = chr_bytes;
    priv->misc_bytes    = misc_bytes;
    priv->mapper_flags  = mapper_flags;
    priv->prg_pages_eff = prg_pages_eff;
    priv->chr_pages_eff = chr_pages_eff;

    return 0;
}

// ---------------------------------------------------------------
// Adapter: print_info
// ---------------------------------------------------------------
static void nes_print_info(const rom_info_t *info)
{
    const nes_private_t *priv = (const nes_private_t *)info->private_data;

    printf("ROM: %s\n", info->display_name);
    printf("Format: %s\n", priv->is_nes20 ? "NES 2.0" : "iNES 1.0");
    printf("Mapper: %d\n", priv->mapper);
    printf("PRG ROM: %u KB (%d x 16KB pages)\n",
           priv->prg_bytes / 1024, priv->prg_pages_eff);
    printf("CHR ROM: %u KB (%d x 8KB pages)%s\n",
           priv->chr_bytes / 1024, priv->chr_pages_eff,
           priv->chr_pages_eff == 0 ? " [CHR RAM]" : "");
    printf("Mirroring: %s%s\n",
           priv->four_screen ? "4-screen" : (priv->mirroring ? "Vertical" : "Horizontal"),
           info->has_battery ? " + Battery" : "");
    printf("Save BRAM: %s, save_size=%u bytes\n",
           info->has_battery ? "battery" : "none", info->save_size);
    if (priv->has_trainer) printf("Trainer: yes (512 bytes)\n");
    if (priv->misc_bytes > 0) printf("Misc ROM: %u bytes\n", priv->misc_bytes);
    if (priv->has_ext_audio) printf("Expansion audio: yes\n");
    printf("Mapper flags: 0x%016llX\n", (unsigned long long)priv->mapper_flags);
    printf("PRG mask: 0x%X, CHR mask: 0x%X\n", info->config[4], info->config[5]);
}

// ---------------------------------------------------------------
// Adapter: get_save_size_from_header (quick check, no full parse)
// ---------------------------------------------------------------
static int nes_get_save_size_from_header(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    ines_header_t hdr;
    if (fread(&hdr, 1, sizeof(hdr), fp) != sizeof(hdr) ||
        memcmp(hdr.magic, "NES\x1A", 4) != 0) {
        fclose(fp);
        return -1;
    }
    fclose(fp);

    return get_save_size(&hdr);
}

// ---------------------------------------------------------------
// Adapter: free_info
// ---------------------------------------------------------------
static void nes_free_info(rom_info_t *info)
{
    for (int i = 0; i < info->num_regions; i++) {
        free(info->regions[i].data);
        info->regions[i].data = NULL;
    }
    info->num_regions = 0;
}

// ---------------------------------------------------------------
// NES adapter instance
// ---------------------------------------------------------------
static const char *nes_exts[] = { ".nes", NULL };

core_adapter_t nes_adapter = {
    .name           = "NES",
    .file_exts      = nes_exts,
    .save_ext       = ".srm",
    .core_build_id  = 1,
    .parse_rom      = nes_parse_rom,
    .print_info     = nes_print_info,
    .get_save_size_from_header = nes_get_save_size_from_header,
    .free_info      = nes_free_info,
    .get_menu_items     = NULL,
    .get_video_settings = NULL,
};
