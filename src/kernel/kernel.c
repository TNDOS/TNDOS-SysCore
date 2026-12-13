/* ============================================================================
 * TNDDOS kernel entry -- kernel.efi
 * Positioned like IO.SYS in MS-DOS.
 *
 * Boot order:
 *   1) set up runtime environment / logging
 *   2) locate the ESP
 *   3) init kernel modules in dependency order (vfs -> pmm -> heap -> drv -> conf)
 *   4) subsystem self-tests: PMM page read/write, heap alloc/free
 *   5) efidos.sys (system config, first) -> config.sys (user config)
 *   6) start the Shell, which runs autoexec.bat last
 * ==========================================================================*/
#include "tnd.h"

/* 帧缓冲 WC 的结果，留给 shell 再打一次（启动时那一行会被后面的输出顶掉）。 */
static int    gFbWcOk = -1;      /* -1 未测，0 关闭，1 开启 */
static UINT64 gFbB0 = 0, gFbB1 = 0;

void fb_wc_report(void) {
    if (gFbWcOk < 0) return;
    con_puts("  fb: WC ");
    con_puts(gFbWcOk ? "ON " : "** OFF ** ");
    con_puts(" 4MiB "); con_u64(gFbB0);
    con_puts(" -> "); con_u64(gFbB1); con_puts(" ticks");
    if (!gFbWcOk) con_puts("   (MTRR refused; framebuffer uses big pages)");
    con_puts("\r\n");
}

static void kernel_banner(void) {
    con_puts("\r\n");
    con_puts("  ============================================================\r\n");
    con_puts("   " TND_NAME "  (" TND_ALIAS ")   Version " TND_VERSION "\r\n");
    con_puts("   UEFI DOS  --  second generation DOS\r\n");
    con_puts("  ============================================================\r\n");
}

static void show_chain(void) {
    con_puts("\r\n  [Boot chain]\r\n");
    con_puts("    UEFI Firmware\r\n");
    con_puts("      -> \\EFI\\BOOT\\BOOTX64.EFI   (initializer, ~PBR)\r\n");
    con_puts("      -> \\EFI\\TNDOS\\kernel.efi   (kernel, ~IO.SYS)   <== now\r\n");
    con_puts("      -> \\EFI\\TNDOS\\efidos.sys   (system config, first)\r\n");
    con_puts("      -> \\EFI\\TNDOS\\config.sys   (user config)\r\n");
    con_puts("      -> \\EFI\\TNDOS\\autoexec.bat (boot script, last)\r\n");
    con_puts("      -> Shell\r\n");
}

/* ============================================================================
 * ExitBootServices 之后的 Boot Services 桩表
 *
 * 退出之后，固件的服务表**和它指向的代码**全都没了 —— 那块内存已经还给系统。
 *
 * 我们之前只是把 gBsGone 置上，却没管 gEnv.BS 还指着那块被回收的内存。
 * 于是**任何一条漏掉的路径都会跳进去**：实测敲 DIR，
 *
 *     *** CPU EXCEPTION ***  vector 13  general protection
 *     RIP : 0x0000000000001001
 *
 * —— 一个既不在内核也不在驱动窗口里的离谱地址。
 *
 * **知道会失败的东西，应该干净地失败，而不是炸掉。**
 * 把整张表换成「什么都说 Unsupported」之后：
 *
 *   DIR / TYPE / FIND  -> VFS 报「找不到文件系统」，shell 继续活着
 *   其它漏网路径        -> 拿到一个干净的失败返回值
 *
 * 一路可查，比只剩一行地址强得多。
 * ==========================================================================*/
static EFI_STATUS gBsStubFn(void) { return EFI_UNSUPPORTED; }
static EFI_BOOT_SERVICES gStubBs;

