/* ============================================================================
 * fat —— 文件系统层（**自己写的 FAT12/16/32 驱动**）
 *
 * 历史：原来是自写的 FAT16 读取器 -> 换成 FatFs R0.16 -> 现在又换回自己写。
 *
 * 为什么放弃 FatFs：用内存快照对比发现，一个 27 KB 的 TNX 程序从盘上读进来之后，
 * 缓冲区里的内容和磁盘上的文件对不上。而加载器自己的 src == dst（所有采样点一致），
 * 说明拷贝没问题 —— 错的是 fat_read_alloc 交出来的数据。
 * 小程序 6~7 KB 正常，大程序必崩：这就是「第 N 个程序之后才崩」「MORE 打不开文件」
 * 的总根源。
 *
 * 与其在一个第三方移植层里找，不如自己写 —— 这一层本来就只需要扇区读写。
 *
 * 支持 FAT12 / FAT16 / FAT32。目录项只解析 8.3 短名；LFN 项跳过不显示。
 * **对外接口保持原样**，上层（shell / vfs / api / conf / tnx）一行不用改。
 * ==========================================================================*/
#include "tnd.h"

/* ------------------------------------------------------------------ 盘上结构 */
typedef struct {
    UINT8  Name[11];
    UINT8  Attr;
    UINT8  NtRes;
    UINT8  CrtTenth;
    UINT16 CrtTime, CrtDate, LstAccDate;
    UINT16 FstClusHI;
    UINT16 WrtTime, WrtDate;
    UINT16 FstClusLO;
    UINT32 FileSize;
} __attribute__((packed)) FAT_DIRENT;      /* 恰好 32 字节 */

#define ATTR_RO      0x01u
#define ATTR_HIDDEN  0x02u
#define ATTR_SYSTEM  0x04u
#define ATTR_VOLUME  0x08u
#define ATTR_DIR     0x10u
#define ATTR_ARCH    0x20u
#define ATTR_LFN     0x0Fu

#define DIRENT_FREE  0xE5u
#define DIRENT_END   0x00u

/* ------------------------------------------------------------------ 卷状态
 *
 * **多卷是怎么做的：换入换出，不是把卷号塞进每个函数。**
 *
 * 一开始想的是「每个 FAT 函数多一个卷号入参」—— 那是一千行的机械改动，
 * 而且改完每个调用点都要传对，错一个就是跨卷写坏数据。
 *
 * 实际上 DOS 是单任务的：**同一时刻只有一个活动卷**。所以只需要一张卷表
 * 加一份「当前卷」的副本：切盘符时把副本存回表里、把目标卷换进来。
 * 下面这一千行一行都不用改 —— 它们看到的永远是「当前卷」。
 *
 * 代价：所有卷共用静态缓存（`gSec`、`gFreeValid`、`gLfn`），换卷时必须清。
 * 换来的是「改错的可能性 ≈ 0」，值。 */
#define TND_MAX_VOL 8

typedef struct {
    int     ok;
    int     blk;
    UINT64  base;
    UINT32  bps, spc, rsvd, nfats;
    UINT32  rootEnts;
    UINT32  totalSec, fatSec, rootSec;
    UINT32  rootClus;
    UINT64  fatLba, rootLba, dataLba;
    UINT32  nClusters;
    int     type;
    char    label[12];          /* 卷标，没挂载时是空串 */
} FAT_VOL;

static FAT_VOL gVols[TND_MAX_VOL];   /* 所有已挂载的卷 */
static int     gVolCount = 0;
static int     gCur = -1;            /* 当前卷在 gVols 里的下标 */
static int     gMountedBlk = -1;     /* 上次扫卷时块设备有几块 —— 数量变了才重扫 */
static FAT_VOL gV;                   /* **当前卷的副本** —— 下面所有代码用它 */

static int gMounted = 0;

static int fat_init(void) { gMounted = 0; gVolCount = 0; gCur = -1; gV.ok = 0; return 1; }

const TND_MODULE_DEF gModFat = { "fat", "native FAT12/16/32 over blk", fat_init };

int fat_ready(void) { return gMounted; }

static void vol_reset_caches(void);   /* 定义在下面 —— 它要碰 gFreeValid / gLfn */

int fat_vol_count(void) { return gVolCount; }

const char *fat_vol_label(int idx) {
    if (idx < 0 || idx >= gVolCount) return "";
    return gVols[idx].label[0] ? gVols[idx].label : "(no label)";
}

/* 切到第 idx 个卷（0 起）。成功返回 1。 */
int fat_use(int idx) {
    if (idx < 0 || idx >= gVolCount) return 0;
    /* **不许因为「已经是这个卷」就早退。**
     *
     * 原来这里有 `if (gCur == idx) return 1;` —— 它假设「gCur 等于 idx 就意味着
     * gV 已经是 gVols[idx] 的内容」。多卷之后这个假设不成立：
     *
     *   fat_mount_any 检出启动卷后**交换了 gVols[0] 和 gVols[boot]**，
     *   而 gV 还是交换前的副本 —— 此时 gCur 若恰好是 0，早退就会让 gV
     *   停在交换前的内容上。
     *
     * 症状：C: 的 dir 报 cannot open directory，而日志里 gCur=0、
     * gV.blk=1、gV.nClusters 是另一块盘的值 —— 对不上。
     *
     * 换入只是一次结构体拷贝，不值钱；不早退，错不了。 */

    if (gCur >= 0 && gCur < gVolCount) gVols[gCur] = gV;   /* 换出 */

    gV     = gVols[idx];                                  /* 换入 */
    gCur   = idx;
    gMounted = 1;

    /* **静态缓存必须清。** 它们记的是上一个卷的东西：
     *   gFreeValid  可用簇计数
     *   gLfn        LFN 拼接缓冲
     * 不清的话，切到 D: 之后 dir 的第一行可能还带着 C: 的长名字。 */
    vol_reset_caches();
    return 1;
}

/* ------------------------------------------------------------------ 小工具 */
static UINT16 rd16(const UINT8 *p) { return (UINT16)(p[0] | (p[1] << 8)); }
static UINT32 rd32(const UINT8 *p) {
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}
static UINT64 rd64(const UINT8 *p) { return (UINT64)rd32(p) | ((UINT64)rd32(p + 4) << 32); }
static void wr16(UINT8 *p, UINT16 v) { p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8); }
static void wr32(UINT8 *p, UINT32 v) {
    p[0] = (UINT8)v; p[1] = (UINT8)(v >> 8); p[2] = (UINT8)(v >> 16); p[3] = (UINT8)(v >> 24);
}
static int eq16(const UINT8 *a, const UINT8 *b) {
    int i; for (i = 0; i < 16; i++) if (a[i] != b[i]) return 0; return 1;
}

/* 扇区缓冲：这一层不做并发，静态一个够用，省掉每次 kmalloc */
static UINT8 gSec[512] __attribute__((aligned(16)));

/* **blk 那一层的约定是"成功返回 0"，这一层内部统一用"成功返回 1"。**
 * 只在这里转一次，别让两种约定在文件里混着走 —— 混着走就会写出
 * `if (!blk_read(...)) return 0;` 这种"一成功就判失败"的代码。 */
static int sec_read(UINT64 relLba, void *buf) {
    if (!gV.ok) return 0;
    return blk_read(gV.blk, gV.base + relLba, 1, buf) == 0;
}
static int sec_write(UINT64 relLba, const void *buf) {
    if (!gV.ok) return 0;
    return blk_write(gV.blk, gV.base + relLba, 1, buf) == 0;
}

static UINT64 cl_to_lba(UINT32 cl) {
    return gV.dataLba + (UINT64)(cl - 2) * gV.spc;
}
static int cl_valid(UINT32 cl) {
    return cl >= 2 && cl < (2u + gV.nClusters);
}

/* ------------------------------------------------------------ FAT 表项 */
/* FAT12 是 12 位紧密打包的：两个表项占 3 字节，且**可能跨扇区边界**。
 * 这里不假设对齐，按字节偏移逐字节取，跨扇区就再读一个扇区。 */
static int fat_get(UINT32 cl, UINT32 *out) {
    UINT32 off, lba;

    if (!gV.ok || !out) return -1;

    if (gV.type == 12)      off = cl + (cl >> 1);
    else if (gV.type == 16) off = cl * 2u;
    else                    off = cl * 4u;

    lba = (UINT32)(gV.fatLba + (off / gV.bps));
    if (!sec_read(lba, gSec)) return -1;

    if (gV.type == 32) { *out = rd32(gSec + (off % gV.bps)) & 0x0FFFFFFFu; return 0; }
    if (gV.type == 16) { *out = rd16(gSec + (off % gV.bps)); return 0; }

    {
        UINT32 insec = off % gV.bps;
        UINT8  b[3];
        UINT32 i;
        for (i = 0; i < 3; i++) {
            UINT32 o = insec + i;
            if (o >= gV.bps) {
                if (!sec_read(lba + 1, gSec)) return -1;
                insec = 0;
                b[i] = gSec[0];
                continue;
            }
            b[i] = gSec[o];
        }
        {
            UINT32 v = (UINT32)b[0] | ((UINT32)b[1] << 8) | ((UINT32)b[2] << 16);
            *out = (cl & 1u) ? (v >> 4) : (v & 0x0FFFu);
        }
    }
    return 0;
}

