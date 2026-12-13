/* ============================================================================
 * TNDDOS — 驱动加载器（M4 起点）
 *
 * 语义按方案：   DEVICE=<文件>   ≈   UEFI Shell 的   load fs0:\<文件>
 * 也就是：把该文件当 UEFI 映像读进来 -> LoadImage -> StartImage。
 *
 * 几点实现上的注意：
 *   1) 路径走 VFS，所以 DOS 路径语义（\ / . .. / 驱动器）都能用。
 *   2) 只写文件名的（DEVICE=VGA.EFI）先去 \EFI\TNDOS\DRIVERS\ 找，
 *      找不到再当相对路径算 —— 这是 TNDDOS 的约定。
 *   3) 用内存缓冲 LoadImage 时固件不会把设备句柄带下去，必须显式补上，
 *      否则驱动自己 HandleProtocol 会拿到 NULL（这点 M0 就踩过）。
 *   4) 映像缓冲故意不释放：留着最保险，代价是每个驱动几十 KB。
 *   5) 驱动加载失败绝不能让系统起不来 —— 记一笔，继续。
 * ==========================================================================*/
#include "tnd.h"
#include "tnx.h"       /* TNX_MAGIC —— 用来判断驱动是不是 TNX */

typedef struct {
    int        used;
    char       path[TND_MAX_PATH];
    EFI_HANDLE handle;
    void      *imageBuf;
    UINTN      imageSize;
    int        staged;      /* 1 = 映像已读进内存，还没开始跑 */
    int        claimed;     /* 1 = 阶段 A 调过 tnx_devices()，等阶段 B 调 tnx_main() */
    UINT64     tBase;       /* 认领时的映像基址（阶段 B 要在同一个窗口里再进一次） */
    UINT64     tEntry;      /* 认领时的入口地址 */
    EFI_STATUS loadStatus;
    EFI_STATUS startStatus;
} TND_DRIVER;

static TND_DRIVER gDrv[TND_MAX_DRIVERS];

/* ---------------------------------------------- 已登记的驱动（v2.5 驱动模型）
 *
 * **这和上面那个 gDrv 不是一回事**，两个概念别混：
 *   gDrv      记「加载过哪些驱动文件」—— 路径、状态、加载次数
 *   gDrvDesc  记「有哪些驱动登记了自己」—— 这是驱动模型的表
 *
 * 驱动是常驻的（住在 TNX_DRIVER_BASE 那个窗口），所以这里存的指针
 * **一直有效** —— 程序加载时只清程序窗口，碰不到驱动窗口。 */
void drv_scan(void);   /* 定义在下面，先声明 */

#define TND_MAX_DRV_DESC 16
static const TND_DRIVER_DESC *gDrvDesc[TND_MAX_DRV_DESC];
static int gDrvDescCount = 0;

/* 驱动登记自己。
 *
 * **名字重复返回失败，不静默覆盖** —— 覆盖会让「到底哪个在生效」变成一件
 * 说不清的事，而那是 bug 的温床。宁可拒绝加载，也不猜。 */
