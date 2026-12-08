/*
 * sl6806_fat.c - see sl6806_fat.h. Read-only FAT16/FAT32.
 *
 * Every multi-byte field in FAT is little-endian and unaligned, so they are
 * assembled byte by byte rather than cast. A struct overlay would be shorter
 * and would fault on a Cortex-M the first time a BPB field landed on an odd
 * offset.
 */

#include "sl6806_fat.h"

#include <string.h>

#define RD16(p, o) ((uint16_t)((p)[(o)] | ((uint16_t)(p)[(o) + 1] << 8)))
#define RD32(p, o) ((uint32_t)((p)[(o)] | ((uint32_t)(p)[(o) + 1] << 8) \
                             | ((uint32_t)(p)[(o) + 2] << 16)           \
                             | ((uint32_t)(p)[(o) + 3] << 24)))

/* One scratch sector. This layer is single-threaded and called from loop(),
 * and 512 bytes of BSS is cheaper than making every caller supply one. */
static uint8_t g_sector[SL6806_FAT_SECTOR];

static int fat_read(const sl6806_fat_t *fs, uint32_t lba, void *buf)
{
    int err = fs->read(lba, buf, fs->ctx);

    return err ? SL6806_FAT_ERR_IO : SL6806_FAT_OK;
}

/* ------------------------------------------------------------------ */
/* Mounting                                                            */
/* ------------------------------------------------------------------ */

/* Is this sector a FAT boot sector rather than a partition table? Both end in
 * 0x55AA, so the signature alone decides nothing. A boot sector opens with a
 * jump and carries a sector size of 512. */
static int looks_like_bpb(const uint8_t *s)
{
    if (!(s[0] == 0xEB || s[0] == 0xE9))
        return 0;
    if (RD16(s, 11) != SL6806_FAT_SECTOR)
        return 0;
    return s[13] != 0;                     /* sectors per cluster */
}

static int parse_bpb(sl6806_fat_t *fs, const uint8_t *s, uint32_t lba)
{
    uint32_t root_sectors, data_sectors, first_data;
    unsigned i;

    if (RD16(s, 11) != SL6806_FAT_SECTOR)
        return SL6806_FAT_ERR_PARAM;

    fs->part_lba            = lba;
    fs->sectors_per_cluster = s[13];
    fs->reserved_sectors    = RD16(s, 14);
    fs->num_fats            = s[16];
    fs->root_entries        = RD16(s, 17);

    fs->total_sectors = RD16(s, 19);
    if (fs->total_sectors == 0)
        fs->total_sectors = RD32(s, 32);

    fs->fat_sectors = RD16(s, 22);
    if (fs->fat_sectors == 0)
        fs->fat_sectors = RD32(s, 36);     /* FAT32's 32-bit count */

    if (fs->sectors_per_cluster == 0 || fs->num_fats == 0
        || fs->reserved_sectors == 0 || fs->fat_sectors == 0
        || fs->total_sectors == 0)
        return SL6806_FAT_ERR_PARAM;

    /* The root directory is a fixed region on FAT16 and a cluster chain on
     * FAT32, where root_entries is zero and this rounds to nothing. */
    root_sectors = ((uint32_t)fs->root_entries * 32u
                    + SL6806_FAT_SECTOR - 1u) / SL6806_FAT_SECTOR;

    first_data = fs->reserved_sectors
               + (uint32_t)fs->num_fats * fs->fat_sectors
               + root_sectors;
    if (first_data >= fs->total_sectors)
        return SL6806_FAT_ERR_PARAM;

    data_sectors = fs->total_sectors - first_data;
    fs->clusters = data_sectors / fs->sectors_per_cluster;

    /* The count of data clusters is what decides the FAT width - not the
     * string in the boot sector, which is a comment and is routinely wrong.
     * These are the specification's own thresholds. */
    if (fs->clusters < 4085u)
        return SL6806_FAT_ERR_FAT12;
    fs->type = (fs->clusters < 65525u) ? 16u : 32u;

    fs->fat_lba  = lba + fs->reserved_sectors;
    fs->root_lba = lba + first_data - root_sectors;
    fs->data_lba = lba + first_data;
    fs->root_cluster = (fs->type == 32u) ? RD32(s, 44) : 0u;
    fs->fsinfo = (fs->type == 32u) ? RD16(s, 48) : 0u;

    if (fs->type == 32u && fs->root_cluster < 2u)
        return SL6806_FAT_ERR_PARAM;

    /* The label lives at a different offset in each, and is space-padded. */
    {
        const uint8_t *lab = (fs->type == 32u) ? s + 71 : s + 43;

        for (i = 0; i < 11u; i++)
            fs->label[i] = (char)lab[i];
        fs->label[11] = 0;
        for (i = 11u; i-- > 0;) {
            if (fs->label[i] == ' ')
                fs->label[i] = 0;
            else
                break;
        }
    }
    return SL6806_FAT_OK;
}