static int fat_is_eoc(UINT32 v) {
    if (gV.type == 12) return v >= 0x0FF8u;
    if (gV.type == 16) return v >= 0xFFF8u;
    return v >= 0x0FFFFFF8u;
}

/* ------------------------------------------------------------ 名字转换 */
static void name_from_dirent(const FAT_DIRENT *e, char *out, UINTN cap) {
    UINTN j = 0;
    int   i;
    for (i = 0; i < 8 && j + 1 < cap; i++) {
        if (e->Name[i] == ' ') break;
        out[j++] = (char)e->Name[i];
    }
    if (e->Name[8] != ' ' && j + 1 < cap) {
        out[j++] = '.';
        for (i = 8; i < 11 && j + 1 < cap; i++) {
            if (e->Name[i] == ' ') break;
            out[j++] = (char)e->Name[i];
        }
    }
    out[j] = 0;
}

static void name_to_dirent(const char *name, UINT8 out[11]) {
    int i = 0, j;
    for (j = 0; j < 11; j++) out[j] = ' ';
    j = 0;
    while (name[i] && name[i] != '.' && j < 8) {
        char c = name[i++];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        out[j++] = (UINT8)c;
    }
    while (name[i] && name[i] != '.') i++;
    if (name[i] == '.') {
        i++;
        for (j = 8; j < 11 && name[i]; j++, i++) {
            char c = name[i];
            if (c >= 'a' && c <= 'z') c = (char)(c - 32);
            out[j] = (UINT8)c;
        }
    }
}

static int name_eq(const FAT_DIRENT *e, const char *name) {
    UINT8 want[11];
    int i;
    name_to_dirent(name, want);
    for (i = 0; i < 11; i++) if (e->Name[i] != want[i]) return 0;
    return 1;
}

static UINT32 dirent_cluster(const FAT_DIRENT *e) {
    return ((UINT32)e->FstClusHI << 16) | (UINT32)e->FstClusLO;
}
/* 解析 BPB，结果写进 *out。成功返回 1。
 *
 * **这个版本不碰任何全局 —— 多卷能成立的关键就在这里。**
 *
 * 原来的 parse_bpb 直接写 gV，而 gV 同时是「当前卷」。于是「探测一块盘」
 * 和「成为当前卷」被绑成一件事：挂第二块盘时会顺手换掉当前卷，上层的
 * dir 就报 cannot open directory，抢救过几次，最后还是一次 #GP。
 *
 * 现在类型层面就分开了：这个函数只认 *out，谁想成为当前卷必须走 fat_use()。 */
static int parse_bpb_into(int blkIdx, UINT64 base, FAT_VOL *out) {
    UINT8  bpb[512];
    UINT32 fatSz16, fatSz32, totalSec16, totalSec32;
    UINT32 rootSec, dataSec, clusters;
    int    k;

    if (!out) return 0;
    for (k = 0; k < (int)sizeof(*out); k++) ((UINT8 *)out)[k] = 0;

    if (blk_read(blkIdx, base, 1, bpb) != 0) { log_kv("fat.bpb", "read failed"); return 0; }
    if (bpb[510] != 0x55 || bpb[511] != 0xAA) { log_kv("fat.bpb", "no 55AA signature"); return 0; }

    /* 卷标：BPB 偏移 43 的 11 字节（BS_VolLab）。 */
    for (k = 0; k < 11 && bpb[43 + k] != 0 && bpb[43 + k] != ' '; k++)
        out->label[k] = (char)bpb[43 + k];
    out->label[k] = 0;

    out->bps      = rd16(bpb + 11);
    out->spc      = bpb[13];
    out->rsvd     = rd16(bpb + 14);
    out->nfats    = bpb[16];
    out->rootEnts = rd16(bpb + 17);
    totalSec16    = rd16(bpb + 19);
    fatSz16       = rd16(bpb + 22);
    totalSec32    = rd32(bpb + 32);
    fatSz32       = rd32(bpb + 36);

    if (out->bps != 512) { log_kv_u64("fat.bpb.bps", out->bps); return 0; }
    if (out->spc == 0 || (out->spc & (out->spc - 1))) { log_kv_u64("fat.bpb.spc", out->spc); return 0; }
    if (out->nfats == 0) { log_kv("fat.bpb", "nfats 0"); return 0; }

    out->totalSec = totalSec16 ? totalSec16 : totalSec32;
    out->fatSec   = fatSz16 ? fatSz16 : fatSz32;
    if (!out->totalSec || !out->fatSec) {
        log_kv_u64("fat.bpb.total", out->totalSec);
        log_kv_u64("fat.bpb.fatsec", out->fatSec);
        return 0;
    }

    rootSec = ((out->rootEnts * 32u) + (out->bps - 1)) / out->bps;

    out->fatLba  = out->rsvd;
    out->rootLba = out->rsvd + (UINT64)out->nfats * out->fatSec;
    out->dataLba = out->rootLba + rootSec;

    if (out->dataLba >= out->totalSec) {
        log_kv_u64("fat.bpb.datalba", out->dataLba);
        log_kv_u64("fat.bpb.total",   out->totalSec);
        return 0;
    }
    dataSec  = out->totalSec - (UINT32)out->dataLba;
    clusters = dataSec / out->spc;
    if (clusters == 0) { log_kv("fat.bpb", "zero clusters"); return 0; }

    out->nClusters = clusters;
    out->rootSec   = rootSec;

    if (clusters < 4085u)       out->type = 12;
    else if (clusters < 65525u) out->type = 16;
    else                        out->type = 32;

    out->rootClus = 0;
    if (out->type == 32) {
        out->rootClus = rd32(bpb + 44) & 0x0FFFFFFFu;
        /* 这里不能用 cl_valid() —— 它读的是 gV.nClusters。 */
        if (out->rootClus < 2 || out->rootClus >= 2u + out->nClusters) {
            log_kv_u64("fat.bpb.rootclus", out->rootClus);
            return 0;
        }
    }

    out->blk  = blkIdx;
    out->base = base;
    out->ok   = 1;
    return 1;
}

/* 兼容旧调用：解析进「当前卷」。**只有 fat_use 之外的地方不该用它。** */
static int parse_bpb(int blkIdx, UINT64 base) {
    return parse_bpb_into(blkIdx, base, &gV);
}

/* **把一块盘解析进 *out。不碰 gV、不碰 gMounted、不碰任何全局。**
 *
 * 这就是多卷的地基：挂载是纯粹的「读盘 + 填结构」，谁成为当前卷由
 * fat_use() 一个人说了算。 */
static int fat_mount_into(int blkIdx, FAT_VOL *out) {
    /* **只试 LBA 0 —— 到这里来的已经是「一个卷」，不是「一块盘」。**
     *
     * 分区表不归这一层管。DP.TNX 读 MBR/GPT，把每个分区登记成子块设备
     * （blk_part），于是到了这里，每个块设备的 LBA 0 就是它的引导扇区；
     * 解得出 BPB 就是 FAT，解不出就不是。
     *
     * 这里原来有 find_esp_gpt / find_fat_mbr / probe[] 三条兜底 —— 那是
     * 文件系统在替驱动和分区工具干活。删掉它们不只是少了一百行：
     * 「挂错了盘」这类问题从此只可能出在一个地方。 */
    static const UINT64 probe[] = { 0, 2048, 63, 1 };
    int i;

    if (!out) return 0;

    /* **优先 LBA 0。** 分区已经由 DP.TNX 切好，块设备的 0 就是引导扇区。 */
    if (parse_bpb_into(blkIdx, 0, out)) goto done;

    /* **probe[] 是过渡，不是设计。**
     *
     * DP.TNX 目前只能从「已经挂上的文件系统」里读，而挂载又需要它先跑完 ——
     * 鸡生蛋。在它学会以驱动形式提前加载之前，保留这几个老位置兜底。
     * 那几个数字是历史上用过的分区起点，没有别的含义。 */
    for (i = 1; i < (int)(sizeof(probe) / sizeof(probe[0])); i++) {
        if (parse_bpb_into(blkIdx, probe[i], out)) goto done;
    }
    return 0;

done:

    log_puts("[log] fat: mounted on blk "); log_u64((UINT64)blkIdx);
    log_puts("  FAT"); log_u64((UINT64)out->type);
    log_puts("  clusters "); log_u64((UINT64)out->nClusters);
    log_puts("  spc "); log_u64((UINT64)out->spc);
    log_puts("  rootEnts "); log_u64((UINT64)out->rootEnts);
    log_puts("\r\n");
    return 1;
}

/* 兼容旧调用：挂到「当前卷」。内部只有 fat_mount_any 会用它。 */
int fat_mount(int blkIdx) {
    if (!fat_mount_into(blkIdx, &gV)) return 0;
    gMounted = 1;
    return 1;
}