int drv_register(const TND_DRIVER_DESC *d) {
    if (!d || !d->Name) return -1;

    /* **必须登记自驱动窗口。** 这不是洁癖，理由是硬的：
     * 程序窗口里跑的 TNX 返回之后，下一个程序加载时会**把整个程序窗口清零**，
     * 那时候这里存下的指针就悬空了 —— 而症状是「某个驱动偶尔发疯」，极难查。
     *
     * 顺带把驱动模型的规矩钉死：**驱动住在驱动窗口，程序住在程序窗口。** */
    {
        UINT64 a = (UINT64)(UINTN)d;
        if (a < TNX_DRIVER_BASE || a >= TNX_DRIVER_BASE + TNX_WINDOW_SIZE) {
            log_puts("[log] drv: descriptor is not in the driver window\r\n");
            return -5;
        }
    }
    /* **一个槽只能住一个驱动。**
     *
     * 踩过的坑：所有驱动都链到同一个基址 0x2000000，加载第二个就把第一个
     * 整段覆盖了。症状是「调用第一个驱动的回调时跳到一段函数序言上」
     * （实测 RIP = 0x20ECD834**E5894855**，而 55 48 89 E5 正是 push rbp; mov rbp,rsp），
     * 完全看不出和「加载了第二个驱动」有任何关系。
     *
     * 所以按槽查重：同一个 1 MiB 槽里已经有驱动，直接拒绝。 */
    {
        static UINT8 slotUsed[TNX_DRIVER_SLOTS];
        UINT64 a    = (UINT64)(UINTN)d;
        UINTN  slot = (UINTN)((a - TNX_DRIVER_BASE) / TNX_DRIVER_SLOT_SIZE);
        if (slot < TNX_DRIVER_SLOTS) {
            if (slotUsed[slot]) {
                log_puts("[log] drv: DUPLICATE window slot "); log_u64((UINT64)slot);
                log_puts(" -- refusing (base collision)\r\n");
                return -6;
            }
            slotUsed[slot] = 1;
        }
    }

    if (d->StructSize < sizeof(TND_DRIVER_DESC)) {
        log_puts("[log] drv: descriptor too small (old driver header?)\r\n");
        return -2;
    }
    for (int i = 0; i < gDrvDescCount; i++) {
        if (!t_stricmp(gDrvDesc[i]->Name, d->Name)) {
            log_puts("[log] drv: duplicate driver name: "); log_puts(d->Name); log_puts("\r\n");
            return -3;
        }
    }
    if (gDrvDescCount >= TND_MAX_DRV_DESC) return -4;

    gDrvDesc[gDrvDescCount++] = d;
    log_puts("[log] drv: registered \""); log_puts(d->Name);
    log_puts("\"  type="); log_u64(d->Type);
    log_puts("  total="); log_u64((UINT64)gDrvDescCount); log_puts("\r\n");

    /* 新驱动马上见一眼已有设备 —— 不等下一次扫描 */
    drv_scan();
    return 0;
}

int drv_desc_count(void) { return gDrvDescCount; }

/* ------------------------------------------------- 已知设备（内置）
 *
 * 这些是**板上就有、但枚举不出来**的东西：8042 键盘控制器、PIT、串口……
 * PCI 设备将来由 PCI 总线驱动枚举，不走这张表。
 *
 * PS/2 的 Base 是**数据端口号**（0x60），Size 是端口数（2：0x60 和 0x64）。 */
/* **用指定初始化，不用位置初始化** —— TND_DEVICE 是会长的（刚加了 Class），
 * 位置初始化在加字段时会静默错位，而且报的错跟真正的原因隔着十万八千里
 * （这次是 "'PS2'" 被塞进 u32 字段）。 */
static const TND_DEVICE gBuiltin[] = {
    {
        .StructSize = sizeof(TND_DEVICE),
        .Type       = TND_DRV_INPUT,
        .Base       = 0x60,          /* 8042 数据端口 */
        .Size       = 2,             /* 0x60 和 0x64 */
        .Name       = "PS2",
    },
};
#define TND_BUILTIN_COUNT ((int)(sizeof(gBuiltin) / sizeof(gBuiltin[0])))

/* ------------------------------------------------------------ 绑定实例
 *
 * 一个「驱动 x 设备」的组合。**状态挂在 ctx 上**，不放全局变量 ——
 * 一个驱动可能绑多个设备，全局变量会让它们互相打架。 */
typedef struct {
    const TND_DRIVER_DESC *desc;
    const TND_DEVICE      *dev;
    void                  *ctx;     /* 驱动自己填的实例指针 */
} TND_BINDING;

#define TND_MAX_BINDINGS 16
static TND_BINDING gBind[TND_MAX_BINDINGS];
static int gBindCount = 0;

int drv_binding_count(void) { return gBindCount; }

const TND_DRIVER_DESC *drv_binding_desc(int i) {
    return (i >= 0 && i < gBindCount) ? gBind[i].desc : 0;
}
const TND_DEVICE *drv_binding_dev(int i) {
    return (i >= 0 && i < gBindCount) ? gBind[i].dev : 0;
}
void *drv_binding_ctx(int i) {
    return (i >= 0 && i < gBindCount) ? gBind[i].ctx : 0;
}