int sl6806_fat_mount(sl6806_fat_t *fs, sl6806_fat_read_fn read, void *ctx)
{
    unsigned p;
    int err;

    if (!fs || !read)
        return SL6806_FAT_ERR_PARAM;

    fs->read = read;
    fs->ctx = ctx;

    err = fat_read(fs, 0, g_sector);
    if (err != SL6806_FAT_OK)
        return err;

    if (g_sector[510] != 0x55 || g_sector[511] != 0xAA)
        return SL6806_FAT_ERR_NOFS;

    if (looks_like_bpb(g_sector))
        return parse_bpb(fs, g_sector, 0);

    /* An MBR: four sixteen-byte entries at 446. Take the first one with a
     * non-zero size whose boot sector actually parses - a type byte is a
     * hint, and cards come formatted with all sorts of them. */
    for (p = 0; p < 4u; p++) {
        const uint8_t *e = g_sector + 446u + p * 16u;
        uint32_t start = RD32(e, 8);
        uint32_t count = RD32(e, 12);

        if (count == 0u || start == 0u)
            continue;

        err = fat_read(fs, start, g_sector);
        if (err != SL6806_FAT_OK)
            return err;
        if (g_sector[510] != 0x55 || g_sector[511] != 0xAA)
            continue;
        if (!looks_like_bpb(g_sector))
            continue;
        return parse_bpb(fs, g_sector, start);
    }
    return SL6806_FAT_ERR_NOFS;
}

uint32_t sl6806_fat_root(const sl6806_fat_t *fs)
{
    return (fs->type == 32u) ? fs->root_cluster : 0u;
}

/* ------------------------------------------------------------------ */
/* Cluster chains                                                      */
/* ------------------------------------------------------------------ */

int32_t sl6806_fat_next_cluster(const sl6806_fat_t *fs, uint32_t cluster)
{
    uint32_t per_sector, lba, next;
    unsigned off;
    int err;

    if (cluster < 2u || cluster >= fs->clusters + 2u)
        return 0;

    if (fs->type == 32u) {
        per_sector = SL6806_FAT_SECTOR / 4u;
        lba = fs->fat_lba + cluster / per_sector;
        off = (unsigned)(cluster % per_sector) * 4u;
    } else {
        per_sector = SL6806_FAT_SECTOR / 2u;
        lba = fs->fat_lba + cluster / per_sector;
        off = (unsigned)(cluster % per_sector) * 2u;
    }

    err = fat_read(fs, lba, g_sector);
    if (err != SL6806_FAT_OK)
        return err;

    if (fs->type == 32u)
        next = RD32(g_sector, off) & 0x0FFFFFFFu;   /* top four bits reserved */
    else
        next = RD16(g_sector, off);

    /* End-of-chain and bad-cluster markers are the top of the range. */
    if (fs->type == 32u ? (next >= 0x0FFFFFF8u) : (next >= 0xFFF8u))
        return 0;
    if (next < 2u || next >= fs->clusters + 2u)
        return 0;
    return (int32_t)next;
}

static uint32_t cluster_lba(const sl6806_fat_t *fs, uint32_t cluster)
{
    return fs->data_lba + (cluster - 2u) * fs->sectors_per_cluster;
}

/* ------------------------------------------------------------------ */
/* Directories                                                         */
/* ------------------------------------------------------------------ */

/* "NAME    EXT" -> "NAME.EXT". */
static void format_name(const uint8_t *raw, char *out)
{
    unsigned i, n = 0;

    for (i = 0; i < 8u && raw[i] != ' '; i++)
        out[n++] = (char)raw[i];
    if (raw[8] != ' ') {
        out[n++] = '.';
        for (i = 8u; i < 11u && raw[i] != ' '; i++)
            out[n++] = (char)raw[i];
    }
    out[n] = 0;
}

/* Calls `visit` with each raw 32-byte entry of a directory, in order, until it
 * returns non-zero (that value is returned) or the directory ends
 * (SL6806_FAT_ERR_END). The entry points into g_sector: it is valid only
 * during the call. */
typedef int (*dir_visit_fn)(const uint8_t *d, void *ctx);

/* The sector dir_walk's visitor is looking at: an entry `d` is at
 * g_walk_lba, offset d - g_sector. */
static uint32_t g_walk_lba;