/* ---------------------------------------------------------------- 能兑现的三格
 *
 * 桩表里大部分槽只能返回「不支持」—— 固件的代码真的没了，我们没法凭空造出
 * 一个 LoadImage 或者一个 SimpleFileSystem。
 *
 * 但**有三格我们真的能兑现**，把它们换成自己的实现，退出之后所有调用点
 * 自动转到我们这边，**一个调用点都不用改**：
 *
 *   AllocatePool  ->  kmalloc      （内核本来就有堆）
 *   FreePool      ->  kfree
 *   Stall         ->  t_delay_us   （已校准的 TSC）
 *
 * 这就是「写个模块在 exitboot 之后把空缺填上」：缺口不是靠改几十处代码补的，
 * 是靠**在这张表上换几个函数指针**补的。剩下的真补不了的（LoadImage、
 * LocateHandleBuffer、GetMemoryMap……）才如实返回不支持。
 *
 * 顺序也有意义：**这三格必须能兑现，否则内核自己就没法分配内存** ——
 * 而文件系统、目录枚举全都要分配。它们一塌，后面全完。 */
static EFI_STATUS EFIAPI bs_pool_alloc(UINT32 type, UINTN size, void **out) {
    void *p;
    (void)type;
    if (!out) return EFI_UNSUPPORTED;
    p = kmalloc(size ? (UINTN)size : 1);
    if (!p) return EFI_UNSUPPORTED;
    *out = p;
    return 0;
}
static EFI_STATUS EFIAPI bs_pool_free(void *p) { if (p) kfree(p); return 0; }
static EFI_STATUS EFIAPI bs_stall(UINTN us) { t_delay_us((UINT64)us); return 0; }

static void bs_install_takeover(void) {
    void **slot  = (void **)&gStubBs;
    UINTN   n    = sizeof(gStubBs) / sizeof(void *);
    /* Hdr 是 24 字节的数据（不是函数指针），前 3 个槽要跳过 */
    UINTN   first = sizeof(EFI_TABLE_HEADER) / sizeof(void *);
    UINTN   i;

    for (i = 0; i < n; i++) slot[i] = 0;
    for (i = first; i < n; i++) slot[i] = (void *)&gBsStubFn;

    /* **这三格我们真的能兑现** —— 换成真的。 */
    gStubBs.AllocatePool = bs_pool_alloc;
    gStubBs.FreePool     = bs_pool_free;
    gStubBs.Stall        = bs_stall;

    gEnv.BS = &gStubBs;

    log_puts("[log] takeover: AllocatePool/FreePool/Stall are ours now\r\n");
}

/* ============================================================================
 * ExitBootServices —— **不可逆的分界点**
 *
 * 成功之后固件的一切服务全部失效：ConIn / Stall / AllocatePool / 文件系统 /
 * LoadImage…… 处理器从此完全归我们。
 *
 * 所以这不是「调一个系统调用」那么简单 —— 它要先把**退出之后还要活着的东西**
 * 安顿好。按顺序四件事：
 *
 *   1  **显示控制台切到 fb 后端。**
 *      默认后端是 uefi(ConOut)，退出后立刻死。con_fb 自己往线性帧缓冲写像素，
 *      但它的 Init（LocateProtocol 拿 GOP + AllocatePool 影子缓冲）
 *      **必须在退出之前做完** —— 退出后没法再找协议、也没法再分配。
 *
 *   2  **校准时基**（t_time_init）。
 *      它内部要一次 BS->Stall 来量 TSC 频率。退出后没有 Stall，而 t_delay_us
 *      到处都要用。**必须在退出前校好**，否则所有等待循环都只剩空转。
 *
 *   3  **重取内存表 + ExitBootServices，失败就重试。**
 *      MapKey 在任何分配之后都会失效，所以规范要求循环重取内存表直到成功。
 *      失败不是错误，是「期间有人分配过，再来一次」。
 *      每次取表要**多留两个描述符的余量** —— GetMemoryMap 自己也会占内存。
 *
 * 返回值：0 = 成功（此时 gBsGone = 1），-1 = 失败（Boot Services 仍然可用）。
 * ==========================================================================*/
