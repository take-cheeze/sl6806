/*
 * SdCard - read the TF card: the slot's host (variant.h, SL6806_TF_SD_HOST),
 * identified through the mask ROM's HAL_SD_Init, then the FAT volume on it.
 *
 * WHAT YOU SHOULD SEE: the card-detect level (0 with a card in), the card's
 * type and size, the volume's label, and the root directory with the first
 * folder's contents.
 *
 * Verified on hardware 2026-12-07 with a 16 GB SDHC card formatted FAT32:
 * docs/SD.md, "The TF slot is the second host".
 *
 * One step per loop() call, each waiting for the console to drain: poll mode
 * runs loop() inside the boot ROM's USB handler, see examples/SdFiles.
 */

#include <Arduino.h>

extern "C" {
#include "sl6806_console.h"
#include "sl6806_fat.h"
#include "sl6806_padctl.h"
#include "sl6806_sd.h"
}
#include "variant.h"

static int step;
static bool card_up;
static sl6806_fat_t fs;

static int block_read(uint32_t lba, void *buf, void *ctx)
{
    (void)ctx;
    return sl6806_sd_read_block(lba, buf) == SL6806_SD_OK ? 0 : -1;
}

static void list(uint32_t dir, unsigned max)
{
    sl6806_fat_entry_t e;

    for (unsigned i = 0; i < max && sl6806_fat_readdir(&fs, dir, i, &e) == SL6806_FAT_OK; i++) {
        Serial.print("  ");
        Serial.print(e.name);
        if (e.attr & SL6806_FAT_ATTR_DIR)
            Serial.println("/");
        else {
            Serial.print("  ");
            Serial.println(e.size);
        }
    }
}

void setup()
{
    Serial.begin(115200);
    Serial.println();
    Serial.println("=== SL6806: the TF card ===");
}

void loop()
{
    if (sl6806_console_space() < (int)(SL6806_CONSOLE_SIZE / 2))
        return;

    switch (step++) {
    case 0: {
        sl6806_gpio_vendor_register(sl6806_padctl_vendor());
        int level = sl6806_pad_read(SL6806_TF_DETECT_PAD);
        Serial.print("card detect: ");
        Serial.println(level == 0 ? "card in" : "empty slot - insert a card and re-run");
        if (level != 0)
            step = 99;
        break;
    }
    case 1: {
        sl6806_sd_card_t card;
        sl6806_sd_select_host(SL6806_TF_SD_HOST);
        int err = sl6806_sd_begin_rom(&card);
        Serial.print("identify: ");
        Serial.println(sl6806_sd_strerror(err));
        if (err != SL6806_SD_OK) {
            step = 99;
            break;
        }
        card_up = true;
        Serial.print("  ");
        Serial.print(card.type == SL6806_SD_TYPE_SDHC ? "SDHC" : "SDSC");
        Serial.print(", ");
        Serial.print(card.block_count / 2048u);
        Serial.println(" MiB");
        break;
    }
    case 2: {
        int err = sl6806_fat_mount(&fs, block_read, nullptr);
        Serial.print("mount: ");
        Serial.print(err);
        if (err != SL6806_FAT_OK) {
            Serial.println(" - not a FAT16/FAT32 volume");
            step = 99;
            break;
        }
        Serial.print("  FAT");
        Serial.print(fs.type);
        Serial.print(", label '");
        Serial.print(fs.label);
        Serial.println("'");
        list(sl6806_fat_root(&fs), 16);
        break;
    }
    case 3: {
        sl6806_fat_entry_t e;
        for (unsigned i = 0; sl6806_fat_readdir(&fs, sl6806_fat_root(&fs), i, &e) == SL6806_FAT_OK; i++) {
            if (e.attr & SL6806_FAT_ATTR_DIR) {
                Serial.print("/");
                Serial.print(e.name);
                Serial.println(":");
                list(e.cluster, 16);
                break;
            }
        }
        Serial.println("done.");
        break;
    }
    default:
        break;
    }
}