static int dir_walk(const sl6806_fat_t *fs, uint32_t dir_cluster,
                    dir_visit_fn visit, void *ctx)
{
    uint32_t cluster = dir_cluster;
    uint32_t lba, limit;
    unsigned s, e;
    int err;

    /* FAT16's root is a flat run of sectors; everything else is a chain. */
    if (dir_cluster == 0u && fs->type == 16u) {
        lba = fs->root_lba;
        limit = ((uint32_t)fs->root_entries * 32u + SL6806_FAT_SECTOR - 1u)
                / SL6806_FAT_SECTOR;
    } else {
        if (cluster < 2u)
            return SL6806_FAT_ERR_PARAM;
        lba = cluster_lba(fs, cluster);
        limit = fs->sectors_per_cluster;
    }

    for (;;) {
        for (s = 0; s < limit; s++) {
            err = fat_read(fs, lba + s, g_sector);
            if (err != SL6806_FAT_OK)
                return err;
            g_walk_lba = lba + s;

            for (e = 0; e < SL6806_FAT_SECTOR / 32u; e++) {
                const uint8_t *d = g_sector + e * 32u;

                if (d[0] == 0x00)
                    return SL6806_FAT_ERR_END;   /* no entry ever follows */
                err = visit(d, ctx);
                if (err)
                    return err;
            }
        }

        /* Off the end of this cluster: follow the chain, if there is one. */
        if (dir_cluster == 0u && fs->type == 16u)
            return SL6806_FAT_ERR_END;

        {
            int32_t next = sl6806_fat_next_cluster(fs, cluster);

            if (next < 0)
                return (int)next;
            if (next == 0)
                return SL6806_FAT_ERR_END;
            cluster = (uint32_t)next;
            lba = cluster_lba(fs, cluster);
        }
    }
}

static void fill_entry(const uint8_t *d, sl6806_fat_entry_t *out)
{
    format_name(d, out->name);
    out->attr = d[11];
    out->size = RD32(d, 28);
    out->cluster = ((uint32_t)RD16(d, 20) << 16) | RD16(d, 26);
}

/* A file or directory, not a deleted slot, a long-name fragment or the label. */
static int is_entry(const uint8_t *d)
{
    return d[0] != 0xE5 && (d[11] & SL6806_FAT_ATTR_LFN) != SL6806_FAT_ATTR_LFN
        && !(d[11] & SL6806_FAT_ATTR_LABEL);
}

struct readdir_ctx {
    unsigned index, seen;
    sl6806_fat_entry_t *out;
};

static int readdir_visit(const uint8_t *d, void *p)
{
    struct readdir_ctx *c = (struct readdir_ctx *)p;

    if (!is_entry(d) || c->seen++ != c->index)
        return 0;
    fill_entry(d, c->out);
    return 1;
}

int sl6806_fat_readdir(const sl6806_fat_t *fs, uint32_t dir_cluster,
                       unsigned index, sl6806_fat_entry_t *out)
{
    struct readdir_ctx c;
    int err;

    if (!out)
        return SL6806_FAT_ERR_PARAM;
    c.index = index;
    c.seen = 0;
    c.out = out;
    err = dir_walk(fs, dir_cluster, readdir_visit, &c);
    return err == 1 ? SL6806_FAT_OK : err;
}

/* ------------------------------------------------------------------ */
/* Finding a name: long names                                          */
/* ------------------------------------------------------------------ */

/* A long name is up to 20 fragments of 13 UTF-16 units, stored last fragment
 * first, each carrying the checksum of the short entry they belong to. */
#define LFN_UNITS 260u

/* Called for each file or directory entry with its long name, or NULL when
 * it has none (or its fragments do not belong to it); non-zero stops the
 * walk and is returned. */
typedef int (*entry_fn)(const uint8_t *d, const uint16_t *lfn, void *ctx);

struct lfn_ctx {
    entry_fn fn;
    void *ctx;
    uint16_t lfn[LFN_UNITS + 1u];
    uint8_t expect;                    /* next ordinal wanted, 0 = none open */
    uint8_t sum;
    int valid;                         /* lfn holds a whole long name */
};

static uint8_t short_sum(const uint8_t *d)
{
    uint8_t sum = 0;
    unsigned i;

    for (i = 0; i < 11u; i++)
        sum = (uint8_t)(((sum & 1u) ? 0x80u : 0u) + (sum >> 1) + d[i]);
    return sum;
}

static uint32_t fold(uint32_t c)
{
    return (c >= 'a' && c <= 'z') ? c - 32u : c;
}

/* The next code point of UTF-8 `*s`, advancing it; 0xFFFFFFFF if malformed. */
static uint32_t utf8_next(const char **s)
{
    const uint8_t *p = (const uint8_t *)*s;
    uint32_t c = *p++;
    int more = c < 0x80u ? 0 : (c & 0xE0u) == 0xC0u ? 1
             : (c & 0xF0u) == 0xE0u ? 2 : (c & 0xF8u) == 0xF0u ? 3 : -1;

    if (more < 0)
        return 0xFFFFFFFFu;
    if (more)
        c &= 0x3Fu >> more;
    for (; more > 0; --more) {
        if ((*p & 0xC0u) != 0x80u)
            return 0xFFFFFFFFu;
        c = (c << 6) | (*p++ & 0x3Fu);
    }
    *s = (const char *)p;
    return c;
}