/* ============================================================================
 * 交接区 —— 跨 exitboot 的唯一合法载体
 *
 * 规则只有三条：
 *   1  只放 POD 数据，不放指针（引用别处必须用相对本块的偏移）
 *   2  同名槽位不许覆盖，重复就是失败
 *   3  每个槽位都要有人取走；边界处和阶段 B 结束时各记一次账
 *
 * 为什么不能放指针：边界之后固件的内存池全部作废，一个指向固件内存的指针
 * 在那边就是野指针 —— 而它不会当场崩，会在某个完全无关的时刻崩。
 *
 * 为什么放在内核自己的 .bss 里：内核映像的内存是我们自己的，exitboot 不会回收，
 * 也不用去求 PMM 分配。交接区要的是「地址不变」，这是最省事的做法。
 * ==========================================================================*/
#define TND_HO_SLOTS 16
#define TND_HO_MAX   1024
typedef struct {
    char   Tag[16];
    UINT32 Len;
    UINT32 Used;      /* 1 = 有人写了 */
    UINT32 Taken;     /* 1 = 有人取过 */
    UINT8  Data[TND_HO_MAX];
} TND_HO_SLOT;

static struct {
    UINT32 Magic, Version, Count;
    TND_HO_SLOT Slot[TND_HO_SLOTS];
} gHandoff;

int handoff_init(void) {
    t_memzero(&gHandoff, sizeof(gHandoff));
    gHandoff.Magic = 0x484F4E44u;   /* 'HOND' */
    gHandoff.Version = 1;
    return 1;
}

static TND_HO_SLOT *ho_find(const char *tag) {
    int i;
    for (i = 0; i < TND_HO_SLOTS; i++) {
        if (!gHandoff.Slot[i].Used) continue;
        if (!t_strcmp(gHandoff.Slot[i].Tag, tag)) return &gHandoff.Slot[i];
    }
    return 0;
}

int handoff_put(const char *tag, const void *src, UINT32 len) {
    int i;
    if (!tag || !*tag || !src || !len) return -1;
    if (t_strlen(tag) >= sizeof(gHandoff.Slot[0].Tag)) return -1;
    if (len > TND_HO_MAX) return -1;
    if (ho_find(tag)) return -2;                  /* 重名不覆盖 */
    for (i = 0; i < TND_HO_SLOTS; i++) {
        TND_HO_SLOT *s = &gHandoff.Slot[i];
        if (s->Used) continue;
        t_strcpy(s->Tag, tag);
        s->Len = len; s->Used = 1; s->Taken = 0;
        t_memcpy(s->Data, src, (UINTN)len);
        gHandoff.Count++;
        log_puts("[log] handoff: put "); log_puts(tag);
        log_puts("  "); log_u64((UINT64)len); log_puts(" bytes\r\n");
        return 0;
    }
    return -3;                                    /* 表满 */
}

int handoff_get(const char *tag, void *dst, UINT32 cap) {
    TND_HO_SLOT *s = ho_find(tag);
    if (!s || !dst) return -1;
    if (s->Len > cap) return -2;
    t_memcpy(dst, s->Data, (UINTN)s->Len);
    s->Taken = 1;
    log_puts("[log] handoff: get "); log_puts(tag);
    log_puts("  "); log_u64((UINT64)s->Len); log_puts(" bytes\r\n");
    return (int)s->Len;
}

/* 记账：谁留了东西没人取，就在这里说出来。 */
void handoff_sweep(const char *when) {
    int i;
    UINT32 left = 0;
    for (i = 0; i < TND_HO_SLOTS; i++) {
        TND_HO_SLOT *s = &gHandoff.Slot[i];
        if (!s->Used) continue;
        if (s->Taken) continue;
        left++;
        log_puts("[log] handoff: UNCLAIMED "); log_puts(s->Tag);
        log_puts("  "); log_u64((UINT64)s->Len); log_puts(" bytes\r\n");
    }
    log_puts("[log] handoff: sweep at "); log_puts(when);
    log_puts("  slots="); log_u64((UINT64)gHandoff.Count);
    log_puts("  unclaimed="); log_u64((UINT64)left); log_puts("\r\n");
}

