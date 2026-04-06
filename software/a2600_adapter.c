// ============================================================================
// a2600_adapter.c — Atari 2600 core adapter for RetroDE Core Manager
// ============================================================================
// Handles Atari 2600 ROM loading and config register setup. All A2600-specific
// logic lives here; coremgr.c is generic.
//
// The Atari 2600 uses raw binary ROM files (no header). Bank-switching type
// can be auto-detected from file size or overridden via file extension.
//
// Bridge config registers (ABI v1.0, A2600 core):
//   0x020: CFG0 — packed bitfield (PAL, decomb, color, difficulty, etc.)
//   0x024: ROM_SIZE_CFG — ROM size in bytes (0 = auto-count from writes)
//
// ROM window: 0x100000, max 64KB.
//
// Build: linked into coremgr (not standalone)
// ============================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <sys/stat.h>

#include "core_adapter.h"

// ---------------------------------------------------------------
// Bridge layout (A2600-specific)
// ---------------------------------------------------------------
#define A2600_ROM_OFF       0x100000        // ROM staging window
#define A2600_ROM_MAX       (64U * 1024U)   // 64KB max cart

// ---------------------------------------------------------------
// CFG0 bitfield layout (matches a2600_hps_bridge.sv)
// ---------------------------------------------------------------
#define CFG0_PAL_SHIFT        0
#define CFG0_DECOMB_SHIFT     1
#define CFG0_COLOR_SHIFT      2
#define CFG0_DIFFICULTY_SHIFT 3
#define CFG0_SWAP_SHIFT       5
#define CFG0_PTYPE_SHIFT      6
#define CFG0_SUPERCHIP_SHIFT  8
#define CFG0_FORCE_BS_SHIFT   9
#define CFG0_SCALE_SHIFT      13
#define CFG0_GAMMA_SHIFT      15

// A2600 private data stored in rom_info.private_data
typedef struct {
    int      force_bs;
    int      pal;
    int      decomb;
    int      superchip;
    int      scale_mode;
    int      gamma_en;
    uint32_t rom_bytes;
    uint32_t cfg0;
} a2600_private_t;

// ---------------------------------------------------------------
// Bank-switching detection from file extension
// ---------------------------------------------------------------
static int detect_force_bs_from_ext(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (!dot || !dot[1]) return 0;

    char ext[8];
    size_t i = 0;
    dot++;
    while (dot[i] && i < sizeof(ext) - 1) {
        ext[i] = (char)toupper((unsigned char)dot[i]);
        i++;
    }
    ext[i] = '\0';

    // Known mapper-hint extensions
    if (!strcmp(ext, "F8")) return 1;
    if (!strcmp(ext, "F6")) return 2;
    if (!strcmp(ext, "FE")) return 3;
    if (!strcmp(ext, "E0")) return 4;
    if (!strcmp(ext, "3F")) return 5;
    if (!strcmp(ext, "F4")) return 6;
    if (!strcmp(ext, "P2")) return 7;
    if (!strcmp(ext, "FA")) return 8;
    if (!strcmp(ext, "CV")) return 9;
    if (!strcmp(ext, "UA")) return 11;
    if (!strcmp(ext, "E7")) return 12;
    if (!strcmp(ext, "F0")) return 13;
    if (!strcmp(ext, "32")) return 14;

    return 0;  // auto-detect
}

static const char *bs_name(int bs)
{
    static const char *names[] = {
        "auto", "F8", "F6", "FE", "E0", "3F", "F4", "P2",
        "FA", "CV", "??", "UA", "E7", "F0", "32"
    };
    if (bs >= 0 && bs <= 14) return names[bs];
    return "??";
}

static uint32_t build_cfg0(int pal, int decomb, int superchip, int force_bs,
                            int scale_mode, int gamma_en)
{
    uint32_t cfg = 0;
    cfg |= (pal ? 1u : 0u) << CFG0_PAL_SHIFT;
    cfg |= (decomb ? 1u : 0u) << CFG0_DECOMB_SHIFT;
    cfg |= 1u << CFG0_COLOR_SHIFT;           // default to color mode
    cfg |= 3u << CFG0_DIFFICULTY_SHIFT;      // default both difficulty switches high
    cfg |= (superchip ? 1u : 0u) << CFG0_SUPERCHIP_SHIFT;
    cfg |= ((uint32_t)(force_bs & 0xF)) << CFG0_FORCE_BS_SHIFT;
    cfg |= ((uint32_t)(scale_mode & 0x3)) << CFG0_SCALE_SHIFT;
    cfg |= (gamma_en ? 1u : 0u) << CFG0_GAMMA_SHIFT;
    return cfg;
}