/* Does the UTF-8 `name` equal the UTF-16 `u` (NUL-terminated), ASCII letters
 * compared without case as FAT does? */
static int match_utf16(const char *name, const uint16_t *u)
{
    while (*name) {
        uint32_t a = utf8_next(&name), b = *u++;

        if (b >= 0xD800u && b < 0xDC00u && *u >= 0xDC00u && *u < 0xE000u)
            b = 0x10000u + ((b - 0xD800u) << 10) + (*u++ - 0xDC00u);
        if (b == 0 || fold(a) != fold(b))
            return 0;
    }
    return *u == 0;
}

static int match_short(const char *name, const uint8_t *d)
{
    char n83[13];
    unsigned i;

    format_name(d, n83);
    if (n83[0] == 0x05)
        n83[0] = (char)0xE5;           /* 0xE5 as a first byte is stored so */
    for (i = 0; n83[i]; i++)
        if (fold((uint8_t)name[i]) != fold((uint8_t)n83[i]))
            return 0;
    return name[i] == 0;
}

static int lfn_visit(const uint8_t *d, void *p)
{
    struct lfn_ctx *c = (struct lfn_ctx *)p;
    int r;

    if (d[0] == 0xE5) {
        c->expect = 0;
        c->valid = 0;
        return 0;
    }
    if ((d[11] & SL6806_FAT_ATTR_LFN) == SL6806_FAT_ATTR_LFN) {
        static const uint8_t at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
        unsigned ord = d[0] & 0x1Fu, i;

        c->valid = 0;
        if (d[0] & 0x40u) {            /* the last fragment comes first */
            if (ord == 0 || ord > LFN_UNITS / 13u) {
                c->expect = 0;
                return 0;
            }
            c->lfn[ord * 13u] = 0;
            c->sum = d[13];
        } else if (ord != c->expect || d[13] != c->sum) {
            c->expect = 0;             /* an orphan: ignore the chain */
            return 0;
        }
        for (i = 0; i < 13u; i++)
            c->lfn[(ord - 1u) * 13u + i] = RD16(d, at[i]);
        c->expect = (uint8_t)(ord - 1u);
        if (ord == 1u)
            c->valid = 1;
        return 0;
    }
    if (d[11] & SL6806_FAT_ATTR_LABEL) {
        c->expect = 0;
        c->valid = 0;
        return 0;
    }
    /* The name ends at its first NUL; padding after it is 0xFFFF. */
    r = c->fn(d, c->valid && c->sum == short_sum(d) ? c->lfn : 0, c->ctx);
    c->expect = 0;
    c->valid = 0;
    return r;
}

static int walk_long(const sl6806_fat_t *fs, uint32_t dir_cluster, entry_fn fn,
                     void *ctx)
{
    static struct lfn_ctx c;           /* 0.5 KiB: off the caller's stack */

    c.fn = fn;
    c.ctx = ctx;
    c.expect = 0;
    c.valid = 0;
    return dir_walk(fs, dir_cluster, lfn_visit, &c);
}

struct find_ctx {
    const char *name;
    sl6806_fat_entry_t *out;
};

static int find_entry(const uint8_t *d, const uint16_t *lfn, void *p)
{
    struct find_ctx *c = (struct find_ctx *)p;

    if (!((lfn && match_utf16(c->name, lfn)) || match_short(c->name, d)))
        return 0;
    fill_entry(d, c->out);
    return 1;
}

int sl6806_fat_find(const sl6806_fat_t *fs, uint32_t dir_cluster,
                    const char *name, sl6806_fat_entry_t *out)
{
    struct find_ctx c;
    int err;

    if (!name || !out)
        return SL6806_FAT_ERR_PARAM;
    c.name = name;
    c.out = out;
    err = walk_long(fs, dir_cluster, find_entry, &c);
    return err == 1 ? SL6806_FAT_OK : err;
}

struct list_ctx {
    sl6806_fat_list_fn fn;
    void *ctx;
    int stopped;
};

/* UTF-16 to UTF-8; an unpaired surrogate becomes '?'. */
static void utf16_to_utf8(const uint16_t *u, char *out, unsigned cap)
{
    unsigned n = 0;

    while (*u) {
        uint32_t c = *u++;

        if (c >= 0xD800u && c < 0xDC00u && *u >= 0xDC00u && *u < 0xE000u)
            c = 0x10000u + ((c - 0xD800u) << 10) + (*u++ - 0xDC00u);
        else if (c >= 0xD800u && c < 0xE000u)
            c = '?';
        if (c < 0x80u) {
            if (n + 1 >= cap) break;
            out[n++] = (char)c;
        } else if (c < 0x800u) {
            if (n + 2 >= cap) break;
            out[n++] = (char)(0xC0u | (c >> 6));
            out[n++] = (char)(0x80u | (c & 0x3Fu));
        } else if (c < 0x10000u) {
            if (n + 3 >= cap) break;
            out[n++] = (char)(0xE0u | (c >> 12));
            out[n++] = (char)(0x80u | ((c >> 6) & 0x3Fu));
            out[n++] = (char)(0x80u | (c & 0x3Fu));
        } else {
            if (n + 4 >= cap) break;
            out[n++] = (char)(0xF0u | (c >> 18));
            out[n++] = (char)(0x80u | ((c >> 12) & 0x3Fu));
            out[n++] = (char)(0x80u | ((c >> 6) & 0x3Fu));
            out[n++] = (char)(0x80u | (c & 0x3Fu));
        }
    }
    out[n] = 0;
}

