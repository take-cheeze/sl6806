/*
 * test_fat.c - the FAT reader against filesystems built here.
 *
 * WHY THIS FILE IS THE POINT OF THE FAT LAYER. The SD host on this board has
 * never completed a command, so a filesystem reader wired straight to it
 * could not be checked at all - it would be a fourth layer of untested code
 * on top of three. Because sl6806_fat.c takes a block-reader callback and
 * knows nothing about SD, the images below are real FAT16 and FAT32 volumes
 * built in memory, and every path through the reader runs here.
 *
 * So when a card finally answers, this part is already known to work and the
 * question is only whether the SD driver does.
 *
 * The images are constructed rather than copied from a fixture, which is
 * deliberate: a fixture proves the reader agrees with whatever produced it,
 * while a constructed image proves it agrees with the *specification*, field
 * offset by field offset. Four things get pinned down that a fixture would
 * let slide:
 *
 *   1. **The FAT width comes from the cluster count**, not the "FAT16   "
 *      string in the boot sector, which is a comment and is routinely wrong.
 *      The two images below differ only in geometry.
 *   2. **The MBR is optional.** A card straight from a camera has a partition
 *      table; one formatted by a phone may not. Both are tested.
 *   3. **Long-name entries are skipped, not parsed as files.** An LFN
 *      fragment has attribute 0x0F and would otherwise appear as a file with
 *      a garbage name.
 *   4. **Chains are followed.** Files and directories bigger than one cluster
 *      are the case that a single-cluster test never reaches.
 */

#include <stdio.h>
#include <string.h>

#include "sl6806_fat.h"

static int failures, checks;

#define CHECK(cond, what) do {                                          \
        checks++;                                                       \
        if (!(cond)) {                                                  \
            printf("  FAIL %s (%s:%d)\n", (what), __FILE__, __LINE__);  \
            failures++;                                                 \
        }                                                               \
    } while (0)

/* ------------------------------------------------------------------ */
/* A card, in memory                                                   */
/* ------------------------------------------------------------------ */

/*
 * A sparse card. The FAT type is decided by the *cluster count*, and the
 * thresholds are 4085 and 65525 - so a test image has to be big enough to
 * land on the right side of them, and a FAT32 volume needs a couple of
 * hundred thousand sectors. Backing only the sectors actually written keeps
 * that to a few kilobytes, and unwritten sectors read as zeros exactly as a
 * freshly formatted card's would.
 */
#define CARD_SECTORS 200000u
#define BACKED       96u

static struct { uint32_t lba; uint8_t data[512]; } backed[BACKED];
static unsigned n_backed;
static unsigned reads;

/* The sector at `lba`, allocating a backing store for it. */
static uint8_t *sector(uint32_t lba)
{
    unsigned i;

    for (i = 0; i < n_backed; i++)
        if (backed[i].lba == lba)
            return backed[i].data;
    if (n_backed == BACKED) {
        printf("  test image needs more than %u backed sectors\n", BACKED);
        return backed[0].data;
    }
    backed[n_backed].lba = lba;
    memset(backed[n_backed].data, 0, 512);
    return backed[n_backed++].data;
}

static int card_read(uint32_t lba, void *buf, void *ctx)
{
    unsigned i;

    (void)ctx;
    if (lba >= CARD_SECTORS)
        return -1;                  /* off the end: a real I/O failure */
    reads++;
    memset(buf, 0, 512);
    for (i = 0; i < n_backed; i++)
        if (backed[i].lba == lba) {
            memcpy(buf, backed[i].data, 512);
            break;
        }
    return 0;
}

static unsigned writes;

static int card_write(uint32_t lba, const void *buf, void *ctx)
{
    (void)ctx;
    if (lba >= CARD_SECTORS)
        return -1;
    writes++;
    memcpy(sector(lba), buf, 512);
    return 0;
}

/* A reader that always fails, to check errors propagate rather than being
 * mistaken for an empty directory. */
static int dead_read(uint32_t lba, void *buf, void *ctx)
{
    (void)lba; (void)buf; (void)ctx;
    return -99;
}

static void card_reset(void)
{
    n_backed = 0;
    reads = 0;
}