/* ------------------------------------------------------------ 路径规范化 */
/* 统一成 "\\A\\B\\C" 的绝对形式，只认反斜杠。空路径 = 根目录。 */
void fat_resolve(const char *in, char *out, UINTN cap) {
    UINTN j = 0;
    char  full[TND_MAX_PATH];

    if (!out || !cap) return;
    if (!in) in = "";

    /* **相对路径要先接上当前目录。**
     *
     * 这一层是无状态的，当前目录由 vfs 维护（vfs_cwd）。不接的话，
     * "HELLO.TXT" 会被解析成 "\\HELLO.TXT"（根目录），而不是
     * "\\EFI\\TNDOS\\HELLO.TXT"。
     *
     * 症状很难看出来：root 下的文件读得到，子目录里的读不到 ——
     * 而且固件那条老路还会兜底一部分，于是表现为"有的程序能跑有的不能"。 */
    if (in[0] != 92 && in[0] != 47) {
        const char *cwd = vfs_cwd();
        UINTN k = 0;
        while (cwd && *cwd && k + 1 < sizeof(full)) full[k++] = *cwd++;
        if (k + 1 < sizeof(full) && k > 0 && full[k - 1] != 92) full[k++] = 92;
        while (*in && k + 1 < sizeof(full)) full[k++] = *in++;
        full[k] = 0;
        in = full;
    }

    if (j + 1 < cap) out[j++] = 92;

    while (*in && j + 1 < cap) {
        char  seg[16];
        UINTN k = 0;

        while (*in == 92 || *in == 47) in++;
        while (*in && *in != 92 && *in != 47 && k + 1 < sizeof(seg)) seg[k++] = *in++;
        seg[k] = 0;
        if (!k) break;

        if (k == 1 && seg[0] == '.') continue;
        if (k == 2 && seg[0] == '.' && seg[1] == '.') {
            UINTN t = j;
            if (t > 1 && out[t - 1] == 92) t--;
            while (t > 1 && out[t - 1] != 92) t--;
            j = (t > 1) ? t : 1;
            out[j] = 0;
            continue;
        }

        if (j > 1 && out[j - 1] != 92) out[j++] = 92;
        { UINTN m; for (m = 0; m < k && j + 1 < cap; m++) out[j++] = seg[m]; }
    }
    if (j > 1 && out[j - 1] == 92) j--;
    out[j] = 0;
}
/* ------------------------------------------------------------ 目录遍历 */
typedef int (*DIR_CB)(const FAT_DIRENT *e, UINT64 lba, UINT32 off, void *ctx);

/* 走一个目录的所有项。isRoot 且非 FAT32 时走固定根目录区。
 * cb 返回非 0 -> 提前停。返回 1 = 正常走完，0 = 读扇区失败。 */
static int dir_walk(UINT32 dirClus, int isRoot, DIR_CB cb, void *ctx) {
    UINT32 cl = dirClus;
    UINT32 guard = 0;

    if (isRoot && gV.type != 32) {
        UINT32 s;
        for (s = 0; s < gV.rootSec; s++) {
            UINT32 o;
            if (!sec_read(gV.rootLba + s, gSec)) return 0;
            for (o = 0; o + 32 <= gV.bps; o += 32) {
                const FAT_DIRENT *e = (const FAT_DIRENT *)(gSec + o);
                if (cb(e, gV.rootLba + s, o, ctx)) return 1;
            }
        }
        return 1;
    }

    while (cl_valid(cl) && guard++ < gV.nClusters + 2) {
        UINT32 s;
        for (s = 0; s < gV.spc; s++) {
            UINT32 o;
            if (!sec_read(cl_to_lba(cl) + s, gSec)) return 0;
            for (o = 0; o + 32 <= gV.bps; o += 32) {
                const FAT_DIRENT *e = (const FAT_DIRENT *)(gSec + o);
                if (cb(e, cl_to_lba(cl) + s, o, ctx)) return 1;
            }
        }
        {
            UINT32 nx;
            if (fat_get(cl, &nx) != 0) return 0;
            if (fat_is_eoc(nx)) break;
            cl = nx;
        }
    }
    return 1;
}

typedef struct {
    const char *want;
    FAT_DIRENT *out;
    UINT64     *outLba;
    UINT32     *outOff;
    int         found;
} LOOKUP_CTX;

static UINT64 gFreeClusters = 0;
static int    gFreeValid = 0;

static char gLfn[260];
static int  gLfnLen;

static void lfn_reset(void) { gLfnLen = 0; gLfn[0] = 0; }

/* 换卷时清掉所有跨卷会串味的静态缓存。定义在这里是因为要用到
 * gFreeValid 和 gLfn —— 它们都在这个位置附近才出现。 */
static void vol_reset_caches(void) {
    gFreeValid = 0;
    gLfnLen    = 0;
    gLfn[0]    = 0;
}

