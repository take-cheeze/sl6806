/*
 * sl6806_fat.h - read-only FAT16/FAT32, on top of anything that reads blocks.
 *
 * =====================================================================
 *  WHAT THIS IS, AND WHAT IT IS NOT
 * =====================================================================
 * A card in the slot is a partition table, a boot sector, a file allocation
 * table and some directories. This turns those into a directory listing and a
 * file read, and it is the last layer between `sl6806_sd_read_block()` and
 * "read the filesystem".
 *
 * It reads, creates new files and replaces a file whole - nothing else
 * (WRITING and REPLACING, below). Writing
 * to FAT means updating two copies of the allocation table and a directory
 * entry in the right order, and getting that wrong on a card that is
 * somebody's only copy of something is a different class of mistake from a
 * driver that does not work: so an existing file is only ever switched to a
 * whole new copy, never written in place.
 *
 * =====================================================================
 *  IT DOES NOT KNOW ABOUT SD
 * =====================================================================
 * The only thing it needs is a function that reads a 512-byte block. That is
 * not squeamishness about layering - it is what makes this testable. The SD
 * host on this board has never completed a command (docs/SD.md), so a FAT
 * reader wired directly to it could not be checked at all. Given a block
 * reader, `tests/host/test_fat.c` builds a real FAT16 and FAT32 image in
 * memory and reads them back, and every line below is exercised on the host.
 *
 * So when a card finally answers, the question is whether the *SD* driver
 * works. This part will already have been tested.
 *
 * =====================================================================
 *  WHAT IT SUPPORTS
 * =====================================================================
 *   - 512-byte sectors, which is every SD card;
 *   - an MBR partition table, or a boot sector at LBA 0 with no table;
 *   - FAT16 and FAT32, including the FAT32 root directory as a cluster
 *     chain and the FAT16 root as a fixed region;
 *   - 8.3 names from sl6806_fat_readdir(), which skips long-name fragments;
 *     sl6806_fat_find() looks a name up by its long name (UTF-8, including
 *     Japanese) or its short one, and sl6806_fat_list() gives each entry with
 *     its long name.
 *
 * FAT12 is refused rather than half-supported: its 12-bit entries straddle
 * sector boundaries, and no SD card is formatted that way.
 */
#ifndef SL6806_FAT_H
#define SL6806_FAT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Read one 512-byte block into `buf`. Return 0 on success, anything else on
 * failure - the value is passed straight back to the caller, so an
 * SL6806_SD_ERR_* code survives all the way up.
 */
typedef int (*sl6806_fat_read_fn)(uint32_t lba, void *buf, void *ctx);

enum {
    SL6806_FAT_OK        = 0,
    SL6806_FAT_ERR_IO    = -1,   /* the block reader failed */
    SL6806_FAT_ERR_NOFS  = -2,   /* no boot signature, or not FAT */
    SL6806_FAT_ERR_FAT12 = -3,   /* FAT12, refused */
    SL6806_FAT_ERR_PARAM = -4,   /* a BPB this code will not believe */
    SL6806_FAT_ERR_END   = -5,   /* no more directory entries */
    SL6806_FAT_ERR_EXISTS = -6,  /* sl6806_fat_commit: the name is taken  */
    SL6806_FAT_ERR_FULL  = -7,   /* no run of free clusters, or no room
                                    for the entry in its directory       */
    SL6806_FAT_ERR_NAME  = -8    /* a name FAT cannot hold                */
};

#define SL6806_FAT_SECTOR 512u

typedef struct {
    sl6806_fat_read_fn read;
    void              *ctx;

    uint32_t part_lba;            /* where the volume starts on the card   */
    uint8_t  type;                /* 16 or 32                              */
    uint8_t  sectors_per_cluster;
    uint8_t  num_fats;
    uint16_t reserved_sectors;
    uint16_t root_entries;        /* FAT16 only                            */
    uint32_t fat_sectors;
    uint32_t total_sectors;

    uint32_t fat_lba;             /* first FAT                             */
    uint32_t root_lba;            /* FAT16: the fixed root region          */
    uint32_t data_lba;            /* cluster 2 starts here                 */
    uint32_t root_cluster;        /* FAT32                                 */
    uint32_t clusters;            /* count of data clusters                */

    char     label[12];           /* from the BPB, trimmed; may be empty   */
    uint16_t fsinfo;              /* FAT32: its sector in the volume, or 0 */
} sl6806_fat_t;

typedef struct {
    char     name[13];            /* "NAME.EXT", NUL-terminated            */
    uint32_t size;
    uint32_t cluster;
    uint8_t  attr;
} sl6806_fat_entry_t;

#define SL6806_FAT_ATTR_READONLY  0x01u
#define SL6806_FAT_ATTR_HIDDEN    0x02u
#define SL6806_FAT_ATTR_SYSTEM    0x04u
#define SL6806_FAT_ATTR_LABEL     0x08u
#define SL6806_FAT_ATTR_DIR       0x10u
#define SL6806_FAT_ATTR_LFN       0x0Fu

