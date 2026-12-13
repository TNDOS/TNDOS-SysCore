/* ============================================================================
 * blk -- block device layer
 *
 * **This layer exists for one reason**: to stop the file system depending on
 * firmware. Before it, the VFS went through the firmware SimpleFileSystem --
 * which vanishes with ExitBootServices. Drivers could already read sectors;
 * they just had nowhere to hand that ability over. This is that place.
 *
 * **Drivers only read sectors. The file system only sees sectors.** Neither
 * knows what the other is; swapping either leaves the other untouched.
 *
 * ---- partitions are block devices too (2026-11-01) ----------------------
 *
 * A partition is a *window* onto a parent device. Making it a block device in
 * its own right means the file system never has to know what a partition table
 * is: it just mounts block devices in order, and the ones that turn out to hold
 * a FAT volume mount.
 *
 * That split matters because it puts each job where it belongs:
 *   NVME.TNX / AHCI.TNX   ->  'I found a disk'          (blk_register)
 *   DP.TNX                ->  'this disk has partitions' (blk_add_partition)
 *   fat.c                 ->  'this block device is FAT' (mount)
 *
 * Before this, fat.c carried MBR and GPT parsing itself -- a file system that
 * had to understand partition tables. That is the kind of mixing that makes
 * one bug look like it lives in three places.
 * ==========================================================================*/
#include "tnd.h"

static const TND_BLOCK *gBlk[TND_MAX_BLK];
static int gBlkCount;

/* Partition descriptors live here; a partition is registered as a block device
 * whose Read/Write forwards to its parent with an offset added. */
typedef struct {
    int      used;
    int      parent;          /* index of the parent block device */
    UINT64   lba;             /* start, relative to the parent */
    UINT64   sectors;
    char     name[TND_NAME_MAX];
    TND_BLOCK desc;
} BLK_PART;

static BLK_PART gParts[TND_MAX_BLK];
static int      gPartOfBlk[TND_MAX_BLK];   /* block index -> gParts slot, or -1 */

static int blk_init(void) {
    int i;
    gBlkCount = 0;
    for (i = 0; i < TND_MAX_BLK; i++) { gParts[i].used = 0; gPartOfBlk[i] = -1; }
    return 1;
}

const TND_MODULE_DEF gModBlk = { "blk", "block devices (disks and partitions)", blk_init };

/* **The kernel is about to call Read/Write on block device #idx.** A driver
 * reads this via tnd_api()->blk_ctx() to find which of its controllers is
 * being addressed -- Read's signature has nowhere to put that. */
static int gCurBlk = 0;
int blk_cur_ctx(void) { return gCurBlk; }

const TND_BLOCK *blk_at(int i) { return (i >= 0 && i < gBlkCount) ? gBlk[i] : 0; }

/* Is this block device a partition (as opposed to a whole disk)?
 *
 * The file system needs this to mount the RIGHT thing. A disk that has a
 * partition table should not be mounted as if it were a volume -- only its
 * partitions should. Without this distinction both get mounted, and the
 * same file system shows up under two drive letters. */
int blk_is_partition(int i) {
    return (i >= 0 && i < TND_MAX_BLK && gPartOfBlk[i] >= 0) ? 1 : 0;
}
int blk_count(void) { return gBlkCount; }

/* ============================================================================
 * **TND_STORAGE -> TND_BLOCK 的适配。**
 *
 * 驱动只交 Read/Write/Sectors，剩下的（名字查重、只读、容量未知、越界检查）
 * 都在这里做一次 —— 不让每个驱动重写一遍，也不让它们各造一套错误码。
 * ==========================================================================*/
static TND_BLOCK     gStBlk[TND_MAX_BLK];
static const TND_STORAGE *gStSrc[TND_MAX_BLK];

static TND_ABI int st_read(void *ctx, UINT64 lba, UINT32 count, void *buf) {
    const TND_STORAGE *s = ctx;
    if (!s || !s->Read) return -4;
    return s->Read(s->Ctx, lba, count, buf);
}

static TND_ABI int st_write(void *ctx, UINT64 lba, UINT32 count, const void *buf) {
    const TND_STORAGE *s = ctx;
    if (!s || !s->Write) return -4;
    return s->Write(s->Ctx, lba, count, buf);
}

int blk_register_storage(const struct TND_STORAGE *st) {
    static int used;
    int slot, rc;

    if (!st || !st->Name || !st->Read) return -1;
    if (st->SectorSize != 512) return -1;
    if (used >= TND_MAX_BLK) return -2;

    slot = used;
    gStSrc[slot] = st;
    gStBlk[slot].StructSize = sizeof(TND_BLOCK);
    gStBlk[slot].Name       = st->Name;
    gStBlk[slot].SectorSize = 512;
    gStBlk[slot].Sectors    = st->Sectors;
    gStBlk[slot].Ctx        = (void *)st;
    gStBlk[slot].ReadCtx    = st_read;
    gStBlk[slot].WriteCtx   = st->Write ? st_write : 0;
    gStBlk[slot].Read       = 0;
    gStBlk[slot].Write      = 0;

    rc = blk_register(&gStBlk[slot]);
    if (rc == 0) used++;
    return rc;
}