/* 把这个设备交给一个驱动试试。
 * probe 说不认领 -> 什么都不做（**不算失败**，一个设备本来就可能没驱动认）。 */
static int offer(const TND_DRIVER_DESC *d, const TND_DEVICE *dev) {
    void *ctx;

    if (!d->probe || !d->attach) return 0;
    if (!d->probe(dev)) return 0;

    /* **认领之前，先把固件的驱动从这个设备上摘掉。**
     *
     * Boot Services 还活着时固件的驱动仍然拥有设备 —— 两边抢同一个硬件的
     * 症状千奇百怪（键盘只剩最后一个字符、USB 完成事件被顶掉、控制器转不出去）。
     * **驱动认领设备的那一刻，就是该把它拿过来的时候。**
     *
     * 靠 Vendor 判断是不是 PCI 设备（内置设备 Vendor 为 0）。
     * 摘不到（本来就没驱动）不算错。 */
    if (dev->Vendor != 0) {
        int ndis = pci_disown((int)dev->Bus, (int)dev->Dev, (int)dev->Fun);
        log_puts("[log] drv: pci_disown for "); log_puts(dev->Name);
        log_puts(" -> "); log_u64((UINT64)(ndis < 0 ? 0 : ndis)); log_puts(" driver(s)\r\n");
    }

    if (gBindCount >= TND_MAX_BINDINGS) {
        log_puts("[log] drv: too many bindings\r\n");
        return -1;
    }

    ctx = d->attach(dev);
    if (!ctx) {
        /* **认领了但初始化失败要吭声** —— 静默地把设备放着不管，
         * 症状是「设备明明在，就是不能用」，最难查。 */
        log_puts("[log] drv: attach FAILED for \"");
        log_puts(d->Name); log_puts("\" on "); log_puts(dev->Name); log_puts("\r\n");
        return -1;
    }

    gBind[gBindCount].desc = d;
    gBind[gBindCount].dev  = dev;
    gBind[gBindCount].ctx  = ctx;
    gBindCount++;

    log_puts("[log] drv: bound \""); log_puts(d->Name);
    log_puts("\" -> "); log_puts(dev->Name);
    log_puts("  bindings="); log_u64((UINT64)gBindCount); log_puts("\r\n");
    return 1;
}

/* 把已知设备过一遍，让每个已登记的驱动认领。
 *
 * **驱动登记之后要再扫一次** —— 否则后登记的驱动永远看不到已有的设备。
 * 这是驱动模型的标准做法（EDK II 的 ConnectController 是同一个意思）。 */
/* 把**所有已知设备**过一遍：内置的（8042 之类）和 PCI 的。
 * device_count/device_at 把两个来源抹平，扫描逻辑只写一份。 */
static int  device_count(void) { return TND_BUILTIN_COUNT + pci_device_count(); }
static const TND_DEVICE *device_at(int i) {
    if (i < TND_BUILTIN_COUNT) return &gBuiltin[i];
    return pci_device(i - TND_BUILTIN_COUNT);
}

void drv_scan(void) {
    for (int i = 0; i < gDrvDescCount; i++) {
        for (int j = 0; j < device_count(); j++) {
            /* 已经绑过的组合不再试 —— 否则每次扫描都会重复 attach */
            int seen = 0;
            const TND_DEVICE *dev = device_at(j);
            if (!dev) continue;
            for (int k = 0; k < gBindCount; k++)
                if (gBind[k].desc == gDrvDesc[i] && gBind[k].dev == dev) { seen = 1; break; }
            if (seen) continue;
            offer(gDrvDesc[i], dev);
        }
    }
}

const TND_DRIVER_DESC *drv_desc(int i) {
    return (i >= 0 && i < gDrvDescCount) ? gDrvDesc[i] : 0;
}
static int gCount = 0, gOk = 0, gFail = 0;

const TND_MODULE_DEF gModDrv = { "drv", "driver loader (DEVICE= -> LoadImage + StartImage)", drv_init };