UINT32 tnd_caps(void) {
    UINT32 c = 0;
    if (!gBsGone) c |= TND_CAP_FW_FS | TND_CAP_FW_POOL;
    c |= TND_CAP_FB;
    if (blk_count() > 0) c |= TND_CAP_BLK;
    c |= TND_CAP_HANDOFF;
    return c;
}

const void *tnd_fw_table(void) { return gBsGone ? 0 : (const void *)gEnv.ST; }
void       *tnd_fw_image_handle(void) { return gBsGone ? 0 : (void *)gEnv.ImageHandle; }

int boot_exit(void) {
    EFI_STATUS st = EFI_DEVICE_ERROR;      /* 只是初值；循环里会被覆盖 */
    void  *map  = 0;
    UINTN  descSize = 0;
    UINTN  mapCap = 0;
    UINT32 descVer = 0;
    int    tries;

    if (gBsGone) return 0;
    if (!gEnv.BS || !gEnv.BS->ExitBootServices) return -1;

    /* **每一步都记一行。** 这个函数卡住过一次，而里面一行日志都没有 ——
     * 结果只能猜。加了这些之后，卡在哪一步是串口上直接看得到的。 */
    log_puts("[log] boot_exit: begin\r\n");

    /* 1  显示控制台切到 fb 后端（它自己往帧缓冲写，不经过固件）。 */
    if (!con_select("fb")) {
        log_puts("[log] boot_exit: no fb console -- refusing to exit\r\n");
        return -1;
    }
    log_puts("[log] boot_exit: console is ours (fb)\r\n");

    /* **帧缓冲标 WC + 当场量一次。**
     *
     * 真机上「慢」有两层原因，必须分开量：
     *   1  帧缓冲是 UC —— 每像素一次总线事务，滚屏到秒级（MTRR 解决）
     *   2  已经是 WC，但字形绘制太贵（我们刚把内循环的除法拿掉了）
     * 这里量的是「4 MiB 顺序写」的 TSC 增量，前后对比就是 WC 的收益。
     *
     * 必须在 fb 后端接管之后 —— 之前 gFb 还没初始化，量出来是 0。 */
    {
        UINT64 before, after;
        int wc;

        before = fb_bench();              /* 还没开 WC */

        /* **先试 MTRR；被拒就换 PAT。**
         *
         * MTRR 要求范围是 2 的幂、且不能盖到普通内存 —— 真机常常两条都不满足
         * （QEMU 里就是被拒的：fb.wc = 1）。PAT 只改我们自己页表里那几页，
         * 没有这些约束，所以它是主路，MTRR 只是便宜的优先尝试。 */
        wc = fb_set_wc(1);
        log_kv_u64("fb.mtrr", (UINT64)(wc == 0 ? 1 : 0));
        if (wc != 0) {
            UINT64 fbBase = 0, fbSize = 0;
            int infoOk = fb_info(&fbBase, &fbSize);
            log_kv_u64("fb.info", (UINT64)infoOk);
            log_kv_u64("fb.base", fbBase);
            log_kv_u64("fb.size", fbSize);
            if (infoOk && paging_map_wc(fbBase, fbSize))
                wc = 0;                   /* 用 PAT 办到了 */
        }

        after = fb_bench();               /* 开了之后 */

        log_kv_u64("fb.wc", (UINT64)(wc == 0 ? 1 : 0));
        log_kv_u64("fb.bench_before", before);
        log_kv_u64("fb.bench_after",  after);
        gFbWcOk = (wc == 0) ? 1 : 0;   /* 留给 shell 在提示符处再打一次 */
        gFbB0 = before; gFbB1 = after;

        /* **屏幕上给一行结论 + 毫秒。**
         *
         * 没有这一行，真机上「卡」就只能靠猜：是帧缓冲没开 WC（内存侧），
         * 还是字形绘制太贵（CPU 侧）。4 MiB 的写入耗时就是判据 ——
         * 滚一行大约是一次整屏的写入量，所以这个数字直接对应「滚起来多慢」。 */
        {
            UINT64 t0 = t_time_ms();
            fb_bench();
            {
                UINT64 ms = t_time_ms() - t0;
                con_puts("  fb: WC ");
                con_puts(wc == 0 ? "ON " : "** OFF ** ");
                con_puts(" 4MiB "); con_u64(before);
                con_puts(" -> "); con_u64(after); con_puts(" ticks, ");
                con_u64(ms); con_puts(" ms");
                if (wc != 0) con_puts("   (MTRR refused; framebuffer uses big pages)");
                con_puts("\r\n");
            }
        }
    }

    /* 2  时基必须在退出前校好。 */
    t_time_init();
    log_puts("[log] boot_exit: timer ready\r\n");

    /* 3  **只分配一次，然后「取表 -> 立刻调用」。**
     *
     * 两条规矩，都是踩出来的：
     *   1  取表和调用之间**一个字都不能输出** —— 打印会让 MapKey 失效
     *   2  **不要每轮都 AllocatePool/FreePool** —— 分配本身就在改内存图，
     *      于是每一轮的 key 都过期，永远对不上
     *
     * 原来这两条都违反了：con_puts(" C") 就夹在取表和调用之间，而且每轮
     * 重新分配一次缓冲。真机上表现就是屏幕上只有 A B C D、然后一直重试。 */
    {
        UINTN sz0 = 0, key0 = 0;

        gEnv.BS->GetMemoryMap(&sz0, 0, &key0, &descSize, &descVer);
        sz0 += descSize * 16;                 /* 留足：固件的事件/驱动可能还在加项 */
        map = 0;
        if (EFI_ERROR(gEnv.BS->AllocatePool(EfiLoaderData, sz0, &map)) || !map) {
            con_puts("\r\n  ** boot_exit: cannot allocate the memory-map buffer **\r\n");
            log_puts("[log] boot_exit: map buffer allocation FAILED\r\n");
            return -1;
        }
        mapCap = sz0;
        log_puts("[log] boot_exit: map buffer "); log_u64((UINT64)mapCap);
        log_puts(" bytes, calling ExitBootServices up to 32 times\r\n");
    }

    for (tries = 0; tries < 32; tries++) {
        UINTN sz = mapCap, key = 0;

        /* ---- 这两句之间什么都不做 ---- */
        st = gEnv.BS->GetMemoryMap(&sz, map, &key, &descSize, &descVer);
        if (!EFI_ERROR(st)) st = gEnv.BS->ExitBootServices(gEnv.ImageHandle, key);

        if (!EFI_ERROR(st)) {
            /* 成功。**从这里开始才允许输出。** */
            con_puts(" E");
            gBsGone = 1;
            log_puts("[log] boot_exit:   success on try "); log_u64((UINT64)tries); log_puts("\r\n");

            bs_install_takeover();
            con_puts(" F");
            log_puts("[log] boot_exit:   takeover table installed\r\n");

            /* 强制作废：固件世界里剩下的句柄全部关掉并记账。 */
            api_teardown();
            con_puts(" G");
            log_puts("[log] boot_exit:   sweep -- firmware handles closed\r\n");
            handoff_sweep("exitboot");
            con_puts(" H\r\n");
            return 0;
        }

        /* 失败：**在调用之后**才输出，并把这轮的关键值留一行。 */
        con_puts(" X(try "); con_u64((UINT64)tries);
        con_puts(") st="); con_hex((UINT64)st);
        if (st == EFI_BUFFER_TOO_SMALL && sz > mapCap) {
            /* 表长大了：只能重新分配一次，下一轮继续。 */
            con_puts(" (need "); con_u64((UINT64)sz); con_puts(")");
            gEnv.BS->FreePool(map);
            map = 0;
            if (EFI_ERROR(gEnv.BS->AllocatePool(EfiLoaderData, sz, &map)) || !map) {
                con_puts(" ** grow failed **\r\n");
                return -1;
            }
            mapCap = sz;
        }
    }

    con_puts("\r\n  ** ExitBootServices FAILED after 32 tries -- still in the firmware world **\r\n");
    con_puts("  (the X(try n) st=... lines above say why)\r\n");
    log_puts("[log] boot_exit: FAILED after 32 tries (boot services still alive)\r\n");
    return -1;
}