static void put16(uint8_t *p, unsigned off, uint16_t v)
{
    p[off] = (uint8_t)v;
    p[off + 1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, unsigned off, uint32_t v)
{
    p[off] = (uint8_t)v;
    p[off + 1] = (uint8_t)(v >> 8);
    p[off + 2] = (uint8_t)(v >> 16);
    p[off + 3] = (uint8_t)(v >> 24);
}

/* --- geometry of whichever image is currently built ----------------- */

static struct {
    uint32_t part_lba, fat_lba, root_lba, data_lba;
    uint32_t root_cluster;
    unsigned spc, type;
} img;

static void set_fat_entry(uint32_t cluster, uint32_t value)
{
    if (img.type == 32u) {
        uint32_t lba = img.fat_lba + cluster / 128u;
        put32(sector(lba), (cluster % 128u) * 4u, value);
    } else {
        uint32_t lba = img.fat_lba + cluster / 256u;
        put16(sector(lba), (cluster % 256u) * 2u, (uint16_t)value);
    }
}

static uint32_t cluster_lba(uint32_t cluster)
{
    return img.data_lba + (cluster - 2u) * img.spc;
}

/* Write a directory entry into `sector` at slot `slot`. */
static void put_entry(uint32_t lba, unsigned slot, const char *name83,
                      uint8_t attr, uint32_t cluster, uint32_t size)
{
    uint8_t *d = sector(lba) + slot * 32u;
    unsigned i;

    for (i = 0; i < 11u; i++)
        d[i] = (uint8_t)name83[i];
    d[11] = attr;
    put16(d, 20, (uint16_t)(cluster >> 16));
    put16(d, 26, (uint16_t)cluster);
    put32(d, 28, size);
}

/* The checksum a long name's fragments carry: of the 11-byte short name. */
static uint8_t lfn_sum(const char *name83)
{
    uint8_t sum = 0;
    unsigned i;

    for (i = 0; i < 11u; i++)
        sum = (uint8_t)(((sum & 1u) ? 0x80u : 0u) + (sum >> 1) + (uint8_t)name83[i]);
    return sum;
}

/* Writes `name` (UTF-16, `n` units) as long-name fragments from directory slot
 * `*slot` of the chain `lbas` (one sector per cluster), last fragment first as
 * FAT stores them, then the short entry. `sum_of` is the short name the
 * fragments claim (a wrong one makes orphans). */
static void put_long(const uint32_t *lbas, unsigned *slot, const uint16_t *name,
                     unsigned n, const char *name83, const char *sum_of,
                     uint8_t attr, uint32_t cluster, uint32_t size)
{
    static const uint8_t at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    unsigned frags = (n + 12u) / 13u, f, i;

    for (f = frags; f >= 1u; f--) {
        uint8_t *d = sector(lbas[*slot / 16u]) + (*slot % 16u) * 32u;

        memset(d, 0, 32);
        d[0] = (uint8_t)(f | (f == frags ? 0x40u : 0u));
        d[11] = SL6806_FAT_ATTR_LFN;
        d[13] = lfn_sum(sum_of);
        for (i = 0; i < 13u; i++) {
            unsigned k = (f - 1u) * 13u + i;
            uint16_t u = k < n ? name[k] : k == n ? 0u : 0xFFFFu;

            put16(d, at[i], u);
        }
        ++*slot;
    }
    put_entry(lbas[*slot / 16u], *slot % 16u, name83, attr, cluster, size);
    ++*slot;
}

static unsigned ascii16(const char *a, uint16_t *out)
{
    unsigned n = 0;

    while (a[n]) {
        out[n] = (uint8_t)a[n];
        n++;
    }
    return n;
}

/*
 * Build a FAT16 volume inside an MBR partition.
 *
 * Geometry chosen so the cluster count lands between 4085 and 65524, which is
 * what makes it FAT16 by the specification's own rule.
 */
static void build_fat16(void)
{
    uint8_t *mbr, *bpb;
    uint32_t part = 64u, total = 40000u, fat_sectors = 160u, i;

    card_reset();
    memset(&img, 0, sizeof(img));

    /* MBR: one partition, type 0x06, starting at 64. */
    mbr = sector(0);
    mbr[446 + 4] = 0x06;
    put32(mbr, 446 + 8, part);
    put32(mbr, 446 + 12, total);
    mbr[510] = 0x55; mbr[511] = 0xAA;

    bpb = sector(part);
    bpb[0] = 0xEB; bpb[1] = 0x3C; bpb[2] = 0x90;
    memcpy(bpb + 3, "MSDOS5.0", 8);
    put16(bpb, 11, 512);
    bpb[13] = 1;                        /* sectors per cluster */
    put16(bpb, 14, 4);                  /* reserved */
    bpb[16] = 2;                        /* two FATs */
    put16(bpb, 17, 512);                /* root entries */
    put16(bpb, 19, (uint16_t)total);
    put16(bpb, 22, (uint16_t)fat_sectors);
    memcpy(bpb + 43, "TESTVOL16  ", 11);
    memcpy(bpb + 54, "FAT12   ", 8);    /* deliberately a lie - see the header */
    bpb[510] = 0x55; bpb[511] = 0xAA;

    img.part_lba = part;
    img.spc = 1;
    img.type = 16;
    img.fat_lba = part + 4u;
    img.root_lba = img.fat_lba + 2u * fat_sectors;
    img.data_lba = img.root_lba + (512u * 32u) / 512u;

    /* ~39,700 clusters: comfortably inside FAT16's 4085..65524 window. */

    /* Root: a long-name fragment (must be skipped), the volume label (must be
     * skipped), a file of two clusters, and a subdirectory. */
    put_entry(img.root_lba, 0, "\x41LONGNAM\x00\x00\x00", SL6806_FAT_ATTR_LFN, 0, 0);
    put_entry(img.root_lba, 1, "TESTVOL16  ", SL6806_FAT_ATTR_LABEL, 0, 0);
    put_entry(img.root_lba, 2, "HELLO   TXT", 0, 2, 600);
    put_entry(img.root_lba, 3, "SUBDIR     ", SL6806_FAT_ATTR_DIR, 5, 0);

    /* HELLO.TXT spans clusters 2 and 3 at one sector each. */
    set_fat_entry(2, 3);
    set_fat_entry(3, 0xFFFF);
    for (i = 0; i < 512u; i++)
        sector(cluster_lba(2))[i] = (uint8_t)('A' + (i % 26u));
    for (i = 0; i < 512u; i++)
        sector(cluster_lba(3))[i] = (uint8_t)('a' + (i % 26u));

    /* SUBDIR holds one file. */
    set_fat_entry(5, 0xFFFF);
    put_entry(cluster_lba(5), 0, ".          ", SL6806_FAT_ATTR_DIR, 5, 0);
    put_entry(cluster_lba(5), 1, "..         ", SL6806_FAT_ATTR_DIR, 0, 0);
    put_entry(cluster_lba(5), 2, "INNER   BIN", 0, 6, 4);
    set_fat_entry(6, 0xFFFF);
    memcpy(sector(cluster_lba(6)), "\xDE\xAD\xBE\xEF", 4);
}

/*
 * Build a FAT32 volume with no partition table - the boot sector is LBA 0.
 * Four sectors per cluster, and a root directory that spans two clusters so
 * the chain-following path in readdir() is exercised.
 */
static void build_fat32(void)
{
    uint8_t *bpb;
    uint32_t total = 200000u, fat_sectors = 1536u, i;

    card_reset();
    memset(&img, 0, sizeof(img));

    bpb = sector(0);
    bpb[0] = 0xEB; bpb[1] = 0x58; bpb[2] = 0x90;
    put16(bpb, 11, 512);
    bpb[13] = 1;                        /* sectors per cluster */
    put16(bpb, 14, 32);                 /* reserved */
    bpb[16] = 2;
    put16(bpb, 17, 0);                  /* no fixed root: FAT32 */
    put16(bpb, 19, 0);
    put32(bpb, 32, total);
    put16(bpb, 22, 0);
    put32(bpb, 36, fat_sectors);
    put32(bpb, 44, 2);                  /* root cluster */
    memcpy(bpb + 71, "TESTVOL32  ", 11);
    bpb[510] = 0x55; bpb[511] = 0xAA;

    img.part_lba = 0;
    img.spc = 1;
    img.type = 32;
    img.fat_lba = 32u;
    img.data_lba = 32u + 2u * fat_sectors;
    img.root_cluster = 2;

    /* ~196,000 clusters, so the count says FAT32 rather than the BPB string.
     * The root spans clusters 2 -> 3, one sector each, so the sixteen entries
     * of cluster 2 fill it and the seventeenth is only reachable by following
     * the chain. */
    set_fat_entry(2, 3);
    set_fat_entry(3, 0x0FFFFFFF);

    for (i = 0; i < 16u; i++) {
        char name[12];

        snprintf(name, sizeof(name), "FILE%03u TXT", (unsigned)i);
        put_entry(cluster_lba(2), i, name, 0, 0, i);
    }
    put_entry(cluster_lba(3), 0, "LAST    TXT", 0, 10, 9);

    set_fat_entry(10, 0x0FFFFFFF);
    memcpy(sector(cluster_lba(10)), "penultima", 9);
}

/* ------------------------------------------------------------------ */
/* Tests                                                               */
/* ------------------------------------------------------------------ */

static void test_fat16(void)
{
    sl6806_fat_t fs;
    sl6806_fat_entry_t e;
    static uint8_t buf[1024];
    int32_t n;

    printf("FAT16 in an MBR partition\n");
    build_fat16();

    CHECK(sl6806_fat_mount(&fs, card_read, NULL) == SL6806_FAT_OK, "it mounts");
    CHECK(fs.type == 16u, "the cluster count says FAT16");
    CHECK(fs.part_lba == 64u, "the partition was found in the MBR");
    CHECK(fs.sectors_per_cluster == 1u, "geometry came from the BPB");
    CHECK(strcmp(fs.label, "TESTVOL16") == 0, "the label is trimmed");
    CHECK(sl6806_fat_root(&fs) == 0u, "FAT16's root is the fixed region");

    /* The long-name fragment and the volume label must not be entries. */
    CHECK(sl6806_fat_readdir(&fs, 0, 0, &e) == SL6806_FAT_OK, "first entry");
    CHECK(strcmp(e.name, "HELLO.TXT") == 0, "long names and labels are skipped");
    CHECK(e.size == 600u, "size comes back");
    CHECK(!(e.attr & SL6806_FAT_ATTR_DIR), "and it is not a directory");

    CHECK(sl6806_fat_readdir(&fs, 0, 1, &e) == SL6806_FAT_OK, "second entry");
    CHECK(strcmp(e.name, "SUBDIR") == 0, "a name with no extension has no dot");
    CHECK((e.attr & SL6806_FAT_ATTR_DIR) != 0, "and is a directory");

    CHECK(sl6806_fat_readdir(&fs, 0, 2, &e) == SL6806_FAT_ERR_END,
          "past the last entry is END, not an error");

    /* A read that crosses a cluster boundary. */
    n = sl6806_fat_read(&fs, 2, 0, buf, 600);
    CHECK(n == 600, "600 bytes read across two clusters");
    CHECK(buf[0] == 'A' && buf[25] == 'Z', "the first cluster's contents");
    CHECK(buf[512] == 'a', "and the second's, following the chain");

    /* An offset that lands in the second cluster. */
    n = sl6806_fat_read(&fs, 2, 520, buf, 8);
    CHECK(n == 8, "a read starting past the first cluster");
    CHECK(buf[0] == (uint8_t)('a' + 8), "lands at the right byte");

    /* The subdirectory. */
    CHECK(sl6806_fat_readdir(&fs, 5, 2, &e) == SL6806_FAT_OK, "into a subdir");
    CHECK(strcmp(e.name, "INNER.BIN") == 0, "past its . and .. entries");
    n = sl6806_fat_read(&fs, e.cluster, 0, buf, 4);
    CHECK(n == 4 && buf[0] == 0xDE && buf[3] == 0xEF, "and its contents");
}

static void test_fat32(void)
{
    sl6806_fat_t fs;
    sl6806_fat_entry_t e;
    static uint8_t buf[32];
    int32_t n;

    printf("FAT32 with no partition table\n");
    build_fat32();

    CHECK(sl6806_fat_mount(&fs, card_read, NULL) == SL6806_FAT_OK,
          "a boot sector at LBA 0 mounts without an MBR");
    CHECK(fs.type == 32u, "the cluster count says FAT32");
    CHECK(fs.part_lba == 0u, "the volume starts at zero");
    CHECK(sl6806_fat_root(&fs) == 2u, "the root cluster comes from the BPB");
    CHECK(strcmp(fs.label, "TESTVOL32") == 0, "the FAT32 label offset");

    CHECK(sl6806_fat_readdir(&fs, 2, 0, &e) == SL6806_FAT_OK, "first entry");
    CHECK(strcmp(e.name, "FILE000.TXT") == 0, "named as expected");

    CHECK(sl6806_fat_readdir(&fs, 2, 15, &e) == SL6806_FAT_OK,
          "the last entry of the first cluster");
    CHECK(strcmp(e.name, "FILE015.TXT") == 0, "still right at the boundary");

    /* This one is only reachable by following the root's chain. */
    CHECK(sl6806_fat_readdir(&fs, 2, 16, &e) == SL6806_FAT_OK,
          "an entry in the root's SECOND cluster");
    CHECK(strcmp(e.name, "LAST.TXT") == 0, "the chain was followed");

    n = sl6806_fat_read(&fs, e.cluster, 0, buf, 9);
    CHECK(n == 9 && memcmp(buf, "penultima", 9) == 0, "and its contents");

    CHECK(sl6806_fat_readdir(&fs, 2, 17, &e) == SL6806_FAT_ERR_END,
          "and then the end");
}

static void test_refusals(void)
{
    sl6806_fat_t fs;
    sl6806_fat_entry_t e;

    printf("things it should refuse\n");

    /* No signature at all. */
    card_reset();
    CHECK(sl6806_fat_mount(&fs, card_read, NULL) == SL6806_FAT_ERR_NOFS,
          "an unformatted card is refused");

    /* A signature but nothing behind it - the case that matters, because
     * 0x55AA appears on any card that was ever partitioned. */
    card_reset();
    sector(0)[510] = 0x55; sector(0)[511] = 0xAA;
    CHECK(sl6806_fat_mount(&fs, card_read, NULL) == SL6806_FAT_ERR_NOFS,
          "a boot signature alone is not a filesystem");

    /* FAT12 geometry: too few clusters. Refused rather than half-read, and
     * the refusal is specific so a caller can say why. */
    build_fat16();
    put16(sector(64), 19, 1000);        /* shrink the volume */
    CHECK(sl6806_fat_mount(&fs, card_read, NULL) == SL6806_FAT_ERR_FAT12,
          "FAT12 is refused by cluster count, not by the BPB string");

    /* A BPB that looks like one and is not usable: zero reserved sectors
     * would put the FAT on top of the boot sector. */
    build_fat16();
    put16(sector(64), 14, 0);
    CHECK(sl6806_fat_mount(&fs, card_read, NULL) == SL6806_FAT_ERR_PARAM,
          "zero reserved sectors is refused");

    /* Zero sectors per cluster does not even look like a BPB, so the mount
     * falls through the partition scan and finds nothing. Different error,
     * and worth pinning: it must not divide by it. */
    build_fat16();
    sector(64)[13] = 0;
    CHECK(sl6806_fat_mount(&fs, card_read, NULL) == SL6806_FAT_ERR_NOFS,
          "zero sectors per cluster never reaches the arithmetic");

    /* I/O failures must propagate, not read as an empty filesystem. */
    CHECK(sl6806_fat_mount(&fs, dead_read, NULL) == SL6806_FAT_ERR_IO,
          "a failing block reader is an I/O error");

    build_fat16();
    CHECK(sl6806_fat_mount(&fs, card_read, NULL) == SL6806_FAT_OK, "remount");
    fs.read = dead_read;
    CHECK(sl6806_fat_readdir(&fs, 0, 0, &e) == SL6806_FAT_ERR_IO,
          "and so is one that fails later, rather than END");
}

struct listed {
    char names[20][64];
    uint32_t clusters[20];
    unsigned n, stop_at;
};

static int collect(const char *name, const sl6806_fat_entry_t *e, void *ctx)
{
    struct listed *l = (struct listed *)ctx;

    if (l->n < 20u) {
        snprintf(l->names[l->n], sizeof(l->names[0]), "%s", name);
        l->clusters[l->n] = e->cluster;
    }
    l->n++;
    return l->stop_at && l->n == l->stop_at;
}

static void test_long_names(void)
{
    /* タイトル画面.png, and a name with a character outside the BMP. */
    static const uint16_t jp[] = { 0x30BF, 0x30A4, 0x30C8, 0x30EB, 0x753B, 0x9762,
                                   '.', 'p', 'n', 'g' };
    static const uint16_t astral[] = { 0xD83D, 0xDE00, '.', 't', 'x', 't' };
    uint16_t u[64];
    uint32_t chain[2];
    unsigned slot = 0, n;
    sl6806_fat_t fs;
    sl6806_fat_entry_t e;

    printf("long names\n");
    build_fat32();
    /* A directory in clusters 20 -> 21, so a name can straddle the two. */
    set_fat_entry(20, 21);
    set_fat_entry(21, 0x0FFFFFFF);
    chain[0] = cluster_lba(20);
    chain[1] = cluster_lba(21);

    put_long(chain, &slot, jp, 10, "TITLE~1 PNG", "TITLE~1 PNG", 0, 30, 1234);
    /* An orphan: its checksum belongs to another short name. */
    n = ascii16("Orphaned.txt", u);
    put_long(chain, &slot, u, n, "ORPHAN~1TXT", "SOMEONE ELS", 0, 31, 1);
    put_long(chain, &slot, astral, 6, "SMILE~1 TXT", "SMILE~1 TXT", 0, 32, 2);
    put_entry(chain[0], slot % 16u, "DELETED TXT", 0, 33, 3);
    sector(chain[0])[(slot % 16u) * 32u] = 0xE5;
    slot++;
    /* 31 units: three fragments, and they straddle the two clusters. */
    while (slot < 14u) {
        put_entry(chain[slot / 16u], slot % 16u, "PAD     BIN", 0, 0, 0);
        slot++;
    }
    n = ascii16("CharSet_hero_walking_long.png", u);
    put_long(chain, &slot, u, n, "CHARSE~1PNG", "CHARSE~1PNG", 0, 34, 77);
    /* Exactly 13 units: one fragment with no NUL. */
    n = ascii16("ExactlyThirt.", u);
    put_long(chain, &slot, u, n, "EXACTL~1   ", "EXACTL~1   ", 0, 35, 13);

    CHECK(sl6806_fat_mount(&fs, card_read, NULL) == SL6806_FAT_OK, "it mounts");
    CHECK(sl6806_fat_find(&fs, 20, "タイトル画面.png", &e) == SL6806_FAT_OK
          && e.cluster == 30u && e.size == 1234u, "a Japanese long name");
    CHECK(sl6806_fat_find(&fs, 20, "タイトル画面.PNG", &e) == SL6806_FAT_OK,
          "ASCII letters compare without case");
    CHECK(sl6806_fat_find(&fs, 20, "title~1.png", &e) == SL6806_FAT_OK
          && e.cluster == 30u, "the short name still finds it");
    CHECK(sl6806_fat_find(&fs, 20, "タイトル画面", &e) == SL6806_FAT_ERR_END,
          "a prefix is not a match");
    CHECK(sl6806_fat_find(&fs, 20, "Orphaned.txt", &e) == SL6806_FAT_ERR_END,
          "fragments with another entry's checksum are ignored");
    CHECK(sl6806_fat_find(&fs, 20, "orphan~1.txt", &e) == SL6806_FAT_OK
          && e.cluster == 31u, "but the short entry is still there");
    CHECK(sl6806_fat_find(&fs, 20, "\xF0\x9F\x98\x80.txt", &e) == SL6806_FAT_OK
          && e.cluster == 32u, "a surrogate pair");
    CHECK(sl6806_fat_find(&fs, 20, "deleted.txt", &e) == SL6806_FAT_ERR_END,
          "a deleted entry is not found");
    CHECK(sl6806_fat_find(&fs, 20, "charset_hero_walking_long.png", &e) == SL6806_FAT_OK
          && e.cluster == 34u && e.size == 77u, "a name across clusters");
    CHECK(sl6806_fat_find(&fs, 20, "ExactlyThirt.", &e) == SL6806_FAT_OK
          && e.cluster == 35u, "a 13-unit name with no terminator");
    CHECK(sl6806_fat_find(&fs, 20, "\xFF", &e) == SL6806_FAT_ERR_END,
          "malformed UTF-8 matches nothing");
    CHECK(sl6806_fat_find(&fs, 2, "last.txt", &e) == SL6806_FAT_OK && e.cluster == 10u,
          "an 8.3-only entry in the root");
    CHECK(sl6806_fat_readdir(&fs, 20, 0, &e) == SL6806_FAT_OK
          && strcmp(e.name, "TITLE~1.PNG") == 0, "readdir still gives short names");

    {
        struct listed l;

        memset(&l, 0, sizeof(l));
        CHECK(sl6806_fat_list(&fs, 20, collect, &l) == SL6806_FAT_OK, "list walks it all");
        CHECK(l.n == 12, "12 entries listed (5 named, 7 padding)");
        CHECK(strcmp(l.names[0], "タイトル画面.png") == 0 && l.clusters[0] == 30u,
              "the long name in UTF-8");
        CHECK(strcmp(l.names[1], "ORPHAN~1.TXT") == 0,
              "orphaned fragments give the 8.3 name");
        CHECK(strcmp(l.names[2], "\xF0\x9F\x98\x80.txt") == 0, "a surrogate pair in UTF-8");
        CHECK(strcmp(l.names[10], "CharSet_hero_walking_long.png") == 0
              && l.clusters[10] == 34u, "a name across clusters");
        CHECK(strcmp(l.names[11], "ExactlyThirt.") == 0, "a 13-unit name");

        memset(&l, 0, sizeof(l));
        l.stop_at = 2;
        CHECK(sl6806_fat_list(&fs, 20, collect, &l) == SL6806_FAT_OK && l.n == 2,
              "a callback can stop the walk");
    }
}

static void test_create(void)
{
    sl6806_fat_t fs;
    sl6806_fat_entry_t e;
    sl6806_fat_alloc_t a;
    static uint8_t data[1536], back[1536];
    unsigned i;
    int32_t n;

    printf("creating files\n");
    build_fat32();
    /* A used cluster in the way: the run must start after it. */
    set_fat_entry(5, 0x0FFFFFFF);
    for (i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 13u + 1u);

    CHECK(sl6806_fat_mount(&fs, card_read, NULL) == SL6806_FAT_OK, "it mounts");
    CHECK(sl6806_fat_alloc(&fs, 1500, &a) == SL6806_FAT_OK, "three clusters found");
    CHECK(a.count == 3u && a.first == 6u, "a run of 3 from cluster 6, past the used 5");
    CHECK(a.lba == img.data_lba + 4u, "its first sector");
    for (i = 0; i < 3u; i++)
        card_write(a.lba + i, data + i * 512u, NULL);

    writes = 0;
    CHECK(sl6806_fat_commit(&fs, card_write, NULL, 2, "wio_bitmaps.bin", &a) == SL6806_FAT_OK,
          "commit succeeds");
    CHECK(writes > 0, "it wrote");
    CHECK(sl6806_fat_find(&fs, 2, "wio_bitmaps.bin", &e) == SL6806_FAT_OK
          && e.cluster == 6u && e.size == 1500u, "the long name finds it");
    CHECK(strncmp(e.name, "WIOBIT~1.BIN", 12) == 0, "with an 8.3 alias");
    CHECK(sl6806_fat_next_cluster(&fs, 6) == 7 && sl6806_fat_next_cluster(&fs, 7) == 8
          && sl6806_fat_next_cluster(&fs, 8) == 0, "the chain is 6, 7, 8, end");
    {
        const uint8_t *f2 = sector(img.fat_lba + 1536u);
        CHECK(f2[6 * 4] == 7 && f2[7 * 4] == 8 && f2[8 * 4] == 0xFF && f2[8 * 4 + 3] == 0x0F,
              "the second FAT copy has the chain too");
    }
    n = sl6806_fat_read(&fs, e.cluster, 0, back, 1500);
    CHECK(n == 1500 && memcmp(back, data, 1500) == 0, "the data reads back");
    CHECK(sl6806_fat_find(&fs, 2, "last.txt", &e) == SL6806_FAT_OK && e.cluster == 10u,
          "the entries before it are untouched");

    CHECK(sl6806_fat_commit(&fs, card_write, NULL, 2, "WIO_BITMAPS.BIN", &a)
          == SL6806_FAT_ERR_EXISTS, "a taken name is refused");

    CHECK(sl6806_fat_alloc(&fs, 0, &a) == SL6806_FAT_OK && a.count == 0u, "an empty file");
    CHECK(sl6806_fat_commit(&fs, card_write, NULL, 2, "空.txt", &a) == SL6806_FAT_OK,
          "is committed with no chain");
    CHECK(sl6806_fat_find(&fs, 2, "空.txt", &e) == SL6806_FAT_OK && e.size == 0u
          && e.cluster == 0u, "and found");
    CHECK(sl6806_fat_commit(&fs, card_write, NULL, 2, "a/b", &a) == SL6806_FAT_ERR_NAME,
          "a slash is not a name");
}

static void test_replace(void)
{
    sl6806_fat_t fs;
    sl6806_fat_entry_t e;
    sl6806_fat_alloc_t a;
    static uint8_t data[1536 + 36], back[1536];
    unsigned i;

    printf("replacing files\n");
    build_fat32();
    CHECK(sl6806_fat_mount(&fs, card_read, NULL) == SL6806_FAT_OK, "it mounts");
    for (i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 7u + 3u);

    /* A name that is not there is created. */
    CHECK(sl6806_fat_alloc(&fs, 1000, &a) == SL6806_FAT_OK && a.count == 2u, "two clusters");
    card_write(a.lba, data, NULL);
    card_write(a.lba + 1u, data + 512, NULL);
    CHECK(sl6806_fat_replace(&fs, card_write, NULL, 2, "Save01.lsd", &a) == SL6806_FAT_OK,
          "a new name is created");
    CHECK(sl6806_fat_find(&fs, 2, "Save01.lsd", &e) == SL6806_FAT_OK && e.size == 1000u
          && e.cluster == a.first, "and found");
    {
        uint32_t old = e.cluster;

        /* Over it: a new chain, the entry switched, the old chain freed. */
        CHECK(sl6806_fat_alloc(&fs, 1500, &a) == SL6806_FAT_OK && a.count == 3u
              && a.first != old && a.first != old + 1u, "the new copy's clusters are free ones");
        for (i = 0; i < 3u; i++)
            card_write(a.lba + i, data + 36 + i * 512u, NULL);
        CHECK(sl6806_fat_replace(&fs, card_write, NULL, 2, "SAVE01.LSD", &a) == SL6806_FAT_OK,
              "replace succeeds, by either name");
        CHECK(sl6806_fat_find(&fs, 2, "Save01.lsd", &e) == SL6806_FAT_OK && e.size == 1500u
              && e.cluster == a.first, "the entry names the new chain");
        CHECK(sl6806_fat_read(&fs, e.cluster, 0, back, 1500) == 1500
              && memcmp(back, data + 36, 1500) == 0, "the new data reads back");
        CHECK(sl6806_fat_next_cluster(&fs, old) == 0 && sl6806_fat_next_cluster(&fs, old + 1u) == 0,
              "the old chain is free");
        {
            const uint8_t *f1 = sector(img.fat_lba), *f2 = sector(img.fat_lba + 1536u);
            CHECK(memcmp(f1 + old * 4, "\0\0\0\0\0\0\0\0", 8) == 0
                  && memcmp(f2 + old * 4, "\0\0\0\0\0\0\0\0", 8) == 0,
                  "in both FAT copies");
        }
        CHECK(sl6806_fat_alloc(&fs, 1000, &a) == SL6806_FAT_OK && a.first == old,
              "and found again by the next allocation");
    }
    CHECK(sl6806_fat_alloc(&fs, 0, &a) == SL6806_FAT_OK, "an empty copy");
    CHECK(sl6806_fat_replace(&fs, card_write, NULL, 2, "Save01.lsd", &a) == SL6806_FAT_OK
          && sl6806_fat_find(&fs, 2, "Save01.lsd", &e) == SL6806_FAT_OK && e.size == 0u
          && e.cluster == 0u, "replaces it with nothing");
}

int main(void)
{
    printf("test_fat\n");

    test_fat16();
    test_fat32();
    test_long_names();
    test_create();
    test_replace();
    test_refusals();

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