static int list_entry(const uint8_t *d, const uint16_t *lfn, void *p)
{
    static char name[LFN_UNITS * 3u + 1u];
    struct list_ctx *c = (struct list_ctx *)p;
    sl6806_fat_entry_t e;

    fill_entry(d, &e);
    if (lfn)
        utf16_to_utf8(lfn, name, sizeof(name));
    else
        format_name(d, name);
    if (c->fn(name, &e, c->ctx)) {
        c->stopped = 1;
        return 1;
    }
    return 0;
}

int sl6806_fat_list(const sl6806_fat_t *fs, uint32_t dir_cluster,
                    sl6806_fat_list_fn fn, void *ctx)
{
    struct list_ctx c;
    int err;

    if (!fn)
        return SL6806_FAT_ERR_PARAM;
    c.fn = fn;
    c.ctx = ctx;
    c.stopped = 0;
    err = walk_long(fs, dir_cluster, list_entry, &c);
    return (err == SL6806_FAT_ERR_END || (err == 1 && c.stopped)) ? SL6806_FAT_OK : err;
}

/* ------------------------------------------------------------------ */
/* Files                                                               */
/* ------------------------------------------------------------------ */

int32_t sl6806_fat_read(const sl6806_fat_t *fs, uint32_t cluster,
                        uint32_t offset, void *buf, uint32_t len)
{
    uint8_t *dst = (uint8_t *)buf;
    uint32_t cluster_bytes, done = 0;
    int err;

    if (!buf || cluster < 2u)
        return SL6806_FAT_ERR_PARAM;

    cluster_bytes = (uint32_t)fs->sectors_per_cluster * SL6806_FAT_SECTOR;

    /* Walk the chain to the cluster the offset lands in. */
    while (offset >= cluster_bytes) {
        int32_t next = sl6806_fat_next_cluster(fs, cluster);

        if (next < 0)
            return next;
        if (next == 0)
            return 0;                        /* offset past the end */
        cluster = (uint32_t)next;
        offset -= cluster_bytes;
    }

    while (len > 0u) {
        uint32_t in_cluster = offset;
        uint32_t sector = in_cluster / SL6806_FAT_SECTOR;
        uint32_t in_sector = in_cluster % SL6806_FAT_SECTOR;
        uint32_t chunk = SL6806_FAT_SECTOR - in_sector;
        uint32_t i;

        if (chunk > len)
            chunk = len;

        err = fat_read(fs, cluster_lba(fs, cluster) + sector, g_sector);
        if (err != SL6806_FAT_OK)
            return err;

        for (i = 0; i < chunk; i++)
            dst[done + i] = g_sector[in_sector + i];

        done += chunk;
        len -= chunk;
        offset += chunk;

        if (len > 0u && offset >= cluster_bytes) {
            int32_t next = sl6806_fat_next_cluster(fs, cluster);

            if (next < 0)
                return next;
            if (next == 0)
                break;                       /* short read at end of chain */
            cluster = (uint32_t)next;
            offset = 0;
        }
    }
    return (int32_t)done;
}

/* ------------------------------------------------------------------ */
/* Writing                                                             */
/* ------------------------------------------------------------------ */

#define WR16(p, o, v) do { (p)[(o)] = (uint8_t)(v); (p)[(o) + 1] = (uint8_t)((v) >> 8); } while (0)
#define WR32(p, o, v) do { WR16(p, o, (v) & 0xFFFFu); WR16(p, (o) + 2, ((v) >> 16) & 0xFFFFu); } while (0)

/* The write side's own sector: dir_walk and the FAT reads use g_sector. */
static uint8_t w_sector[SL6806_FAT_SECTOR];

static uint32_t fat_entry_bytes(const sl6806_fat_t *fs)
{
    return fs->type == 32u ? 4u : 2u;
}