/* ============================================================================
 * **阶段 B：边界之后的全部硬件工作。**
 *
 * 阶段 A（固件世界）只做「读」：读 efidos.sys、config.sys、把驱动映像读进内存、
 * 跑 autoexec.bat。**一个驱动都不启动** —— 因为一启动就复位控制器，固件挂着的
 * 那个卷当场作废，后面任何一次读文件都会得到 EFI_MEDIA_CHANGED（实测 VMware 与
 * VirtualBox 都是同一个文件、同一句话）。
 *
 * 边界之后就反过来：不许碰固件，只许碰自己的东西。顺序也就是依赖顺序：
 *     驱动启动 -> 块设备 -> DP 切分区 -> 挂卷 -> 重建盘符
 * ==========================================================================*/

/* ============================================================================
 * **重启。** 三条路，按可靠程度从高到低试：
 *
 *   1  RuntimeServices->ResetSystem —— 规范做法，exitboot 之后仍然可用
 *   2  写 0xCF9（PCI reset control），老芯片组上很好用
 *   3  三级故障：把 IDT 限长清零再触发异常，CPU 必然复位
 *
 * -f  重启并进入固件设置界面（UEFI 的 OsIndications.BOOT_TO_FW_UI）
 * -t N 等 N 秒再重启（给「跑完脚本自动重启」用）
 * ==========================================================================*/