int drv_init(void) {
    for (int i = 0; i < TND_MAX_DRIVERS; i++) gDrv[i].used = 0;
    gCount = gOk = gFail = 0;
    return 1;
}

int drv_count(void)    { return gCount; }
int drv_ok_count(void) { return gOk; }

static TND_DRIVER *record(const char *path) {
    TND_DRIVER *d;
    if (gCount >= TND_MAX_DRIVERS) return 0;
    d = &gDrv[gCount++];
    d->used = 1;
    t_strncpy(d->path, path, TND_MAX_PATH);
    d->handle = 0; d->imageBuf = 0; d->imageSize = 0;
    d->loadStatus = 0; d->startStatus = 0;
    return d;
}

/* 只给文件名时，先到系统驱动目录找 */
static int has_separator(const char *s) {
    for (; s && *s; s++) if (*s == '\\' || *s == '/') return 1;
    return 0;
}

/* ============================================================================
 * **两阶段加载：先全部读进内存，再逐个启动。**
 *
 * 驱动文件是从**固件的文件系统**里读的。第一个跑起来的块驱动会复位它自己
 * 的控制器，固件挂着的那个卷随即作废 —— 后面要打开的文件得到 EFI_MEDIA_CHANGED。
 *
 * 实测：VMware 与 VirtualBox 都是同一个文件（AHCI.TNX）、同一句话；把顺序
 * 换一下，失败的就变成另一个文件。跟虚拟化无关，纯粹是「谁先跑了」。
 *
 * 所以读和跑必须分开：drv_stage 只读，drv_start_all 才跑。
 * ==========================================================================*/

static EFI_STATUS drv_stage_1(const char *path);   /* 定义在下面 */

/* 这块机器上有没有这个 class 的 PCI 设备？（cls8 = class<<8 | subclass） */
static int pci_has_class(UINT32 cls8) {
    int i, n = pci_device_count();
    for (i = 0; i < n; i++) {
        const TND_DEVICE *dv = pci_device(i);
        if (!dv) continue;
        if ((((UINT32)dv->Class >> 8) & 0xFFFFu) == cls8) return 1;
    }
    return 0;
}

/* **按 class 按需加载。**
 *
 * cls8 != 0 时先看机器上有没有这种 PCI 设备；没有就直接跳过，连文件都不打开。
 * 于是 NVMe-only 的机器不会去读 AHCI.TNX —— 「谁先启动把固件卷弄没」这类
 * 顺序问题从源头消失，日志也干净（不再有 bound=0 的空驱动）。 */
EFI_STATUS drv_stage_class(const char *path, UINT32 cls8) {
    if (cls8 && !pci_has_class(cls8)) {
        log_puts("[log] drv: skip "); log_puts(path);
        log_puts(" -- no PCI device for class "); log_hex((UINT64)cls8);
        log_puts("\r\n");
        return EFI_SUCCESS;
    }
    return drv_stage_1(path);
}