int sl6806_fat_alloc(const sl6806_fat_t *fs, uint32_t size, sl6806_fat_alloc_t *out)
{
    uint32_t cluster_bytes, need, per_sector, run = 0, start = 0, c, lba = 0xFFFFFFFFu;
    int err;

    if (!out)
        return SL6806_FAT_ERR_PARAM;
    cluster_bytes = (uint32_t)fs->sectors_per_cluster * SL6806_FAT_SECTOR;
    out->size = size;
    out->first = out->count = out->lba = 0;
    if (size == 0)
        return SL6806_FAT_OK;
    need = (uint32_t)(((uint64_t)size + cluster_bytes - 1u) / cluster_bytes);
    per_sector = SL6806_FAT_SECTOR / fat_entry_bytes(fs);

    for (c = 2; c < fs->clusters + 2u; c++) {
        uint32_t s = fs->fat_lba + c / per_sector;
        uint32_t off = (c % per_sector) * fat_entry_bytes(fs);
        uint32_t v;

        if (s != lba) {
            err = fat_read(fs, s, w_sector);
            if (err != SL6806_FAT_OK)
                return err;
            lba = s;
        }
        v = fs->type == 32u ? (RD32(w_sector, off) & 0x0FFFFFFFu) : RD16(w_sector, off);
        if (v != 0) {
            run = 0;
            continue;
        }
        if (run++ == 0)
            start = c;
        if (run == need) {
            out->first = start;
            out->count = need;
            out->lba = cluster_lba(fs, start);
            return SL6806_FAT_OK;
        }
    }
    return SL6806_FAT_ERR_FULL;
}

/* The chain first..first+count-1, in FAT copy `k`. */
static int write_chain(const sl6806_fat_t *fs, sl6806_fat_write_fn write, void *ctx,
                       unsigned k, const sl6806_fat_alloc_t *a)
{
    uint32_t per_sector = SL6806_FAT_SECTOR / fat_entry_bytes(fs);
    uint32_t base = fs->fat_lba + k * fs->fat_sectors;
    uint32_t c = a->first, last = a->first + a->count - 1u;
    int err;

    while (c <= last) {
        uint32_t s = c / per_sector;
        uint32_t end = (s + 1u) * per_sector;

        err = fat_read(fs, base + s, w_sector);
        if (err != SL6806_FAT_OK)
            return err;
        for (; c <= last && c < end; c++) {
            uint32_t off = (c % per_sector) * fat_entry_bytes(fs);
            uint32_t next = c == last ? (fs->type == 32u ? 0x0FFFFFFFu : 0xFFFFu) : c + 1u;

            if (fs->type == 32u)
                WR32(w_sector, off, (RD32(w_sector, off) & 0xF0000000u) | next);
            else
                WR16(w_sector, off, next);
        }
        if (write(base + s, w_sector, ctx))
            return SL6806_FAT_ERR_IO;
    }
    return SL6806_FAT_OK;
}

/* "BASE~N.EXT" as 11 space-padded bytes: the name's ASCII letters and digits,
 * upper-cased, six of the base and three of the extension after its last dot. */
static void short_alias(const char *name, unsigned n, uint8_t *out)
{
    const char *dot = 0, *p;
    unsigned i = 0, k;

    for (p = name; *p; p++)
        if (*p == '.')
            dot = p;
    memset(out, ' ', 11);
    for (p = name; *p && p != dot && i < 6u; p++) {
        char c = *p;

        if (c >= 'a' && c <= 'z')
            c = (char)(c - 32);
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            out[i++] = (uint8_t)c;
    }
    if (i == 0)
        out[i++] = '_';
    out[i++] = '~';
    out[i] = (uint8_t)('0' + n);
    if (dot)
        for (p = dot + 1, k = 8; *p && k < 11u; p++) {
            char c = *p;

            if (c >= 'a' && c <= 'z')
                c = (char)(c - 32);
            if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
                out[k++] = (uint8_t)c;
        }
}

/* Where a free run of directory slots is, sector by sector. */
#define MAX_SLOTS 21u                  /* 20 long-name fragments + the entry */

struct slot_ctx {
    unsigned need, run;
    uint32_t lba[MAX_SLOTS];
    uint16_t off[MAX_SLOTS];
};

static int find_slots(const sl6806_fat_t *fs, uint32_t dir_cluster, struct slot_ctx *c)
{
    uint32_t cluster = dir_cluster, lba, limit, s;
    unsigned e;
    int err;

    if (dir_cluster == 0u && fs->type == 16u) {
        lba = fs->root_lba;
        limit = ((uint32_t)fs->root_entries * 32u + SL6806_FAT_SECTOR - 1u) / SL6806_FAT_SECTOR;
    } else {
        lba = cluster_lba(fs, cluster);
        limit = fs->sectors_per_cluster;
    }
    c->run = 0;
    for (;;) {
        for (s = 0; s < limit; s++) {
            err = fat_read(fs, lba + s, w_sector);
            if (err != SL6806_FAT_OK)
                return err;
            for (e = 0; e < SL6806_FAT_SECTOR / 32u; e++) {
                uint8_t first = w_sector[e * 32u];

                if (first != 0x00 && first != 0xE5) {
                    c->run = 0;
                    continue;
                }
                c->lba[c->run] = lba + s;
                c->off[c->run] = (uint16_t)(e * 32u);
                if (++c->run == c->need)
                    return SL6806_FAT_OK;
            }
        }
        if (dir_cluster == 0u && fs->type == 16u)
            return SL6806_FAT_ERR_FULL;
        {
            int32_t next = sl6806_fat_next_cluster(fs, cluster);

            if (next < 0)
                return (int)next;
            if (next == 0)
                return SL6806_FAT_ERR_FULL;
            cluster = (uint32_t)next;
            lba = cluster_lba(fs, cluster);
        }
    }
}