// ---------------------------------------------------------------
// Adapter: parse_rom
// ---------------------------------------------------------------
static int a2600_parse_rom(const char *path, rom_info_t *info)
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

    if (file_size <= 0 || (uint32_t)file_size > A2600_ROM_MAX) {
        fprintf(stderr, "Error: ROM size %ld invalid (max %u bytes)\n",
                file_size, A2600_ROM_MAX);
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

    // Detect bank-switching from file extension
    int force_bs = detect_force_bs_from_ext(path);

    // Build CFG0 with safe defaults
    // (PAL=0, decomb=0, superchip=0, scale=integer, vivid=off)
    int pal = 0, decomb = 0, superchip = 0, scale_mode = 0, gamma_en = 0;
    uint32_t cfg0 = build_cfg0(pal, decomb, superchip, force_bs, scale_mode, gamma_en);

    // Config registers:
    //   config[0] = CFG0           (0x020)
    //   config[1] = ROM_SIZE_CFG   (0x024) — set to actual size so core knows
    info->config[0] = cfg0;
    info->config[1] = (uint32_t)file_size;
    info->num_config = 2;

    // Single ROM region
    info->regions[0].bridge_offset = A2600_ROM_OFF;
    info->regions[0].data = rom_data;
    info->regions[0].size = (uint32_t)file_size;
    info->regions[0].label = "Cart ROM";
    info->num_regions = 1;

    // No battery saves on Atari 2600
    info->save_size = 0;
    info->has_battery = 0;

    // Display name from filename
    const char *bn = strrchr(path, '/');
    bn = bn ? bn + 1 : path;
    snprintf(info->display_name, sizeof(info->display_name), "%s", bn);

    // Savestate metadata (A2600 has minimal metadata)
    info->ss_meta_u32[0] = (uint32_t)force_bs;
    info->ss_meta_u32[1] = (uint32_t)file_size;

    // Store private data for print_info
    a2600_private_t *priv = (a2600_private_t *)info->private_data;
    priv->force_bs   = force_bs;
    priv->pal        = pal;
    priv->decomb     = decomb;
    priv->superchip  = superchip;
    priv->scale_mode = scale_mode;
    priv->gamma_en   = gamma_en;
    priv->rom_bytes  = (uint32_t)file_size;
    priv->cfg0       = cfg0;

    return 0;
}

// ---------------------------------------------------------------
// Adapter: print_info
// ---------------------------------------------------------------
static void a2600_print_info(const rom_info_t *info)
{
    const a2600_private_t *priv = (const a2600_private_t *)info->private_data;
    static const char *scale_names[] = {"integer", "fit", "full"};

    printf("ROM:  %s\n", info->display_name);
    printf("Size: %u bytes (%u KB)\n", priv->rom_bytes, priv->rom_bytes / 1024);
    printf("Bank switch: %s (force_bs=%d)\n", bs_name(priv->force_bs), priv->force_bs);
    printf("CFG0: 0x%08X (pal=%d decomb=%d superchip=%d scale=%s vivid=%s)\n",
           priv->cfg0, priv->pal, priv->decomb, priv->superchip,
           scale_names[priv->scale_mode & 3],
           priv->gamma_en ? "on" : "off");
}

// ---------------------------------------------------------------
// Adapter: get_save_size_from_header
// ---------------------------------------------------------------
static int a2600_get_save_size_from_header(const char *path)
{
    (void)path;
    return 0;  // Atari 2600 carts have no battery-backed save
}

// ---------------------------------------------------------------
// Adapter: free_info
// ---------------------------------------------------------------
static void a2600_free_info(rom_info_t *info)
{
    for (int i = 0; i < info->num_regions; i++) {
        free(info->regions[i].data);
        info->regions[i].data = NULL;
    }
    info->num_regions = 0;
}

// ---------------------------------------------------------------
// A2600 adapter instance
// ---------------------------------------------------------------
static const char *a2600_exts[] = {
    ".a26", ".bin",
    // Mapper-hint extensions
    ".f8", ".f6", ".fe", ".e0", ".3f", ".f4", ".p2", ".fa",
    ".cv", ".ua", ".e7", ".f0", ".32",
    NULL
};

core_adapter_t a2600_adapter = {
    .name           = "Atari2600",
    .file_exts      = a2600_exts,
    .save_ext       = NULL,         // no saves
    .core_build_id  = 1,
    .parse_rom      = a2600_parse_rom,
    .print_info     = a2600_print_info,
    .get_save_size_from_header = a2600_get_save_size_from_header,
    .free_info      = a2600_free_info,
    .get_menu_items = NULL,
};