static void reboot_fallback(void) {
    int i;
    /* 0xCF9：bit1 = 系统复位，bit2 = 置位后触发 */
    __asm__ __volatile__("outb %0, %1" :: "a"((UINT8)0x06), "Nd"((UINT16)0xCF9));
    for (i = 0; i < 1000000; i++) __asm__ __volatile__("pause");
    /* 键盘控制器复位 */
    __asm__ __volatile__("outb %0, %1" :: "a"((UINT8)0xFE), "Nd"((UINT16)0x64));
    for (i = 0; i < 1000000; i++) __asm__ __volatile__("pause");
    /* 三级故障：IDT 限长 0，然后 int3 */
    {
        struct { UINT16 limit; UINT64 base; } __attribute__((packed)) idtr = { 0, 0 };
        __asm__ __volatile__("lidt %0" :: "m"(idtr));
        __asm__ __volatile__("int3");
    }
    for (;;) __asm__ __volatile__("hlt");
}

/* EFI_GLOBAL_VARIABLE 的 GUID：8BE4DF61-93CA-11D2-AA0D-00E098032B8C */
static const EFI_GUID kGlobalVarGuid = {
    0x8BE4DF61u, 0x93CA, 0x11D2,
    { 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C }
};

void tnd_reboot(int to_fw, int delay_s) {
    int s;

    for (s = 0; s < delay_s; s++) {
        con_puts("  rebooting in "); con_u64((UINT64)(delay_s - s)); con_puts(" ...\r\n");
        t_delay_us(1000000u);
    }

    if (to_fw && gEnv.RT && gEnv.RT->SetVariable) {
        /* OsIndications = EFI_OS_INDICATIONS_BOOT_TO_FW_UI (bit0) */
        CHAR16 name[15];
        UINT64 ind = 1;
        static const char *n = "OsIndications";
        UINTN i;
        for (i = 0; i < 14 && n[i]; i++) name[i] = (CHAR16)n[i];
        name[i] = 0;
        /* efi.h 里 SetVariable 声明成 VOID*，这里自己给它一个签名再调用。 */
        typedef EFI_STATUS (*TND_SETVAR)(CHAR16 *, EFI_GUID *, UINT32, UINTN, void *);
        ((TND_SETVAR)gEnv.RT->SetVariable)(name, (EFI_GUID *)&kGlobalVarGuid,
                                           0x00000001u | 0x00000002u | 0x00000004u,
                                           sizeof(ind), &ind);
        con_puts("  firmware setup requested (OsIndications)\r\n");
    }

    if (gEnv.RT && gEnv.RT->ResetSystem) {
        gEnv.RT->ResetSystem(EfiResetCold, 0, 0, 0);
    }
    reboot_fallback();
}