static int put_slot(const sl6806_fat_t *fs, sl6806_fat_write_fn write, void *ctx,
                    uint32_t lba, unsigned off, const uint8_t *d)
{
    int err = fat_read(fs, lba, w_sector);

    if (err != SL6806_FAT_OK)
        return err;
    memcpy(w_sector + off, d, 32);
    return write(lba, w_sector, ctx) ? SL6806_FAT_ERR_IO : SL6806_FAT_OK;
}

/* FAT32 keeps a free-cluster count and a hint; after a write both are stale. */
static int mark_fsinfo_stale(const sl6806_fat_t *fs, sl6806_fat_write_fn write, void *ctx)
{
    if (fs->type == 32u && fs->fsinfo) {
        uint32_t lba = fs->part_lba + fs->fsinfo;
        int err = fat_read(fs, lba, w_sector);

        if (err != SL6806_FAT_OK)
            return err;
        if (RD32(w_sector, 0) == 0x41615252u && RD32(w_sector, 484) == 0x61417272u) {
            WR32(w_sector, 488, 0xFFFFFFFFu);
            WR32(w_sector, 492, 0xFFFFFFFFu);
            if (write(lba, w_sector, ctx))
                return SL6806_FAT_ERR_IO;
        }
    }
    return SL6806_FAT_OK;
}