int blk_register(const TND_BLOCK *b) {
    int i;
    if (!b || (!b->Read && !b->ReadCtx)) return -1;
    /* Sector size is 512 and nothing else. Quietly scaling by something
     * else reads the wrong place, and that is much harder to find than a
     * refusal. */
    if (b->SectorSize != 512) return -1;
    if (gBlkCount >= TND_MAX_BLK) return -2;
    for (i = 0; i < gBlkCount; i++)
        if (gBlk[i]->Name && b->Name && t_stricmp(gBlk[i]->Name, b->Name) == 0) return -3;

    gBlk[gBlkCount++] = b;
    log_puts("[log] blk: registered "); log_puts(b->Name ? b->Name : "?");
    log_puts("  sectors="); log_u64(b->Sectors); log_puts("\r\n");
    return 0;
}

/* ---- partitions ----------------------------------------------------------
 *
 * Check the caller is sane, then remember the window. The descriptor's
 * Reserved field carries the gParts slot so Read/Write can find it again.
 * -------------------------------------------------------------------------*/
static int part_slot(void) {
    int i;
    for (i = 0; i < TND_MAX_BLK; i++) if (!gParts[i].used) return i;
    return -1;
}

/* **分区读写也带着自己的槽号。**
 *
 * 原来这里靠 blk_cur_ctx()（那个全局）反查「我是哪个分区」。新路径不设那个全局，
 * 于是它拿到的是**上一个**设备的槽 —— 实测：第二块盘的分区报告了第一块盘的
 * 扇区数（63488 而不是 30720），而且不报错。
 *
 * ctx 就是 gParts 的下标，注册时已经知道，不需要反查。 */
static TND_ABI int part_read_ctx(void *ctx, UINT64 lba, UINT32 count, void *buf) {
    int slot = (int)(tnd_size)ctx;
    if (slot < 0 || slot >= TND_MAX_BLK || !gParts[slot].used) return -1;
    return blk_read(gParts[slot].parent, gParts[slot].lba + lba, count, buf);
}

static TND_ABI int part_write_ctx(void *ctx, UINT64 lba, UINT32 count, const void *buf) {
    int slot = (int)(tnd_size)ctx;
    if (slot < 0 || slot >= TND_MAX_BLK || !gParts[slot].used) return -1;
    return blk_write(gParts[slot].parent, gParts[slot].lba + lba, count, buf);
}

/* Register one partition of `parent`. Returns the new block index, or <0.
 * A disk with a partition table contributes its partitions, not itself --
 * the file system should never try to mount the raw table. */
int blk_add_partition(int parent, UINT64 lba, UINT64 sectors, const char *name) {
    int slot, rc, i;
    BLK_PART *p;

    if (parent < 0 || parent >= gBlkCount) return -1;
    if (!sectors) return -1;
    slot = part_slot();
    if (slot < 0) return -2;
    if (gBlkCount >= TND_MAX_BLK) return -2;

    p = &gParts[slot];
    p->used    = 1;
    p->parent  = parent;
    p->lba     = lba;
    p->sectors = sectors;
    for (i = 0; i < (int)sizeof(p->name) - 1 && name && name[i]; i++) p->name[i] = name[i];
    p->name[i] = 0;

    p->desc.StructSize = sizeof(TND_BLOCK);
    p->desc.Name       = p->name;
    p->desc.SectorSize = 512;
    p->desc.Reserved   = (tnd_u32)slot;
    p->desc.Sectors    = sectors;
    /* **分区也自带上下文。** ctx 就是这个槽号，读写不再反查全局。 */
    p->desc.Ctx        = (void *)(tnd_size)slot;
    p->desc.ReadCtx    = part_read_ctx;
    p->desc.WriteCtx   = part_write_ctx;


    rc = blk_register(&p->desc);
    if (rc != 0) { p->used = 0; return rc - 10; }

    gPartOfBlk[gBlkCount - 1] = slot;
    return gBlkCount - 1;
}

/* ---- I/O -----------------------------------------------------------------
 *
 * Bounds are checked here, before the driver sees the request: an out-of-range
 * read is a caller bug, and letting it through means the driver reads whatever
 * happens to be there and returns garbage that looks like success. */
int blk_write(int idx, UINT64 lba, UINT32 count, const void *buf) {
    const TND_BLOCK *b = blk_at(idx);

    if (!b || !buf || !count) return -1;
    if (b->Sectors && lba + (UINT64)count > b->Sectors) return -2;

    /* **写也必须走上下文那条路。**
     *
     * 这里原来还是 v2.8 的写法：`if (!b->Write) return -4` 然后调 b->Write。
     * 而 v2.14 之后驱动的 Write 是 NULL（只有 WriteCtx），于是**每一块盘都成了
     * 只读** —— 读正常、写一律 -4，屏幕上只说「WRITE PATH FAILED」。
     *
     * 这个 bug 的教训：**读写两条路必须一起改**。改了一条、另一条没生效，
     * 症状是「能读不能写」，而驱动本身完全正常。 */
    if (!b->WriteCtx) return -4;        /* 真的只读设备 */
    return b->WriteCtx(b->Ctx, lba, count, buf) == 0 ? 0 : -3;
}

int blk_read(int idx, UINT64 lba, UINT32 count, void *buf) {
    const TND_BLOCK *b = blk_at(idx);
    if (!b || !buf || !count) return -1;
    if (b->Sectors && lba + (UINT64)count > b->Sectors) return -2;
    /* **带上下文的优先。** 那种驱动不需要问「我是谁」，也更不可能串台。 */
    if (b->ReadCtx) return b->ReadCtx(b->Ctx, lba, count, buf) == 0 ? 0 : -3;
    /* **没有 Ctx 的驱动已经不接受了**（blk_register 会拒），这里是保险。 */
    return -5;
}