void phase_b(void) {
    static int done = 0;
    int rc = 0;
    EFI_STATUS s;
    (void)rc; (void)s;

    /* **幂等。** 阶段 B 有两个入口：autoexec 里的 EXITBOOT（脚本驱动），
     * 以及 kernel 在 shell_preboot 之后的那次检查。两个都会走到这里，
     * 而驱动重启、重复挂卷都不是无害的 —— 所以只让第一次生效。 */
    if (done) { log_puts("[log] phase_b: already done, skipping\r\n"); return; }
    done = 1;

    log_puts("[log] phase_b: begin (boot services are gone)\r\n");
    /* **阶段 B 也保持批量刷新。**
     * 你的笔记本上一次整屏重画是 16 MB 的不可缓存写（可能几秒），
     * 阶段 B 若每行都刷，几百行就是几分钟 —— 看起来就是卡死。
     * 只在「出提示符」和「异常」时刷，那两个地方才需要人看。 */

    /* 1) 启动驱动。映像都是阶段 A 读进内存的，这里不再碰文件系统。 */
    drv_start_all();

    /* 2) 分区：DP.TNX 现在是一个**驱动**（config.sys 里 DEVICE=DP.TNX），
     * 在 drv_start_all() 里按顺序跑完，不在这里单独调。
     *
     * 它必须排在块驱动之后 —— 它要读别人的块设备。
     */


    /* 3) 挂卷。 */
    fat_mount_any();

    /* 4) 盘符表重建。
     *
     * vfs_init 跑的时候块设备还是 0（驱动现在要到阶段 B 才启动），所以那时只
     * 建出 C: —— 而且那个 C: 背后是固件 SFS。卷挂上之后必须重建一次。
     *
     * 重建只动盘符表，不碰 cwd。 */
    vfs_remount();

    /* 5) 报告。放在这里才有意义：现在驱动才真的启动过。 */
    drv_report();
}

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    EFI_STATUS s;
    int pmmOk = 0, heapOk = 0;

    gEnv.ImageHandle = ImageHandle;
    gEnv.ST = SystemTable;
    gEnv.BS = SystemTable->BootServices;
    /* 内核也可能被固件**直接**启动（不走 BOOTX64.EFI），所以这里也要关一次。
     * 关两次是无害的。 */
    t_disable_watchdog();
    gEnv.RT = SystemTable->RuntimeServices;
    gEnv.Root = 0;
    gEnv.EspHandle = 0;

    log_init(SystemTable);
    log_puts("[log] === kernel.efi entry ===\r\n");
    handoff_init();     /* 交接区在任何 put 之前就位 */
    log_kv("kernel.version", TND_VERSION);

    kernel_banner();
    show_chain();

    con_puts("\r\n  Locating EFI System Partition ...\r\n");
    s = t_open_root(ImageHandle);
    if (EFI_ERROR(s)) {
        con_puts("  FAILED: kernel has no ESP, cannot continue.\r\n");
        log_kv("kernel", "t_open_root FAILED");
        return s;
    }
    con_puts("  OK\r\n");

    /* ---- 3) init kernel modules in order ---- */
    /* 启动输出很多：批处理 + 每 20 次滚屏刷一次，别每行整屏重画。 */
    con_fb_defer(1);   /* 启动阶段也走批处理 */
    module_init_all();

    /* ---- 3b) 帧缓冲的 WC 放在 boot_exit 里做 ----
     *
     * 这里不做：此时控制台还是 UEFI 后端，gFb 尚未初始化，fb_bench() 会
     * 返回 0（量不出东西，还会让人误以为「帧缓冲快到测不出来」）。
     * 真正该设、也该量的地方是 fb 后端接管之后 —— 即 boot_exit。 */

    /* ---- 4) subsystem self-tests ---- */
    con_puts("\r\n  [Subsystem self-test]\r\n");

    con_puts("\r\n  -- Physical memory manager --\r\n");
    pmm_report();
    con_puts("\r\n  Running PMM self-test ...\r\n");
    pmmOk = pmm_selftest();

    con_puts("\r\n  -- Kernel heap --\r\n");
    heap_report();
    con_puts("\r\n  Running heap self-test ...\r\n");
    heapOk = heap_selftest();

    con_puts("\r\n  -- Mounted drives --\r\n");
    vfs_report();

    con_puts("\r\n  Self-test result: PMM ");
    con_puts(pmmOk ? "PASS" : "FAIL");
    con_puts("   heap ");
    con_puts(heapOk ? "PASS" : "FAIL");
    con_puts("\r\n");
    log_puts("[log] selftest pmm="); log_puts(pmmOk ? "PASS" : "FAIL");
    log_puts(" heap="); log_puts(heapOk ? "PASS" : "FAIL"); log_puts("\r\n");

    /* ---- 5) configuration ---- */
    conf_parse(TND_EFIDOS_SYS, 1);   /* system config: deployed at install time, loaded first */
    conf_parse(TND_CONFIG_SYS, 0);   /* user config */

    /* ---- 5.6) 阶段 A 的驱动：只有 EFI 驱动，由固件加载并运行 ----
     *
     * TNX 驱动**不在这里跑**：它们要等到退出步骤，先认领、再在阶段 B 运转。
     * 文档原话：此阶段只认 efi 驱动。 */
    drv_start_efi();

    /* ---- 5.4) 分区 / 挂卷 / 盘符 —— 全部搬到 phase_b() ----
     *
     * 这一段原来就在这里，也就是**在 exitboot 之前**。按新架构它属于阶段 B：
     * 它要启动驱动、要碰硬件，而阶段 A 的规则是「只读不跑」。
     * 详见 phase_b() 上面那段说明。 */

    /* ---- 5.5) driver load results ----
     * 现在这里是空的：驱动还没启动（阶段 B 才启动），所以没什么可报的。
     * 真正的报告在 phase_b() 末尾。 */

    /* ---- 5.6) TNX image window ---- */
    tnx_report();

    con_puts("\r\n");
    env_dump();

    /* ---- 6) 阶段 A：跑 autoexec.bat ----
     *
     * **边界不由内核决定，由脚本决定。** autoexec.bat 最后一行写 EXITBOOT，
     * 内核才退出固件世界；不写就停在阶段 A —— 那时只有固件的文件系统可用，
     * 一个驱动都没启动。
     *
     * 为什么把决定权交给脚本：什么时候该离开固件世界，取决于这一版要用什么。
     * 内核替它决定，就变成「想多读两个文件也读不了」。 */
    shell_preboot();

    /* ---- 7) 如果 autoexec 里退出过了，就把阶段 B 拉起来 ---- */
    if (gBsGone) phase_b();
    else log_puts("[log] still in stage A -- autoexec.bat did not call EXITBOOT\r\n");

    /* ---- 8) shell：阶段 B 时跑 autotnxr.bat，然后给提示符 ---- */
    shell_start();

    con_puts("\r\n  kernel.efi exiting.\r\n");
    log_kv("kernel", "exit");
    return EFI_SUCCESS;
}