int sl6806_fat_commit(const sl6806_fat_t *fs, sl6806_fat_write_fn write, void *ctx,
                      uint32_t dir_cluster, const char *name, const sl6806_fat_alloc_t *a)
{
    static const uint8_t at[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    static uint16_t u[LFN_UNITS + 1u];
    static struct slot_ctx slots;
    sl6806_fat_entry_t e;
    uint8_t alias[11], d[32], sum;
    unsigned n = 0, frags, i, k, try;
    const char *p = name;
    int err;

    if (!write || !name || !a || !*name)
        return SL6806_FAT_ERR_PARAM;

    /* The long name as UTF-16. */
    while (*p) {
        uint32_t c = utf8_next(&p);

        if (c == 0xFFFFFFFFu || c < 0x20u || c == '/' || c == '\\')
            return SL6806_FAT_ERR_NAME;
        if (c >= 0x10000u) {
            if (n + 2u > LFN_UNITS)
                return SL6806_FAT_ERR_NAME;
            u[n++] = (uint16_t)(0xD800u + ((c - 0x10000u) >> 10));
            u[n++] = (uint16_t)(0xDC00u + ((c - 0x10000u) & 0x3FFu));
        } else {
            if (n + 1u > LFN_UNITS)
                return SL6806_FAT_ERR_NAME;
            u[n++] = (uint16_t)c;
        }
    }
    u[n] = 0;

    err = sl6806_fat_find(fs, dir_cluster, name, &e);
    if (err == SL6806_FAT_OK)
        return SL6806_FAT_ERR_EXISTS;
    if (err != SL6806_FAT_ERR_END)
        return err;

    /* An 8.3 alias no entry has. */
    for (try = 1; ; try++) {
        char shown[13];

        if (try > 9u)
            return SL6806_FAT_ERR_EXISTS;
        short_alias(name, try, alias);
        format_name(alias, shown);
        err = sl6806_fat_find(fs, dir_cluster, shown, &e);
        if (err == SL6806_FAT_ERR_END)
            break;
        if (err != SL6806_FAT_OK)
            return err;
    }
    sum = short_sum(alias);

    frags = (n + 12u) / 13u;
    slots.need = frags + 1u;
    err = find_slots(fs, dir_cluster, &slots);
    if (err != SL6806_FAT_OK)
        return err;

    for (k = 0; a->count && k < fs->num_fats; k++) {
        err = write_chain(fs, write, ctx, k, a);
        if (err != SL6806_FAT_OK)
            return err;
    }

    /* Fragments last first, then the entry: until it is down there is no file. */
    for (i = 0; i < frags; i++) {
        unsigned ord = frags - i, j;

        memset(d, 0, sizeof(d));
        d[0] = (uint8_t)(ord | (i == 0 ? 0x40u : 0u));
        d[11] = SL6806_FAT_ATTR_LFN;
        d[13] = sum;
        for (j = 0; j < 13u; j++) {
            unsigned idx = (ord - 1u) * 13u + j;
            uint16_t v = idx < n ? u[idx] : idx == n ? 0u : 0xFFFFu;

            WR16(d, at[j], v);
        }
        err = put_slot(fs, write, ctx, slots.lba[i], slots.off[i], d);
        if (err != SL6806_FAT_OK)
            return err;
    }
    memset(d, 0, sizeof(d));
    memcpy(d, alias, 11);
    d[11] = 0x20;                      /* archive */
    WR16(d, 16, 0x2821u);              /* created 2000-01-01: there is no clock */
    WR16(d, 18, 0x2821u);
    WR16(d, 24, 0x2821u);
    WR16(d, 20, (a->first >> 16) & 0xFFFFu);
    WR16(d, 26, a->first & 0xFFFFu);
    WR32(d, 28, a->size);
    err = put_slot(fs, write, ctx, slots.lba[frags], slots.off[frags], d);
    if (err != SL6806_FAT_OK)
        return err;

    return mark_fsinfo_stale(fs, write, ctx);
}

/* ------------------------------------------------------------------ */
/* Replacing                                                           */
/* ------------------------------------------------------------------ */

struct place_ctx {
    const char *name;
    uint32_t lba, cluster;
    unsigned off;
    uint8_t attr;
};

static int place_entry(const uint8_t *d, const uint16_t *lfn, void *p)
{
    struct place_ctx *c = (struct place_ctx *)p;

    if (!((lfn && match_utf16(c->name, lfn)) || match_short(c->name, d)))
        return 0;
    c->lba = g_walk_lba;
    c->off = (unsigned)(d - g_sector);
    c->attr = d[11];
    c->cluster = ((uint32_t)RD16(d, 20) << 16) | RD16(d, 26);
    return 1;
}

/* Marks the chain from `cluster` free in every FAT copy. */
static int free_chain(const sl6806_fat_t *fs, sl6806_fat_write_fn write, void *ctx,
                      uint32_t cluster)
{
    uint32_t per_sector = SL6806_FAT_SECTOR / fat_entry_bytes(fs);
    uint32_t n = 0;

    while (cluster >= 2u && cluster < fs->clusters + 2u) {
        int32_t next = sl6806_fat_next_cluster(fs, cluster);
        unsigned k;

        if (next < 0)
            return (int)next;
        for (k = 0; k < fs->num_fats; k++) {
            uint32_t lba = fs->fat_lba + k * fs->fat_sectors + cluster / per_sector;
            uint32_t off = (cluster % per_sector) * fat_entry_bytes(fs);
            int err = fat_read(fs, lba, w_sector);

            if (err != SL6806_FAT_OK)
                return err;
            if (fs->type == 32u)
                WR32(w_sector, off, RD32(w_sector, off) & 0xF0000000u);
            else
                WR16(w_sector, off, 0u);
            if (write(lba, w_sector, ctx))
                return SL6806_FAT_ERR_IO;
        }
        if (++n > fs->clusters)
            return SL6806_FAT_ERR_PARAM;   /* a loop in the chain */
        cluster = (uint32_t)next;
    }
    return SL6806_FAT_OK;
}

int sl6806_fat_replace(const sl6806_fat_t *fs, sl6806_fat_write_fn write, void *ctx,
                       uint32_t dir_cluster, const char *name, const sl6806_fat_alloc_t *a)
{
    struct place_ctx c;
    unsigned k;
    int err;

    if (!write || !name || !a || !*name)
        return SL6806_FAT_ERR_PARAM;
    c.name = name;
    err = walk_long(fs, dir_cluster, place_entry, &c);
    if (err == SL6806_FAT_ERR_END)
        return sl6806_fat_commit(fs, write, ctx, dir_cluster, name, a);
    if (err != 1)
        return err;
    if (c.attr & (SL6806_FAT_ATTR_DIR | SL6806_FAT_ATTR_READONLY |
                  SL6806_FAT_ATTR_LABEL))
        return SL6806_FAT_ERR_EXISTS;

    for (k = 0; a->count && k < fs->num_fats; k++) {
        err = write_chain(fs, write, ctx, k, a);
        if (err != SL6806_FAT_OK)
            return err;
    }

    /* The switch: one sector names the new chain instead of the old. */
    err = fat_read(fs, c.lba, w_sector);
    if (err != SL6806_FAT_OK)
        return err;
    WR16(w_sector, c.off + 20u, (a->first >> 16) & 0xFFFFu);
    WR16(w_sector, c.off + 26u, a->first & 0xFFFFu);
    WR32(w_sector, c.off + 28u, a->size);
    w_sector[c.off + 11u] |= 0x20u;    /* archive: changed since a backup */
    if (write(c.lba, w_sector, ctx))
        return SL6806_FAT_ERR_IO;

    err = free_chain(fs, write, ctx, c.cluster);
    if (err != SL6806_FAT_OK)
        return err;
    return mark_fsinfo_stale(fs, write, ctx);
}