/* 阶段一：读文件，不运行。 */
static EFI_STATUS drv_stage_1(const char *path) {
    char full[TND_MAX_PATH];
    char sizebuf[400];                 /* EFI_FILE_INFO 足够放下普通文件名 */
    EFI_FILE_INFO *fi = (EFI_FILE_INFO *)sizebuf;
    EFI_FILE_PROTOCOL *f = 0;
    TND_DRIVER *d;
    void *buf = 0;
    UINTN isz = sizeof(sizebuf), want, size = 0, total = 0;
    EFI_STATUS s, ss;

    while (*path == ' ') path++;
    if (!*path) return EFI_NOT_FOUND;

    if (!has_separator(path)) {
        t_strcpy(full, "\\EFI\\TNDOS\\DRIVERS\\");
        t_strncpy(full + t_strlen(full), path, TND_MAX_PATH - t_strlen(full));
    } else {
        t_strncpy(full, path, TND_MAX_PATH);
    }

    d = record(path);
    if (!d) { con_puts("          !! driver table full\r\n"); return EFI_OUT_OF_RESOURCES; }

    s = vfs_open(full, 0, &f);
    if (EFI_ERROR(s) || !f) {
        con_puts("          !! cannot open "); con_puts(full);
        con_puts("  ("); con_puts(vfs_efi_error(s)); con_puts(")\r\n");
        d->loadStatus = s;
        gFail++;
        log_puts("[log] drv open FAILED: "); log_puts(full);
        log_puts("  status="); log_u64((UINT64)s);
        log_puts("  kind="); log_puts(vfs_efi_error(s));
        log_puts("\r\n");
        return s;
    }

    s = f->GetInfo(f, &gEfiFileInfoGuid, &isz, sizebuf);
    if (EFI_ERROR(s)) {
        con_puts("          !! cannot read file info\r\n");
        f->Close(f); d->loadStatus = s; gFail++; return s;
    }
    size = (UINTN)fi->FileSize;
    if (size < 64) {
        con_puts("          !! file too small to be a PE image\r\n");
        f->Close(f); d->loadStatus = EFI_LOAD_ERROR; gFail++; return EFI_LOAD_ERROR;
    }

    if (EFI_ERROR(gEnv.BS->AllocatePool(EfiLoaderData, size, &buf)) || !buf) {
        con_puts("          !! out of memory\r\n");
        f->Close(f); d->loadStatus = EFI_OUT_OF_RESOURCES; gFail++; return EFI_OUT_OF_RESOURCES;
    }

    while (total < size) {
        want = size - total;
        ss = f->Read(f, &want, (UINT8 *)buf + total);
        if (EFI_ERROR(ss) || want == 0) break;
        total += want;
    }
    f->Close(f);
    if (total != size) {
        con_puts("          !! short read\r\n");
        log_kv_u64("drv.read.want", size);
        log_kv_u64("drv.read.got", total);
        gEnv.BS->FreePool(buf); d->loadStatus = EFI_LOAD_ERROR; gFail++; return EFI_LOAD_ERROR;
    }

    log_puts("[log] drv: "); log_puts(full); log_puts("  ");
    log_u64(total); log_puts(" bytes (staged)\r\n");

    d->imageBuf   = buf;
    d->imageSize  = total;
    d->loadStatus = EFI_SUCCESS;
    d->staged     = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS drv_run_record(TND_DRIVER *d);   /* 定义在下面 */

static int is_tnx(const TND_DRIVER *d) {
    return d->imageBuf && d->imageSize >= 8 &&
           *(const UINT64 *)d->imageBuf == TNX_MAGIC;
}

/* **阶段 A：只跑 EFI 驱动。**
 *
 * 文档：efidos.sys 里只列 EFI 驱动，由**固件**加载并运行。
 * 所以这里就是 LoadImage + StartImage，一次做完，我们不写这些驱动。 */
void drv_start_efi(void) {
    int i;
    for (i = 0; i < gCount; i++) {
        TND_DRIVER *d = &gDrv[i];
        if (!d->used || !d->staged) continue;
        if (is_tnx(d)) continue;        /* TNX 驱动留到退出步骤 */
        drv_run_record(d);
    }
}

/* **退出步骤：TNX 驱动静默载入，只认领。**
 *
 * 映像进自己的窗口就不再移动；阶段 B 用 tnx_resume() 在同一个窗口里
 * 再进一次入口，那次走 tnx_main()。此时固件还在 —— 认领要读的东西
 * （BlockIO / 分区表 / 设备路径）都能拿到。 */
void drv_claim_all(void) {
    int i;
    for (i = 0; i < gCount; i++) {
        TND_DRIVER *d = &gDrv[i];
        int code = 0;
        EFI_STATUS s;
        void *buf;

        if (!d->used || !d->staged) continue;
        if (!is_tnx(d)) continue;

        buf = d->imageBuf;
        log_puts("[log] drv: claim "); log_puts(d->path); log_puts("\r\n");

        d->staged   = 0;
        d->imageBuf = 0;
        s = tnx_image(d->path, buf, d->imageSize, &code, 0);
        d->claimed    = 1;
        /* **记下这个驱动自己的窗口和入口。**
         *
         * 全局的 last_base/last_entry 只保留最后载入的那一个 —— 四个驱动
         * 认领完之后它指向 AHCI，用它 resume 会让四个驱动全跑成 AHCI。
         * 所以每个记录必须自己存一份。 */
        d->tBase      = tnx_last_base();
        d->tEntry     = tnx_last_entry();
        d->loadStatus = s;
        log_puts("[log] drv:   window="); log_hex(d->tBase);
        log_puts(" entry="); log_hex(d->tEntry); log_puts("\r\n");

        /* **「这不是驱动」要当成结论，不是当成错误。**
         *
         * 普通 TNX 被写进 DEVICE= 时，SDK 的缺省 tnx_devices 会打一行说明
         * 并返回 TND_CLAIM_NOT_A_DRIVER —— 那是「别管我」，不是「我坏了」。
         * 于是这里把它从启动列表里摘掉：不认领、阶段 B 也不运行。 */
        if (code == TND_CLAIM_NOT_A_DRIVER) {
            /* **它自己说「我是 APP，把我释放掉」。**
             *
             * 和 PE 头那段 stub 一个道理：程序自己说明身份，再请系统回收。
             * 这里照办：窗口清零、记录从启动列表里摘掉。
             *
             * 注意这不记进 gFail —— 它不是失败，是「放错了地方」。 */
            d->claimed = 0;
            if (d->tBase && d->imageSize) {
                t_memzero((void *)(UINTN)d->tBase, (UINTN)d->imageSize);
            }
            d->tBase = 0; d->tEntry = 0;
            log_puts("[log] drv: "); log_puts(d->path);
            log_puts(" is an APP -- image released, dropped from the boot list\r\n");
        }
        log_kv_u64("drv.claim.rc", (UINT64)code);
    }
}

/* 阶段二：跑一条记录。 */
static EFI_STATUS drv_run_record(TND_DRIVER *d) {
    void *buf = d->imageBuf;
    UINTN total = d->imageSize;
    EFI_HANDLE h = 0;
    EFI_STATUS s, ss;

    if (!d->used) return EFI_SUCCESS;

    /* **阶段 B 的入口。** 阶段 A 载入并认领过的，这里不读文件、不搬段，
     * 直接再进一次入口 —— SDK 会派到 tnx_main()。 */
    if (d->claimed) {
        int code = 0;
        EFI_STATUS rs;
        d->claimed = 0;
        log_puts("[log] drv: run "); log_puts(d->path); log_puts(" (stage B)\r\n");
        rs = tnx_resume_at(d->tBase, d->tEntry, &code);
        d->startStatus = rs;
        d->handle = (EFI_HANDLE)1;
        if (EFI_ERROR(rs)) { gFail++; return rs; }
        gOk++;
        return EFI_SUCCESS;
    }

    if (!d->staged) return EFI_SUCCESS;
    d->staged = 0;

    /* ==== 是 TNX 就走 TNX 加载器，**不走固件** ====
     * **按内容判断，不按扩展名。** 扩展名是给人看的，魔术字才是事实。
     * 映像已经在内存里，直接交给 tnx_image —— 它接管这块缓冲。 */
    if (total >= 8 && *(const UINT64 *)buf == TNX_MAGIC) {
        int code = 0;
        log_puts("[log] drv: TNX magic -> TNX loader (from memory)\r\n");
        d->imageBuf = 0;
        s = tnx_image(d->path, buf, total, &code, 0);
        d->loadStatus  = s;
        d->startStatus = s;
        d->handle = (EFI_HANDLE)1;
        if (EFI_ERROR(s)) { gFail++; return s; }
        gOk++;
        return EFI_SUCCESS;
    }

    /* ==== 不是 TNX：这一步就是 "load fs0:\xxx.efi" ==== */
    s = gEnv.BS->LoadImage(0, gEnv.ImageHandle, 0, buf, total, &h);
    d->loadStatus = s;
    if (EFI_ERROR(s) || !h) {
        con_puts("          !! LoadImage failed: "); con_puts(vfs_efi_error(s)); con_puts("\r\n");
        log_puts("[log] drv LoadImage status = "); log_hex((UINT64)s); log_puts("\r\n");
        gEnv.BS->FreePool(buf); d->imageBuf = 0; gFail++;
        return s;
    }

    {
        EFI_LOADED_IMAGE_PROTOCOL *li = 0;
        if (!EFI_ERROR(gEnv.BS->HandleProtocol(h, &gEfiLoadedImageProtocolGuid, (void **)&li)) && li)
            li->DeviceHandle = gEnv.EspHandle;
    }

    ss = gEnv.BS->StartImage(h, 0, 0);
    d->startStatus = ss;
    d->handle = h;

    if (EFI_ERROR(ss)) {
        con_puts("          !! driver entry returned: "); con_puts(vfs_efi_error(ss)); con_puts("\r\n");
        gFail++;
        return ss;
    }

    con_puts("          loaded "); con_u64(total); con_puts(" bytes, entry returned EFI_SUCCESS\r\n");
    gOk++;
    return EFI_SUCCESS;
}

/* 跑掉所有已经 stage 过的记录，按配置里的顺序。 */
EFI_STATUS drv_start_all(void) {
    for (int i = 0; i < gCount; i++) drv_run_record(&gDrv[i]);
    return EFI_SUCCESS;
}

EFI_STATUS drv_stage(const char *path) { return drv_stage_1(path); }

/* 单个文件：读 + 立刻跑（shell 的 LOAD 命令用）。 */
EFI_STATUS drv_load(const char *path) {
    EFI_STATUS s = drv_stage(path);
    if (EFI_ERROR(s)) return s;
    return drv_start_all();
}

void drv_report(void) {
    con_puts("\r\n  Drivers (");
    con_u64((UINT64)gCount); con_puts(" total: "); con_u64((UINT64)gOk);
    con_puts(" ok, "); con_u64((UINT64)gFail); con_puts(" failed)\r\n");

    if (!gCount) { con_puts("    (none)\r\n"); return; }

    for (int i = 0; i < gCount; i++) {
        TND_DRIVER *d = &gDrv[i];
        if (!d->used) continue;
        con_puts("    ");
        if (!d->handle)                            con_puts("LOAD-FAIL ");
        else if (EFI_ERROR(d->startStatus))        con_puts("ENTRY-FAIL");
        else                                       con_puts("OK        ");
        con_puts(d->path);
        con_puts("   ");
        con_u64((UINT64)d->imageSize);
        con_puts(" bytes\r\n");
    }

    /* ---- 已登记的驱动（v2.5 驱动模型）
     * 和上面那段不是一回事：上面是「加载过哪些驱动文件」，
     * 这里是「有哪些驱动登记了自己、认领了什么」。 */
    con_puts("\r\n  Registered (");
    con_u64((UINT64)gDrvDescCount); con_puts(" driver"); if (gDrvDescCount != 1) con_puts("s");
    con_puts(", "); con_u64((UINT64)gBindCount); con_puts(" binding"); if (gBindCount != 1) con_puts("s");
    con_puts(")\r\n");

    if (!gDrvDescCount) {
        con_puts("    (none)\r\n");
    } else {
        for (int i = 0; i < gDrvDescCount; i++) {
            int n = 0;
            for (int k = 0; k < gBindCount; k++) if (gBind[k].desc == gDrvDesc[i]) n++;
            con_puts("    "); con_puts(gDrvDesc[i]->Name);
            con_puts("   type="); con_u64(gDrvDesc[i]->Type);
            con_puts("   bound="); con_u64((UINT64)n);
            con_puts("\r\n");
        }
        for (int i = 0; i < gBindCount; i++) {
            con_puts("      -> "); con_puts(gBind[i].dev->Name);
            con_puts("   ctx="); con_hex((UINT64)(UINTN)gBind[i].ctx);
            con_puts("\r\n");
        }
    }
    log_kv_u64("drv.count", (UINT64)gCount);
    log_kv_u64("drv.ok", (UINT64)gOk);
    log_kv_u64("drv.fail", (UINT64)gFail);
}