/* 取一片 LFN。13 个字符分散在三个不连续的位置（UCS-2，每字符 2 字节）。 */
static void lfn_take(const FAT_DIRENT *e) {
    static const UINT8 offs[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
    UINT8 ord = e->Name[0];
    int   seq, i, base;

    if (ord & 0x40) lfn_reset();            /* 最后一片先到 */
    seq = (int)(ord & 0x1F) - 1;
    if (seq < 0 || seq > 19) { lfn_reset(); return; }
    base = seq * 13;
    for (i = 0; i < 13; i++) {
        UINT8 lo = ((const UINT8 *)e)[offs[i]];
        UINT8 hi = ((const UINT8 *)e)[offs[i] + 1];
        if (lo == 0 && hi == 0) break;      /* 这一段结束 */
        if (base + i >= (int)sizeof(gLfn) - 1) break;
        gLfn[base + i] = (hi == 0 && lo >= 0x20 && lo < 0x7F) ? (char)lo : '?';
        /* **只在「当前末尾」写终止符。**
         *
         * LFN 的段是**倒着来**的：最后一段（ord 0x40）先落到 base=13，
         * 然后第一段落到 base=0。原来无条件写 gLfn[base+i+1]=0，于是第一段
         * 的最后一位写到 13 —— 正好把第二段的首字符抹掉：
         *
         *     "System Volume Information"  ->  "System Volume"
         *
         * 只在末尾写，就碰不到已经存在的字符。 */
        if ((UINTN)(base + i + 1) >= gLfnLen) {
            gLfnLen = (UINTN)(base + i + 1);
            gLfn[gLfnLen] = 0;
        }
    }
}

static int lookup_cb(const FAT_DIRENT *e, UINT64 lba, UINT32 off, void *ctx) {
    LOOKUP_CTX *k = (LOOKUP_CTX *)ctx;
    int  hit = 0;

    if (e->Name[0] == DIRENT_END)  return 1;      /* 目录到此结束 */
    if (e->Name[0] == DIRENT_FREE) { lfn_reset(); return 0; }

    /* **LFN 项要攒起来。**
     *
     * 原来这里直接 return 0（跳过），于是「按长名字查找」根本不存在：
     * md 能建出长名字，但 cd / del / rd / ren 用长名字一律找不到。 */
    if (e->Attr == ATTR_LFN)       { lfn_take(e); return 0; }
    if (e->Attr & ATTR_VOLUME)     { lfn_reset(); return 0; }

    if (gLfnLen > 0 && gLfn[0] && t_stricmp(gLfn, k->want) == 0) hit = 1;
    else if (name_eq(e, k->want)) hit = 1;
    lfn_reset();
    if (!hit) return 0;

    if (k->out)    t_memcpy(k->out, e, sizeof(FAT_DIRENT));
    if (k->outLba) *k->outLba = lba;
    if (k->outOff) *k->outOff = off;
    k->found = 1;
    return 1;
}

static int dir_lookup_in(UINT32 dirClus, int isRoot, const char *name,
                         FAT_DIRENT *out, UINT64 *outLba, UINT32 *outOff) {
    LOOKUP_CTX k;
    k.want = name; k.out = out; k.outLba = outLba; k.outOff = outOff; k.found = 0;
    if (!dir_walk(dirClus, isRoot, lookup_cb, &k)) return 0;
    return k.found;
}

/* 解析整条路径。返回 1 = 找到。
 * outParentClus / outParentIsRoot 给出**父目录**的位置（写操作用）。 */
static int path_lookup(const char *path, FAT_DIRENT *out, UINT64 *outLba, UINT32 *outOff,
                       UINT32 *outParentClus, int *outParentIsRoot) {
    char  buf[TND_MAX_PATH];
    char  part[16];
    UINTN i = 0;
    UINT32 curClus;
    int    curIsRoot = 1;

    fat_resolve(path, buf, sizeof(buf));
    if (buf[0] == 92 && buf[1] == 0) return 0;    /* 根目录本身没有目录项 */

    curClus = (gV.type == 32) ? gV.rootClus : 0;

    while (buf[i]) {
        UINTN j = 0;
        FAT_DIRENT e;
        UINT64 elba = 0;
        UINT32 eoff = 0;

        while (buf[i] == 92) i++;
        while (buf[i] && buf[i] != 92 && j + 1 < sizeof(part)) part[j++] = buf[i++];
        part[j] = 0;
        if (!j) break;

        if (outParentClus)   *outParentClus = curClus;
        if (outParentIsRoot) *outParentIsRoot = curIsRoot;

        if (!dir_lookup_in(curClus, curIsRoot, part, &e, &elba, &eoff)) return 0;

        if (buf[i] == 0) {
            if (out)    *out = e;
            if (outLba) *outLba = elba;
            if (outOff) *outOff = eoff;
            return 1;
        }
        if (!(e.Attr & ATTR_DIR)) return 0;
        curClus = dirent_cluster(&e);
        curIsRoot = 0;
    }
    return 0;
}

/* ------------------------------------------------------------ 读文件 */
/* 沿簇链把 want 字节读进 dst。返回 1 = 读满。 */
static int read_chain(UINT32 firstClus, UINT8 *dst, UINT32 want, UINT32 *gotOut) {
    UINT32 cl = firstClus;
    UINT32 done = 0, guard = 0;
    UINT32 clBytes = gV.spc * gV.bps;

    while (done < want && cl_valid(cl) && guard++ < gV.nClusters + 2) {
        UINT32 s;
        UINT32 take = want - done;
        if (take > clBytes) take = clBytes;
        for (s = 0; s < gV.spc && (s * gV.bps) < take; s++) {
            UINT32 n = take - s * gV.bps;
            if (n > gV.bps) n = gV.bps;
            if (!sec_read(cl_to_lba(cl) + s, gSec)) { if (gotOut) *gotOut = done; return 0; }
            t_memcpy(dst + done + s * gV.bps, gSec, n);
        }
        done += take;
        if (done >= want) break;
        {
            UINT32 nx;
            if (fat_get(cl, &nx) != 0) break;
            if (fat_is_eoc(nx)) break;
            cl = nx;
        }
    }
    if (gotOut) *gotOut = done;
    return done == want;
}

int fat_read_alloc(const char *path, void **out, UINTN *outLen) {
    FAT_DIRENT e;
    void  *buf;
    UINT32 got = 0;

    if (out) *out = 0;
    if (outLen) *outLen = 0;
    if (!gMounted || !out || !outLen) return -1;
    if (!path_lookup(path, &e, 0, 0, 0, 0)) {
        log_puts("[log] fat: lookup failed  "); log_puts(path); log_puts("\r\n");
        return -2;
    }
    if (e.Attr & ATTR_DIR)   { log_puts("[log] fat: is a dir  "); log_puts(path); log_puts("\r\n"); return -2; }
    if (e.FileSize == 0)     { log_puts("[log] fat: zero size  "); log_puts(path); log_puts("\r\n"); return -2; }
    if (e.FileSize > (UINT32)TNX_WINDOW_SIZE) { log_kv_u64("fat: too big", e.FileSize); return -2; }

    buf = kmalloc((UINTN)e.FileSize);
    if (!buf) return -3;

    if (!read_chain(dirent_cluster(&e), (UINT8 *)buf, e.FileSize, &got)) {
        kfree(buf);
        log_kv_u64("fat.read.want", e.FileSize);
        log_kv_u64("fat.read.got",  got);
        return -4;
    }
    *out = buf;
    *outLen = (UINTN)got;
    return 0;
}

int fat_read_text(const char *path, char *buf, UINTN cap, UINTN *outLen) {
    FAT_DIRENT e;
    UINT32 want, got = 0;

    if (outLen) *outLen = 0;
    if (!gMounted || !buf || !cap) return -1;
    if (!path_lookup(path, &e, 0, 0, 0, 0)) return -2;
    if (e.Attr & ATTR_DIR) return -2;

    want = e.FileSize;
    if (want > cap - 1) want = (UINT32)(cap - 1);
    if (!read_chain(dirent_cluster(&e), (UINT8 *)buf, want, &got)) return -4;
    buf[got] = 0;
    if (outLen) *outLen = (UINTN)got;
    return 0;
}

int fat_stat(const char *path, UINT32 *sizeOut, UINT32 *attrOut) {
    FAT_DIRENT e;
    if (!gMounted) return -1;
    if (!path_lookup(path, &e, 0, 0, 0, 0)) return -1;
    if (sizeOut) *sizeOut = e.FileSize;
    if (attrOut) *attrOut = (e.Attr & ATTR_DIR) ? TND_ATTR_DIR : 0;
    return 0;
}

int fat_exists(const char *path) {
    char buf[TND_MAX_PATH];
    FAT_DIRENT e;
    fat_resolve(path, buf, sizeof(buf));
    if (buf[0] == 92 && buf[1] == 0) return 1;
    return path_lookup(path, &e, 0, 0, 0, 0) ? 1 : 0;
}
/* ------------------------------------------------------------ 打印 */
static void print_commas(UINT64 v) {
    char b[32];
    UINTN n, i;
    t_utoa(v, b);
    n = t_strlen(b);
    for (i = 0; i < n; i++) {
        if (i && ((n - i) % 3) == 0) con_putc(',');
        con_putc(b[i]);
    }
}

/* 剩余空间：数 FAT 里的空表项。第一次算完就缓存 —— 每次 dir 都扫一遍 FAT
 * 在 63K 簇的盘上要读 500 个扇区，没必要。 */

static UINT64 count_free_clusters(void) {
    UINT32 cl;
    UINT64 freeN = 0;
    if (gFreeValid) return gFreeClusters;
    for (cl = 2; cl < 2u + gV.nClusters; cl++) {
        UINT32 v = 0;
        if (fat_get(cl, &v) != 0) break;
        if (v == 0) freeN++;
    }
    gFreeClusters = freeN;
    gFreeValid = 1;
    return freeN;
}

/* 卷标探测用的回调（放在外面是因为 C 没有闭包） */
static char *gLabelOut = 0;
static UINTN gLabelCap = 0;
static int label_cb(const FAT_DIRENT *e, UINT64 lba, UINT32 off, void *ctx) {
    (void)lba; (void)off; (void)ctx;
    if (e->Name[0] == DIRENT_END)  return 1;
    if (e->Name[0] == DIRENT_FREE) return 0;
    if (!(e->Attr & ATTR_VOLUME))  return 0;
    if (!gLabelOut || !gLabelCap)  return 1;
    {
        UINTN j = 0;
        int i;
        for (i = 0; i < 11 && j + 1 < gLabelCap; i++) {
            if (e->Name[i] == ' ') break;
            gLabelOut[j++] = (char)e->Name[i];
        }
        gLabelOut[j] = 0;
    }
    return 1;
}

static void get_label(char *out, UINTN cap) {
    out[0] = 0;
    gLabelOut = out; gLabelCap = cap;
    dir_walk((gV.type == 32) ? gV.rootClus : 0, 1, label_cb, 0);
    gLabelOut = 0; gLabelCap = 0;
}

static void print_volume_header(const char *path, UINT64 *freeBytes) {
    UINT8  sec[512];
    UINT32 serial = 0;
    char   label[24];

    get_label(label, sizeof(label));
    if (sec_read(0, sec))
        serial = rd32(sec + 39);

    *freeBytes = count_free_clusters() * (UINT64)gV.spc * gV.bps;

    /* **打当前盘符，不要写死。** 这里原来硬编码 C，于是 E: 下 dir 也写 C ——
     * 和 shell.c 里那处是同一个错误，改了那边漏了这里。 */
    con_puts("\r\n Volume in drive "); con_putc(vfs_drive());
    if (label[0]) { con_puts(" is "); con_puts(label); }
    con_puts("\r\n Volume Serial Number is ");
    {
        static const char hx[] = "0123456789ABCDEF";
        UINTN g;
        for (g = 0; g < 4; g++) con_putc(hx[(serial >> (12 - g * 4)) & 0xF]);
        con_putc('-');
        for (g = 0; g < 4; g++) con_putc(hx[(serial >> (12 - g * 4)) & 0xF]);
    }
    con_puts("\r\n");
    (void)path;
}

static void pad2(UINTN v) { if (v < 10) con_putc('0'); { char b[8]; t_utoa((UINT64)v, b); con_puts(b); } }

/* ------------------------------------------------------------ LFN
 *
 * 长文件名在目录里是**一组 0x0F 的项**，排在对应 8.3 项的前面，
 * 而且**顺序是反的**：序号 0x41（带 0x40 位）那一片是最后一段。
 *
 * 这里只做**显示**：把 LFN 拼出来，`dir` 就显示长名字。
 * 创建 LFN 项（写）不做 —— 那是另一件事，而且需要一个短名生成器
 * （`MYLONGF~1.TXT` 那种），改动面比显示大得多。
 *
 * **只取低字节。** 真 ESP 上的长名字基本都是 ASCII；UTF-16 转 UTF-8
 * 要搬一整套表进来，为了显示一个目录名不值得。非 ASCII 的字符会变成
 * `?`，这是**已知限制**，不是 bug。
 * -------------------------------------------------------------------------*/
static void print_entry(const FAT_DIRENT *e, const char *name, int isDir) {
    UINT16 fdate = e->WrtDate, ftime = e->WrtTime;
    UINTN  y, m, d, hh, mm, len;

    y  = 1980 + ((fdate >> 9) & 0x7F);
    m  = (fdate >> 5) & 0x0F;
    d  = fdate & 0x1F;
    hh = (ftime >> 11) & 0x1F;
    mm = (ftime >> 5) & 0x3F;
    if (m  < 1) m = 1;  if (m  > 12) m = 12;
    if (d  < 1) d = 1;  if (d  > 31) d = 31;
    if (hh > 23) hh = 23;
    if (mm > 59) mm = 59;

    { char b[8]; t_utoa(y, b); len = t_strlen(b); while (len++ < 4) con_putc('0'); con_puts(b); }
    con_putc('/');  pad2(m);
    con_putc('/');  pad2(d);
    con_puts("  "); pad2(hh);
    con_putc(':');  pad2(mm);
    con_puts("   ");

    if (isDir) {
        con_puts("<DIR>          ");
    } else {
        char b[32];
        UINTN vis;
        t_utoa((UINT64)e->FileSize, b);
        len = t_strlen(b);
        vis = len + (len - 1) / 3;
        while (vis++ < 14) con_putc(' ');
        print_commas((UINT64)e->FileSize);
        con_putc(' ');
    }
    con_puts(name);
    con_puts("\r\n");
}

/* 列目录：先子目录、再文件 —— cmd 的 dir 就是这个顺序。
 * dir_walk 走两遍，用一个静态计数器分流。 */
static int  gWantDirs = 1;
static int  gNDir = 0, gNFile = 0;
static UINT64 gBytes = 0;

static int list_cb(const FAT_DIRENT *e, UINT64 lba, UINT32 off, void *ctx) {
    char name[16];
    const char *show;
    (void)lba; (void)off; (void)ctx;
    if (e->Name[0] == DIRENT_END)  return 1;
    if (e->Name[0] == DIRENT_FREE) return 0;
    /* **LFN 项不显示，但要把它的内容攒起来** —— 它排在 8.3 项前面，
     * 等下一个真正的项来了，就用攒好的长名字。 */
    if (e->Attr == ATTR_LFN)       { lfn_take(e); return 0; }
    if (e->Attr & ATTR_VOLUME)     { lfn_reset(); return 0; }
    name_from_dirent(e, name, sizeof(name));
    /* **长名字攒出来了但内容为空时，回退到 8.3 名。**
     *
     * 实测：FAT32 卷根目录里那个 SYSTEM~1（System Volume Information）
     * 显示成一行空白 —— 名字来源是 LFN 缓冲，而它是空的。宁可显示短名，
     * 也不能显示空白：空白在屏幕上等于「这一项坏了」。 */
    /* **先把长名字拷出来，再清缓冲。**
     *
     * 原来是 show = gLfn; 然后 lfn_reset() —— 清的就是 gLfn，于是打印的是
     * 一片零：FAT32 根目录里那个 System Volume Information 显示成一行空白，
     * 看起来像「这一项坏了」。长名字的显示一直是坏的，只是 8.3 名掩盖了它。 */
    {
        static char lfncopy[64];
        if (gLfnLen > 0 && gLfn[0]) {
            t_strncpy(lfncopy, gLfn, sizeof(lfncopy));
            show = lfncopy;
        } else show = name;
    }
    lfn_reset();
    if (!t_strcmp(name, ".") || !t_strcmp(name, "..")) return 0;
    if (gWantDirs) {
        if (!(e->Attr & ATTR_DIR)) return 0;
        print_entry(e, show, 1);
        gNDir++;
    } else {
        if (e->Attr & ATTR_DIR) return 0;
        print_entry(e, show, 0);
        gNFile++;
        gBytes += (UINT64)e->FileSize;
    }
    return 0;
}

static void list_one(const char *path) {
    char   buf[TND_MAX_PATH];
    FAT_DIRENT e;
    UINT32 dirClus;
    int    isRoot;
    UINT64 freeBytes = 0;

    if (!path || !*path) fat_resolve("", buf, sizeof(buf));
    else                 fat_resolve(path, buf, sizeof(buf));

    /* 找到目标目录的起始簇 */
    if (buf[0] == 92 && buf[1] == 0) {
        dirClus = (gV.type == 32) ? gV.rootClus : 0;
        isRoot = 1;
    } else {
        if (!path_lookup(buf, &e, 0, 0, 0, 0) || !(e.Attr & ATTR_DIR)) {
            con_puts("  cannot open directory\r\n");
            return;
        }
        dirClus = dirent_cluster(&e);
        isRoot = 0;
    }

    print_volume_header(buf, &freeBytes);

    /* **打真实的盘符。** 这里原来是写死的 "C:"，于是 D: 下面 dir 出来
     * 也写着 C:，看起来像「切盘没生效」。 */
    con_puts(" Directory of "); con_putc(vfs_drive()); con_puts(":");
    con_puts(buf);
    con_puts("\r\n\r\n");

    gNDir = gNFile = 0; gBytes = 0;

    gWantDirs = 1;
    if (!dir_walk(dirClus, isRoot, list_cb, 0)) { con_puts("  read error\r\n"); return; }
    gWantDirs = 0;
    if (!dir_walk(dirClus, isRoot, list_cb, 0)) { con_puts("  read error\r\n"); return; }

    {
        char nb[32];
        UINTN l;
        t_utoa((UINT64)gNFile, nb);
        con_puts("\r\n");
        l = t_strlen(nb);
        while (l++ < 16) con_putc(' ');
        con_puts(nb); con_puts(" File(s)");
        t_utoa(gBytes, nb);
        l = t_strlen(nb) + (t_strlen(nb) - 1) / 3;
        while (l++ < 16) con_putc(' ');
        print_commas(gBytes); con_puts(" bytes\r\n");

        t_utoa((UINT64)gNDir, nb);
        l = t_strlen(nb);
        while (l++ < 16) con_putc(' ');
        con_puts(nb); con_puts(" Dir(s)");
        t_utoa(freeBytes, nb);
        l = t_strlen(nb) + (t_strlen(nb) - 1) / 3;
        while (l++ < 16) con_putc(' ');
        print_commas(freeBytes); con_puts(" bytes free\r\n\r\n");
    }
}

void fat_report(void) {
    if (gMounted) list_one(0);
    else con_puts("  no FAT volume mounted\r\n");
}

void fat_list(const char *path) {
    if (!gMounted) { con_puts("  no FAT volume mounted\r\n"); return; }
    list_one(path);
}
/* ------------------------------------------------------------ 写 FAT 表项 */
static int fat_set(UINT32 cl, UINT32 val) {
    UINT32 off, lba;

    if (!gV.ok) return -1;
    if (gV.type == 12)      off = cl + (cl >> 1);
    else if (gV.type == 16) off = cl * 2u;
    else                    off = cl * 4u;

    lba = (UINT32)(gV.fatLba + (off / gV.bps));
    if (!sec_read(lba, gSec)) return -1;

    if (gV.type == 32) {
        /* 高 4 位是保留位，必须原样保留 */
        UINT32 old = rd32(gSec + (off % gV.bps));
        wr32(gSec + (off % gV.bps), (old & 0xF0000000u) | (val & 0x0FFFFFFFu));
        return sec_write(lba, gSec) ? 0 : -1;
    }
    if (gV.type == 16) {
        wr16(gSec + (off % gV.bps), (UINT16)val);
        return sec_write(lba, gSec) ? 0 : -1;
    }
    /* FAT12：两个表项共享 3 字节，写的时候必须保住邻居那半个 */
    {
        UINT32 insec = off % gV.bps;
        UINT8  b[3];
        UINT32 i;
        for (i = 0; i < 3; i++) {
            UINT32 o = insec + i;
            if (o >= gV.bps) {
                /* 跨扇区：先把当前扇区写回去，再读下一扇区 */
                if (!sec_write(lba, gSec)) return -1;
                if (!sec_read(lba + 1, gSec)) return -1;
                insec = 0;
                b[i] = gSec[0];
                continue;
            }
            b[i] = gSec[o];
        }
        {
            UINT32 v = (UINT32)b[0] | ((UINT32)b[1] << 8) | ((UINT32)b[2] << 16);
            if (cl & 1u) v = (v & 0x00000Fu) | ((val & 0x0FFFu) << 4);
            else         v = (v & 0xFFF000u) | (val & 0x0FFFu);
            b[0] = (UINT8)v; b[1] = (UINT8)(v >> 8); b[2] = (UINT8)(v >> 16);
        }
        /* 重新定位再写一遍（跨扇区时上面已经推进过 gSec） */
        lba = (UINT32)(gV.fatLba + (off / gV.bps));
        insec = off % gV.bps;
        for (i = 0; i < 3; i++) {
            UINT32 o = insec + i;
            if (o >= gV.bps) {
                if (!sec_write(lba, gSec)) return -1;
                if (!sec_read(lba + 1, gSec)) return -1;
                insec = 0;
                gSec[0] = b[i];
                continue;
            }
            gSec[o] = b[i];
        }
        return sec_write(lba, gSec) ? 0 : -1;
    }
}

static UINT32 cl_eoc(void) {
    if (gV.type == 12) return 0x0FFFu;
    if (gV.type == 16) return 0xFFFFu;
    return 0x0FFFFFFFu;
}

/* 找一个空簇并标成链尾。返回 0 = 没有空间。 */
static UINT32 alloc_cluster(void) {
    UINT32 cl;
    for (cl = 2; cl < 2u + gV.nClusters; cl++) {
        UINT32 v = 0;
        if (fat_get(cl, &v) != 0) return 0;
        if (v != 0) continue;
        if (fat_set(cl, cl_eoc()) != 0) return 0;
        gFreeValid = 0;
        return cl;
    }
    return 0;
}

static void free_chain(UINT32 firstClus) {
    UINT32 cl = firstClus, guard = 0;
    while (cl_valid(cl) && guard++ < gV.nClusters + 2) {
        UINT32 nx = 0;
        if (fat_get(cl, &nx) != 0) return;
        fat_set(cl, 0);
        gFreeValid = 0;
        if (fat_is_eoc(nx) || nx == 0) return;
        cl = nx;
    }
}

/* 把 firstClus 起的链延长一格（用在写文件时顺序追加） */
static UINT32 chain_append(UINT32 lastClus) {
    UINT32 n = alloc_cluster();
    if (!n) return 0;
    if (lastClus && fat_set(lastClus, n) != 0) return 0;
    return n;
}

/* 目录里找一个空位（优先复用已删除项；没有就接在 END 处） */
typedef struct { UINT64 lba; UINT32 off; int found; } SLOT;
static SLOT gSlot;
static UINT32 gSlotDirClus;
static int    gSlotIsRoot;

static int slot_cb(const FAT_DIRENT *e, UINT64 lba, UINT32 off, void *ctx) {
    (void)ctx;
    if (e->Name[0] == DIRENT_FREE) { gSlot.lba = lba; gSlot.off = off; gSlot.found = 1; return 1; }
    if (e->Name[0] == DIRENT_END)  { gSlot.lba = lba; gSlot.off = off; gSlot.found = 1; return 1; }
    return 0;
}

static int dir_find_slot(UINT32 dirClus, int isRoot, UINT64 *lba, UINT32 *off) {
    gSlot.lba = 0; gSlot.off = 0; gSlot.found = 0;
    gSlotDirClus = dirClus; gSlotIsRoot = isRoot;
    dir_walk(dirClus, isRoot, slot_cb, 0);
    if (!gSlot.found) {
        /* 目录满了：FAT32 可以给它挂新簇，FAT12/16 根目录是固定的、不能扩 */
        if (!(isRoot && gV.type != 32)) {
            UINT32 last = dirClus, nx = 0, guard = 0;
            while (guard++ < gV.nClusters + 2) {
                if (fat_get(last, &nx) != 0) return 0;
                if (fat_is_eoc(nx)) break;
                last = nx;
            }
            {
                UINT32 n = chain_append(last);
                if (!n) return 0;
                {
                    UINT32 s;
                    for (s = 0; s < gV.spc; s++) {
                        t_memzero(gSec, 512);
                        if (!sec_write(cl_to_lba(n) + s, gSec)) return 0;
                    }
                }
                gSlot.lba = cl_to_lba(n);
                gSlot.off = 0;
                gSlot.found = 1;
            }
        } else return 0;
    }
    *lba = gSlot.lba;
    *off = gSlot.off;
    return 1;
}

/* 在父目录里加一个条目 */
/* ============================================================================
 * **长文件名（LFN）的创建。**
 *
 * FAT 里「长名字」不是一个字段，而是**一串伪目录项**排在真 8.3 项前面：
 *   · 每项存 13 个 UTF-16 字符，按 1..N 编号，**最后一片带 0x40 位**；
 *   · 磁盘顺序是**倒着**的：N, N-1, ..., 1，然后才是 8.3 项；
 *   · 每项带一个校验和，由 8.3 名算出 —— 对不上就当没这串长名字。
 *
 * 之前只做了「读」，所以 dir 能显示长名字，但创建出来的是被截断的 8.3 名。
 * ==========================================================================*/

static UINT8 lfn_checksum(const UINT8 nm[11]) {
    UINT8 sum = 0;
    int i;
    for (i = 0; i < 11; i++) sum = (UINT8)(((sum & 1) ? 0x80 : 0) + (sum >> 1) + nm[i]);
    return sum;
}

/* 需要几个 LFN 项：0 表示这是合法的 8.3 名，不用 LFN。 */
static int lfn_slots(const char *name) {
    UINTN n = t_strlen(name);
    UINTN i;
    int base = 0, ext = 0, hasDot = 0;

    if (n == 0 || n > 255) return 0;
    for (i = 0; i < n; i++) {
        char c = name[i];
        if (c == '.') { if (!hasDot) { hasDot = 1; continue; } return (int)((n + 12) / 13); }
        if (!(c >= 0x20 && c < 0x7F)) return (int)((n + 12) / 13);
    }
    /* 三个字符以上就算「8.3 装不下」，一律走 LFN —— 宁可多写几项，
     * 也不要把名字截断：截断是**静默的数据错误**。 */
    if (n > 12) return (int)((n + 12) / 13);
    (void)base; (void)ext;
    return 0;
}

/* 找 need 个**连续**的空槽。返回 1 时 lbas[]/offs[] 填好。 */
typedef struct {
    UINT64 lba[64];
    UINT32 off[64];
    int    n;
    int    want;
} RUN_CTX;

static int run_cb(const FAT_DIRENT *e, UINT64 lba, UINT32 off, void *ctx) {
    RUN_CTX *r = (RUN_CTX *)ctx;
    if (e->Name[0] == DIRENT_END) {        /* 从这里到目录末尾全空 */
        UINT64 l = lba; UINT32 o = off;
        while (r->n < r->want && r->n < 64) {
            r->lba[r->n] = l; r->off[r->n] = o; r->n++;
            o += 32;
            if (o >= gV.bps) { o = 0; l++; }
        }
        return 1;
    }
    if (e->Name[0] == DIRENT_FREE) {       /* 已删除的项可以复用 */
        if (r->n < r->want && r->n < 64) { r->lba[r->n] = lba; r->off[r->n] = off; r->n++; }
        return 0;
    }
    r->n = 0;                              /* 中间有真项：连续段断了 */
    return 0;
}

static int dir_find_run(UINT32 parentClus, int parentIsRoot, int want,
                        UINT64 *lbas, UINT32 *offs) {
    RUN_CTX r;
    int i;
    r.n = 0; r.want = want;
    dir_walk(parentClus, parentIsRoot, run_cb, &r);
    if (r.n < want) return 0;
    for (i = 0; i < want; i++) { lbas[i] = r.lba[i]; offs[i] = r.off[i]; }
    return 1;
}

static int dir_add(UINT32 parentClus, int parentIsRoot, const char *name,
                   UINT8 attr, UINT32 firstClus, UINT32 size) {
    UINT64 lba; UINT32 off;
    UINT8  sec[512];

    /* **长名字走 LFN 路径。** 8.3 名就直接写一项；否则先写 LFN 串再写 8.3 项。 */
    {
        int need = lfn_slots(name);
        if (need > 0) {
            UINT64 lb[64]; UINT32 of[64];
            UINT8  nm[11];
            UINT8  chk;
            int k2;
            UINTN len2 = t_strlen(name);

            log_puts("[log] lfn: need="); log_u64((UINT64)need);
            log_puts(" name="); log_puts(name); log_puts("\r\n");
            if (!dir_find_run(parentClus, parentIsRoot, need + 1, lb, of)) {
                log_puts("[log] lfn: no run of slots\r\n");
                return 0;
            }
            name_to_dirent(name, nm);
            chk = lfn_checksum(nm);

            /* 从最后一片往前写：ord = seq | (最后一片 ? 0x40 : 0) */
            for (k2 = need; k2 >= 1; k2--) {
                UINT8 sec2[512];
                UINTN base = (UINTN)(k2 - 1) * 13;
                static const UINT8 offs2[13] = { 1,3,5,7,9, 14,16,18,20,22,24, 28,30 };

                if (!sec_read(lb[need - k2], sec2)) return 0;
                {
                    UINT8 *raw = sec2 + of[need - k2];   /* **按字节写**：LFN 项不是 FAT_DIRENT */
                    UINTN q2;
                    for (q2 = 0; q2 < 32; q2++) raw[q2] = 0;
                    raw[0]  = (UINT8)(k2 | ((k2 == need) ? 0x40 : 0));
                    raw[11] = 0x0F;              /* attr = LFN */
                    raw[13] = chk;               /* 校验和 */
                    {
                        /* 结尾必须是 0x0000，再往后才是 0xFFFF。
                         * 只填 0xFFFF 的话，读的人没有终止符，会把填充
                         * 当成字符读成一串问号（我们就这么显示过）。 */
                        int terminated = 0;
                        for (q2 = 0; q2 < 13; q2++) {
                            UINTN idx2 = base + q2;
                            if (idx2 < len2) {
                                raw[offs2[q2]]     = (UINT8)name[idx2];
                                raw[offs2[q2] + 1] = 0;
                            } else if (!terminated) {
                                raw[offs2[q2]]     = 0x00;
                                raw[offs2[q2] + 1] = 0x00;
                                terminated = 1;
                            } else {
                                raw[offs2[q2]]     = 0xFF;
                                raw[offs2[q2] + 1] = 0xFF;
                            }
                        }
                    }
                }
                if (!sec_write(lb[need - k2], sec2)) return 0;
                if (!sec_write(lb[k2], sec2)) return 0;
            }

            /* 最后写 8.3 项 */
            {
                UINT8 sec3[512];
                FAT_DIRENT *e3;
                if (!sec_read(lb[need], sec3)) return 0;
                e3 = (FAT_DIRENT *)(sec3 + of[need]);
                t_memzero(e3, sizeof(FAT_DIRENT));
                t_memcpy(e3->Name, nm, 11);
                e3->Attr      = attr;
                e3->FstClusHI = (UINT16)(firstClus >> 16);
                e3->FstClusLO = (UINT16)(firstClus & 0xFFFF);
                e3->FileSize  = size;
                e3->WrtDate   = 0x21;
                e3->WrtTime   = 0;
                if (!sec_write(lb[need], sec3)) return 0;
            }
            return 1;
        }
    }

    if (!dir_find_slot(parentClus, parentIsRoot, &lba, &off)) return 0;
    if (!sec_read(lba, sec)) return 0;

    {
        FAT_DIRENT *e = (FAT_DIRENT *)(sec + off);
        UINT8 nm[11];
        t_memzero(e, sizeof(FAT_DIRENT));
        name_to_dirent(name, nm);
        t_memcpy(e->Name, nm, 11);
        e->Attr       = attr;
        e->FstClusHI  = (UINT16)(firstClus >> 16);
        e->FstClusLO  = (UINT16)(firstClus & 0xFFFF);
        e->FileSize   = size;
        e->WrtDate    = 0x21;      /* 1980-01-01，没有 RTC 就给个确定值 */
        e->WrtTime    = 0;
    }
    if (!sec_write(lba, sec)) return 0;
    return 1;
}

/* ------------------------------------------------------------ 写操作 */
int fat_mkdir(const char *path) {
    char  buf[TND_MAX_PATH];
    char  name[16];
    UINTN i, lastSep = 0, len;
    UINT32 parentClus = 0;
    int    parentIsRoot = 1;
    FAT_DIRENT e;
    UINT32 cl;
    UINT8  sec[512];

    if (!gMounted) return -1;
    fat_resolve(path, buf, sizeof(buf));
    if (buf[0] == 92 && buf[1] == 0) return -1;
    if (path_lookup(buf, &e, 0, 0, 0, 0)) return -1;    /* 已存在 */

    /* 拆出父目录和最后一段名字 */
    len = t_strlen(buf);
    for (i = 0; i < len; i++) if (buf[i] == 92) lastSep = i;
    /* **别在这里拒掉 lastSep == 0。**
     *
     * fat_resolve 出来的路径总以 '\\' 开头，所以「在根目录下建目录」的
     * lastSep 正好是 0。原来这里写成 if (!lastSep) return -1，于是
     * `md TNDOS` 在根目录上**静默失败** —— 而下面的分支明明专门处理了
     * lastSep == 0（父目录是根）的情况。一句过度检查废掉一整条路。 */
    if (len < 2) return -1;
    {
        UINTN j = 0;
        for (i = lastSep + 1; buf[i] && j + 1 < sizeof(name); i++) name[j++] = buf[i];
        name[j] = 0;
    }
    if (lastSep == 0) { parentClus = (gV.type == 32) ? gV.rootClus : 0; parentIsRoot = 1; }
    else {
        buf[lastSep] = 0;
        if (!path_lookup(buf, &e, 0, 0, 0, 0) || !(e.Attr & ATTR_DIR)) return -1;
        parentClus = dirent_cluster(&e);
        parentIsRoot = 0;
    }

    cl = alloc_cluster();
    if (!cl) return -1;

    /* 新目录的两项：. 和 .. */
    t_memzero(sec, 512);
    { FAT_DIRENT *d = (FAT_DIRENT *)sec;
      t_memcpy(d->Name, ".          ", 11); d->Attr = ATTR_DIR;
      d->FstClusLO = (UINT16)cl; d->FstClusHI = 0;
      d = (FAT_DIRENT *)(sec + 32);
      t_memcpy(d->Name, "..         ", 11); d->Attr = ATTR_DIR;
      d->FstClusLO = (UINT16)(parentIsRoot ? 0 : parentClus); d->FstClusHI = 0; }
    if (!sec_write(cl_to_lba(cl), sec)) { free_chain(cl); return -1; }
    {
        UINT32 s;
        for (s = 1; s < gV.spc; s++) {
            t_memzero(sec, 512);
            if (!sec_write(cl_to_lba(cl) + s, sec)) { free_chain(cl); return -1; }
        }
    }

    if (!dir_add(parentClus, parentIsRoot, name, ATTR_DIR, cl, 0)) { free_chain(cl); return -1; }
    gFreeValid = 0;
    return 0;
}

int fat_unlink(const char *path) {
    FAT_DIRENT e;
    UINT64 lba;
    UINT32 off;
    UINT8  sec[512];

    if (!gMounted) return -1;
    if (!path_lookup(path, &e, &lba, &off, 0, 0)) return -1;
    if (e.Attr & ATTR_DIR) return -1;

    if (!sec_read(lba, sec)) return -1;
    sec[off] = DIRENT_FREE;
    if (!sec_write(lba, sec)) return -1;

    free_chain(dirent_cluster(&e));
    gFreeValid = 0;
    return 0;
}

/* ------------------------------------------------------------ 删目录
 *
 * **这个函数之前根本不存在。** vfs_rmdir 调的是 fat_unlink，
 * 而 fat_unlink 第一件事就是 `if (e.Attr & ATTR_DIR) return -1;` ——
 * 所以 RD 从来就不可能成功。不是没验过，是没实现。
 *
 * 删目录比删文件多一道检查：**目录必须空**（除了 . 和 ..）。
 * 非空就拒绝，不去递归删 —— 递归删是另一个命令（DELTREE）的事，
 * 而且它需要一个「删到一半失败怎么办」的答案，现在没有。 */
static UINT32 gRmdirFound;

static int rmdir_cb(const FAT_DIRENT *e, UINT64 lba, UINT32 off, void *ctx) {
    (void)lba; (void)off; (void)ctx;
    if (e->Name[0] == DIRENT_END)  return 1;      /* 目录到此结束 */
    if (e->Name[0] == DIRENT_FREE) return 0;
    if (e->Attr == ATTR_LFN)       return 0;
    if (e->Attr & ATTR_VOLUME)     return 0;
    /* . 和 .. 不算内容 */
    if (e->Name[0] == '.' && (e->Name[1] == ' ' ||
        (e->Name[1] == '.' && e->Name[2] == ' '))) return 0;
    gRmdirFound++;
    return 1;                                     /* 找到第一个就停 */
}

int fat_rmdir(const char *path) {
    FAT_DIRENT e;
    UINT64 lba;
    UINT32 off, cl;
    UINT8  sec[512];

    if (!gMounted) return -1;
    if (!path_lookup(path, &e, &lba, &off, 0, 0)) return -1;
    if (!(e.Attr & ATTR_DIR)) return -1;          /* 不是目录 */

    cl = dirent_cluster(&e);
    if (cl_valid(cl)) {
        gRmdirFound = 0;
        dir_walk(cl, 0, rmdir_cb, 0);
        if (gRmdirFound) {
            log_kv_u64("fat.rmdir.notempty", gRmdirFound);
            return -1;                            /* 非空，拒绝 */
        }
    }

    if (!sec_read(lba, sec)) return -1;
    sec[off] = DIRENT_FREE;
    if (!sec_write(lba, sec)) return -1;

    if (cl_valid(cl)) free_chain(cl);
    gFreeValid = 0;
    return 0;
}

int fat_rename(const char *from, const char *to) {
    char  buf[TND_MAX_PATH];
    char  name[16];
    UINTN i, lastSep = 0, len;
    FAT_DIRENT e;
    UINT64 lba;
    UINT32 off;
    UINT8  sec[512];

    if (!gMounted) return -1;
    if (!path_lookup(from, &e, &lba, &off, 0, 0)) return -1;

    fat_resolve(to, buf, sizeof(buf));
    len = t_strlen(buf);
    for (i = 0; i < len; i++) if (buf[i] == 92) lastSep = i;
    {
        UINTN j = 0;
        for (i = lastSep + 1; buf[i] && j + 1 < sizeof(name); i++) name[j++] = buf[i];
        name[j] = 0;
    }
    if (!name[0]) return -1;

    if (!sec_read(lba, sec)) return -1;
    {
        UINT8 nm[11];
        name_to_dirent(name, nm);
        t_memcpy(sec + off, nm, 11);
    }
    return sec_write(lba, sec) ? 0 : -1;
}

int fat_copy(const char *from, const char *to) {
    void  *src = 0;
    UINTN  len = 0;
    UINT32 cl, first = 0, last = 0, done = 0;
    char   buf[TND_MAX_PATH];
    char   name[16];
    UINTN  i, lastSep = 0, l;
    UINT32 parentClus = 0;
    int    parentIsRoot = 1;
    FAT_DIRENT e;
    UINT32 clBytes;

    if (!gMounted) return -1;
    if (fat_read_alloc(from, &src, &len) != 0) return -1;
    if (path_lookup(to, &e, 0, 0, 0, 0)) { kfree(src); return -1; }

    fat_resolve(to, buf, sizeof(buf));
    l = t_strlen(buf);
    for (i = 0; i < l; i++) if (buf[i] == 92) lastSep = i;
    {
        UINTN j = 0;
        for (i = lastSep + 1; buf[i] && j + 1 < sizeof(name); i++) name[j++] = buf[i];
        name[j] = 0;
    }
    if (lastSep == 0) { parentClus = (gV.type == 32) ? gV.rootClus : 0; parentIsRoot = 1; }
    else {
        buf[lastSep] = 0;
        if (!path_lookup(buf, &e, 0, 0, 0, 0) || !(e.Attr & ATTR_DIR)) { kfree(src); return -1; }
        parentClus = dirent_cluster(&e);
        parentIsRoot = 0;
    }

    clBytes = gV.spc * gV.bps;
    while (done < (UINT32)len) {
        UINT32 take = (UINT32)len - done;
        UINT32 s;
        if (take > clBytes) take = clBytes;
        cl = chain_append(last);
        if (!cl) { if (first) free_chain(first); kfree(src); return -1; }
        if (!first) first = cl;
        last = cl;
        for (s = 0; s < gV.spc && (s * gV.bps) < take; s++) {
            UINT32 n = take - s * gV.bps;
            if (n > gV.bps) n = gV.bps;
            t_memzero(gSec, 512);
            t_memcpy(gSec, (UINT8 *)src + done + s * gV.bps, n);
            if (!sec_write(cl_to_lba(cl) + s, gSec)) { free_chain(first); kfree(src); return -1; }
        }
        done += take;
    }

    if (!dir_add(parentClus, parentIsRoot, name, ATTR_ARCH, first, (UINT32)len)) {
        if (first) free_chain(first);
        kfree(src);
        return -1;
    }
    kfree(src);
    gFreeValid = 0;
    return 0;
}

/* ------------------------------------------------------------ 自检 */
/* 建 / 写 / 读回 / 比对 / 删掉。没有 RTC 也没关系，这里不依赖时间。 */
int fat_selftest(void) {
    static const char kText[] = "TNDDOS fat self-test payload. 0123456789";
    static const char kPath[] = "\\TNDFAT.TMP";
    char  rb[128];
    UINTN n = 0;
    int   ok = 1;

    if (!gMounted) return 0;

    fat_unlink(kPath);

    /* 直接用 fat_copy 的写路径造一个文件：先创建一个空的，再写 */
    {
        UINT32 cl = alloc_cluster();
        UINT8  sec[512];
        UINT32 parentClus = (gV.type == 32) ? gV.rootClus : 0;
        if (!cl) return 0;
        t_memzero(sec, 512);
        t_memcpy(sec, kText, sizeof(kText) - 1);
        if (!sec_write(cl_to_lba(cl), sec)) { free_chain(cl); return 0; }
        if (!dir_add(parentClus, 1, "TNDFAT.TMP", ATTR_ARCH, cl, (UINT32)(sizeof(kText) - 1))) {
            free_chain(cl);
            return 0;
        }
    }

    if (fat_read_text(kPath, rb, sizeof(rb), &n) != 0) ok = 0;
    if (ok && (n != sizeof(kText) - 1 || t_strcmp(rb, kText) != 0)) ok = 0;

    fat_unlink(kPath);
    if (fat_exists(kPath)) ok = 0;

    log_kv_u64("fat.selftest", (UINT64)(ok ? 1 : 0));
    return ok;
}
/* ------------------------------------------------------------ 目录枚举 */
/* 给 api.c 的 findfirst/findnext 用。按序号取目录里的第 n 个条目。
 * 每次调用走一遍目录 —— O(n^2)，但一次扫描最多 256 项，代价可以忽略，
 * 换来的是不需要维护任何句柄状态。 */
typedef struct {
    int     want;
    int     idx;
    char   *name;
    UINTN   cap;
    UINT32  attr;
    UINT32  size;
    int     hit;
} ENUM_CTX;

static int enum_cb(const FAT_DIRENT *e, UINT64 lba, UINT32 off, void *ctx) {
    ENUM_CTX *k = (ENUM_CTX *)ctx;
    (void)lba; (void)off;
    if (e->Name[0] == DIRENT_END)  return 1;
    if (e->Name[0] == DIRENT_FREE) return 0;
    if (e->Attr == ATTR_LFN)       { lfn_take(e); return 0; }
    if (e->Attr & ATTR_VOLUME)     { lfn_reset(); return 0; }
    if (k->idx++ < k->want) { lfn_reset(); return 0; }

    {
        char shortName[16];
        const char *show;
        name_from_dirent(e, shortName, sizeof(shortName));
        show = (gLfnLen > 0) ? gLfn : shortName;
        t_strncpy(k->name, show, k->cap);
        lfn_reset();
    }
    k->attr = e->Attr;
    k->size = e->FileSize;
    k->hit  = 1;
    return 1;
}

int fat_enum(const char *dirPath, int index, char *name, UINTN nameCap,
             UINT32 *attrOut, UINT32 *sizeOut) {
    char   buf[TND_MAX_PATH];
    FAT_DIRENT e;
    UINT32 dirClus;
    int    isRoot;
    ENUM_CTX k;

    if (!gMounted || !name || nameCap < 2) return 0;
    if (!dirPath || !*dirPath) fat_resolve("", buf, sizeof(buf));
    else                       fat_resolve(dirPath, buf, sizeof(buf));

    if (buf[0] == 92 && buf[1] == 0) {
        dirClus = (gV.type == 32) ? gV.rootClus : 0;
        isRoot = 1;
    } else {
        if (!path_lookup(buf, &e, 0, 0, 0, 0) || !(e.Attr & ATTR_DIR)) return 0;
        dirClus = dirent_cluster(&e);
        isRoot = 0;
    }

    k.want = index; k.idx = 0; k.name = name; k.cap = nameCap;
    k.attr = 0; k.size = 0; k.hit = 0;
    if (!dir_walk(dirClus, isRoot, enum_cb, &k)) return 0;
    if (!k.hit) return 0;
    if (attrOut) *attrOut = k.attr;
    if (sizeOut) *sizeOut = k.size;
    return 1;
}

/* ------------------------------------------------------------ 按需挂载
 *
 * 判据是「块设备数量变没变」，不是「挂过卷没有」—— vfs_init 早就把
 * gMounted 置成 1，按后者早退的话，后来出现的块设备永远进不了卷表。
 *
 * 前提：fat_mount_into() 不碰 gV，所以挂多少块设备都不影响「当前卷」。 */
int fat_mount_any(void) {
    int bi, bn, i;

    bn = blk_count();
    if (gMounted && gVolCount > 0 && bn <= gMountedBlk) return 1;
    gMountedBlk = bn;

    /* **如果现在有分区了，就把之前挂的「整盘」丢掉重扫。**
     *
     * 执行顺序是这样的：
     *   1. vfs_init 时块设备已经是 1 块盘 -> 兜底把整盘挂成 C:
     *   2. kernel 里 DP.TNX 跑起来 -> 注册 P0（分区）
     *   3. 再调这个函数 -> 如果不丢弃，C: 是整盘、D: 是 P0，
     *      两个盘符指向同一份文件系统。实测就是这样。
     *
     * 丢弃之后重扫，就只剩分区。代价是 vol 0 的 cwd/缓存要重建 ——
     * 而这一步本来就在启动早期，还没有任何句柄引用它们。 */
    {
        int havePart = 0, i2;
        for (i2 = 0; i2 < bn; i2++) if (blk_is_partition(i2)) { havePart = 1; break; }
        if (havePart) {
            int anyPart = 0;
            for (i2 = 0; i2 < gVolCount; i2++)
                if (blk_is_partition(gVols[i2].blk)) { anyPart = 1; break; }
            if (!anyPart) {
                log_puts("[log] fat: partitions appeared, dropping whole-disk mount\r\n");
                gVolCount = 0;
                gCur = -1;
                gMounted = 0;
                vol_reset_caches();
            }
        }
    }

    /* **两遍：先挂分区，一个分区都没挂上才挂整盘。**
     *
     * 一块有分区表的盘，它的分区才是「卷」，整盘本身不是。不分两遍的话
     * 会出现：兜底在 LBA 2048 找到分区、DP.TNX 又把同一个分区注册成子
     * 设备 —— 同一份文件系统被挂两次，C: 和 D: 指向同一个目录。
     *
     * 实测就是那样：D: 下 dir 出来的是 C: 的文件。 */
    for (int pass = 0; pass < 2; pass++) {
        for (bi = 0; bi < bn; bi++) {
            int already = 0;
            if (gVolCount >= TND_MAX_VOL) break;
            if (pass == 0 && !blk_is_partition(bi)) continue;
            if (pass == 1 && blk_is_partition(bi))   continue;
            if (pass == 1 && gVolCount > 0) break;   /* 分区已挂上，整盘不挂 */
            for (i = 0; i < gVolCount; i++)
                if (gVols[i].ok && gVols[i].blk == bi) { already = 1; break; }
            if (already) continue;
            if (!fat_mount_into(bi, &gVols[gVolCount])) continue;
            gVolCount++;
        }
    }

    /* 启动卷调到 0 号位：块设备枚举顺序不等于固件选中的启动盘。 */
    if (gVolCount > 1) {
        int boot = -1;
        for (i = 0; i < gVolCount; i++) {
            gCur = -1;
            fat_use(i);
            if (fat_exists("\\EFI\\TNDOS")) { boot = i; break; }
        }
        if (boot > 0) {
            FAT_VOL tmp = gVols[0];
            gVols[0]    = gVols[boot];
            gVols[boot] = tmp;
        }
    }

    if (gVolCount > 0) { gCur = -1; fat_use(0); gMounted = 1; }
    vol_reset_caches();
    return gMounted;
}