/*
 * Find the filesystem and fill in `fs`. Looks at LBA 0: if it is a partition
 * table, the first FAT partition in it is used; if it is a boot sector
 * itself, that is used. Returns SL6806_FAT_OK or one of the errors above.
 */
int sl6806_fat_mount(sl6806_fat_t *fs, sl6806_fat_read_fn read, void *ctx);

/* The root directory's starting cluster, or 0 for a FAT16 fixed root. Pass
 * the result to sl6806_fat_readdir(). */
uint32_t sl6806_fat_root(const sl6806_fat_t *fs);

/*
 * Read the `index`-th usable entry of a directory - deleted entries, long-name
 * fragments and the volume label are skipped, so indices are dense.
 *
 * Returns SL6806_FAT_OK, SL6806_FAT_ERR_END past the last entry, or an I/O
 * error. `dir_cluster` of 0 means the FAT16 fixed root.
 */
int sl6806_fat_readdir(const sl6806_fat_t *fs, uint32_t dir_cluster,
                       unsigned index, sl6806_fat_entry_t *out);

/*
 * Find `name` (UTF-8, one path component) in a directory: an entry whose long
 * name or 8.3 name equals it, ASCII letters compared without case, as FAT
 * does. Returns SL6806_FAT_OK with `out` filled in, SL6806_FAT_ERR_END when
 * no entry has the name, or an I/O error.
 */
int sl6806_fat_find(const sl6806_fat_t *fs, uint32_t dir_cluster,
                    const char *name, sl6806_fat_entry_t *out);

/*
 * Every file and directory in a directory, in order, with its name: the long
 * name in UTF-8 when it has one, else the 8.3 name. `fn` returning non-zero
 * stops the walk. The name is only valid during the call. Returns
 * SL6806_FAT_OK, or an I/O error.
 */
typedef int (*sl6806_fat_list_fn)(const char *name, const sl6806_fat_entry_t *e,
                                  void *ctx);
int sl6806_fat_list(const sl6806_fat_t *fs, uint32_t dir_cluster,
                    sl6806_fat_list_fn fn, void *ctx);

/*
 * WRITING. Not "read-only, deliberately" any more, but narrow: a new file is
 * created whole, in an order that cannot hurt what is already on the card.
 *
 *   1. sl6806_fat_alloc() picks a run of free clusters. Nothing is written.
 *   2. The caller writes the data into it: sector `lba` onwards, in order.
 *   3. sl6806_fat_commit() writes the chain into every copy of the FAT, then
 *      the directory entry - long name and 8.3 name - and only then does the
 *      file exist. FAT32's FSInfo free count is marked unknown.
 *
 * Cut the power before 3 and nothing changed; during 3, at worst clusters
 * are marked used that no entry names (what a disk check reclaims). A
 * directory never grows: a name that is taken, or a directory with no free
 * slots left in its clusters, is refused (but see REPLACING).
 */
typedef int (*sl6806_fat_write_fn)(uint32_t lba, const void *buf, void *ctx);

typedef struct {
    uint32_t first;               /* first cluster, 0 for an empty file    */
    uint32_t count;               /* clusters                              */
    uint32_t size;                /* bytes                                 */
    uint32_t lba;                 /* the first cluster's first sector      */
} sl6806_fat_alloc_t;

int sl6806_fat_alloc(const sl6806_fat_t *fs, uint32_t size,
                     sl6806_fat_alloc_t *out);
int sl6806_fat_commit(const sl6806_fat_t *fs, sl6806_fat_write_fn write,
                      void *ctx, uint32_t dir_cluster, const char *name,
                      const sl6806_fat_alloc_t *a);

/*
 * REPLACING: sl6806_fat_commit() for a name that may be taken - a save
 * written over the last one. The new data goes into its own clusters first
 * (steps 1 and 2 above); then the new chain goes into every FAT copy, then one
 * directory sector write points the entry at it (cluster, size), and only
 * then is the old chain freed. A power cut leaves the old file or the new one
 * whole, at worst with clusters no entry names. A name that is not there is
 * created (sl6806_fat_commit); a directory, label or read-only file is
 * refused with SL6806_FAT_ERR_EXISTS.
 */
int sl6806_fat_replace(const sl6806_fat_t *fs, sl6806_fat_write_fn write,
                       void *ctx, uint32_t dir_cluster, const char *name,
                       const sl6806_fat_alloc_t *a);

/*
 * Read `len` bytes from `offset` within a file. Returns the number of bytes
 * read, or a negative error. Reads that run past the end of the chain stop
 * short rather than failing.
 */
int32_t sl6806_fat_read(const sl6806_fat_t *fs, uint32_t cluster,
                        uint32_t offset, void *buf, uint32_t len);

/* The next cluster in a chain, 0 for "end of chain", or a negative error. */
int32_t sl6806_fat_next_cluster(const sl6806_fat_t *fs, uint32_t cluster);

#ifdef __cplusplus
}
#endif

#endif /* SL6806_FAT_H */
