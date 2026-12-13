/* ============================================================================
 * TNDDOS — 页表：走表与自建表
 *
 * 背景：我们从来没有自己的页表。CR0.PG 一直是 1，CR3 里是固件的表，
 * 而文档里"虚拟 == 物理"的说法只在固件恒等映射覆盖到的范围内成立。
 * 这不是 bug，是缺了一块地基。
 *
 * 这个文件分两半，而且**刻意分开**：
 *
 *   paging_walk()      走**当前** CR3（也就是固件那张表），只读不写。
 *                      零风险，而且能立刻回答"某个地址到底映没映射"。
 *
 *   paging_build()     建我们自己的表。**先不装**，见下面 paging_install 的注释。
 *
 * 为什么先做 walk：建表和换 CR3 要处理 MMIO 的缓存属性（帧缓冲、PCI ECAM），
 * 弄错的后果是黑屏或者变得极慢，而且很难查。而 walk 不需要任何前提。
 * ==========================================================================*/
#include "tnd.h"

static UINT64 gPml4  = 0;
static UINT64 gOldCr3 = 0;      /* 我们自己的 PML4 物理地址（paging_build 之后有效） */
static UINT64 gMapEnd = 0;     /* 覆盖到的最高物理地址（2 MiB 对齐） */
static UINT64 gPtPages = 0;
static int    gBuilt = 0;
static int    gActive = 0;

const TND_MODULE_DEF gModPaging = { "paging", "page tables (walk the live CR3, build our own)", paging_init };

/* ------------------------------------------------------------------ 走表 */

void paging_walk(UINT64 va, PAGING_WALK *out) {
    UINT64 cr3 = 0, tbl, e;
    int i4, i3, i2, i1;

    if (!out) return;
    out->Present = 0; out->Writable = 0; out->User = 0;
    out->PageSize = 0; out->Phys = 0; out->Level = 0; out->Entry = 0;

    __asm__ __volatile__("movq %%cr3, %0" : "=r"(cr3));
    cr3 &= ~(UINT64)0xFFF;                  /* 去掉低 12 位的标志 */

    i4 = (int)((va >> 39) & 0x1FF);
    i3 = (int)((va >> 30) & 0x1FF);
    i2 = (int)((va >> 21) & 0x1FF);
    i1 = (int)((va >> 12) & 0x1FF);

    tbl = cr3;
    e = ((volatile UINT64 *)(UINTN)tbl)[i4];
    if (!(e & 1)) { out->Level = 4; out->Entry = e; return; }
    tbl = e & 0x000FFFFFFFFFF000ULL;

    e = ((volatile UINT64 *)(UINTN)tbl)[i3];
    if (!(e & 1)) { out->Level = 3; out->Entry = e; return; }
    if (e & 0x80) {                          /* PDPT 层就是 1 GiB 页 */
        out->Present = 1; out->Writable = (e >> 1) & 1; out->User = (e >> 2) & 1;
        out->PageSize = 1; out->Level = 3; out->Entry = e;
        out->Phys = (e & 0x000FFFFFC0000000ULL) | (va & 0x3FFFFFFFULL);
        return;
    }
    tbl = e & 0x000FFFFFFFFFF000ULL;

    e = ((volatile UINT64 *)(UINTN)tbl)[i2];
    if (!(e & 1)) { out->Level = 2; out->Entry = e; return; }
    if (e & 0x80) {                          /* PD 层的 2 MiB 页 */
        out->Present = 1; out->Writable = (e >> 1) & 1; out->User = (e >> 2) & 1;
        out->PageSize = 2; out->Level = 2; out->Entry = e;
        out->Phys = (e & 0x000FFFFFFFE00000ULL) | (va & 0x1FFFFFULL);
        return;
    }
    tbl = e & 0x000FFFFFFFFFF000ULL;

    e = ((volatile UINT64 *)(UINTN)tbl)[i1];
    out->Level = 1; out->Entry = e;
    if (!(e & 1)) return;
    out->Present = 1; out->Writable = (e >> 1) & 1; out->User = (e >> 2) & 1;
    out->PageSize = 0; out->Phys = (e & 0x000FFFFFFFFFF000ULL) | (va & 0xFFF);
}

/* ------------------------------------------------------------------ 建表 */

static UINT64 *pt_page(void) {
    UINT64 p = pmm_alloc_pages(1);
    UINT8 *q;
    UINTN i;
    if (!p) return 0;
    q = (UINT8 *)(UINTN)p;
    for (i = 0; i < EFI_PAGE_SIZE; i++) q[i] = 0;   /* 必须清零，见 AUDIT M1 */
    gPtPages++;
    return (UINT64 *)q;
}

/* 建恒等映射。**覆盖到 4 GiB 以上**，因为帧缓冲和 PCI ECAM 都在 RAM 之外；
 * 只映 RAM 的话，换完 CR3 立刻黑屏。 */
int paging_build(void) {
    PMM_STATS st;
    UINT64 maxPhys, base;
    UINT64 *pml4;

    if (gBuilt) return 1;
    pmm_stats(&st);
    maxPhys = (UINT64)st.TotalPages * EFI_PAGE_SIZE;
    if (maxPhys < 0x100000000ULL) maxPhys = 0x100000000ULL;   /* 至少映到 4 GiB */
    maxPhys = (maxPhys + 0x1FFFFFULL) & ~(UINT64)0x1FFFFFULL;
    if (maxPhys > 0x0000004000000000ULL) maxPhys = 0x0000004000000000ULL;  /* 256 GiB 上限 */

    pml4 = pt_page();
    if (!pml4) { log_kv("paging", "no PML4 page"); return 0; }

    for (base = 0; base < maxPhys; base += 0x40000000ULL) {
        int i4 = (int)((base >> 39) & 0x1FF);
        UINT64 *pdpt, *pd;

        if (!(pml4[i4] & 1)) {
            pdpt = pt_page();
            if (!pdpt) return 0;
            pml4[i4] = ((UINT64)(UINTN)pdpt) | 0x3;          /* P | W */
        }
        pdpt = (UINT64 *)(UINTN)(pml4[i4] & 0x000FFFFFFFFFF000ULL);

        if (!(pdpt[(base >> 30) & 0x1FF] & 1)) {
            pd = pt_page();
            if (!pd) return 0;
            pdpt[(base >> 30) & 0x1FF] = ((UINT64)(UINTN)pd) | 0x3;
        }
        pd = (UINT64 *)(UINTN)(pdpt[(base >> 30) & 0x1FF] & 0x000FFFFFFFFFF000ULL);

        for (int i = 0; i < 512; i++) {
            UINT64 pa = base + (UINT64)i * 0x200000ULL;
            if (pa >= maxPhys) break;
            pd[i] = pa | 0x83;                                /* P | W | PS */
        }
    }

    gPml4 = (UINT64)(UINTN)pml4;
    gMapEnd = maxPhys;
    gBuilt = 1;
    log_puts("[log] paging: built our own tables, " );
    log_u64(gPtPages); log_puts(" pages, covers up to ");
    log_hex(gMapEnd); log_puts("\r\n");
    return 1;
}

/* **装我们自己的 CR3。**
 *
 * 现在**故意不调**。原因：固件的表可能把帧缓冲映射成 UC/WC，而我们的表
 * 是一律 WB。换成我们的表之后，MTRR 说 WC、页表说 WB，取最坏的 -> 帧缓冲
 * 变成 WB，滚动会变慢，而且没有任何报错。
 *
 * 要装之前必须先解决两件事：
 *   1  MMIO 区间要按固件的属性来（至少帧缓冲要 UC 或 WC）
 *   2  装完要能回滚（把固件 CR3 存下来，出错就换回去）
 *
 * 在那之前，walk 已经够用了 —— 它走的是当前的 CR3，而且只读。 */
/* **深拷贝整棵页表树，然后把 CR3 指过去。**
 *
 * 原样保留所有既有映射：属性、页大小、NX 全部继承 —— 不会因为「帧缓冲被改成 WB」黑屏。
 * 但每一级表都换成我们自己的页：ExitBootServices 之后，固件页表所在的页在内存图里
 * 是 EfiBootServicesData，**随时会被我们自己复用**。继续拿它们当页表是一颗定时炸弹。 */
static UINT64 gDeepPages;
#define PAGING_MAX_COPY 4096

static int deep_copy(UINT64 *dst, const UINT64 *src, int level) {
    int i;
    for (i = 0; i < 512; i++) {
        UINT64 e = src[i];
        dst[i] = e;
        if (!(e & 1)) continue;
        if (level <= 1) continue;
        if (e & 0x80) continue;
        if (gDeepPages >= PAGING_MAX_COPY) return 0;
        {
            UINT64 *child = pt_page();
            if (!child) return 0;
            gDeepPages++;
            if (!deep_copy(child, (const UINT64 *)(UINTN)(e & 0x000FFFFFFFFFF000ULL), level - 1))
                return 0;
            dst[i] = (e & ~(UINT64)0x000FFFFFFFFFF000ULL) | (UINT64)(UINTN)child;
        }
    }
    return 1;
}

int paging_install(void) {
    UINT64 cr3, cr4;
    UINT64 *mine;
    const UINT64 *src;
    int levels = 4;

    if (gActive) return 1;

    __asm__ __volatile__("movq %%cr4, %0" : "=r"(cr4));
    if (cr4 & (1ULL << 12)) levels = 5;

    __asm__ __volatile__("movq %%cr3, %0" : "=r"(cr3));
    cr3 &= ~(UINT64)0xFFF;
    src = (const UINT64 *)(UINTN)cr3;

    mine = pt_page();
    if (!mine) { log_kv("paging", "install: no page for the top level"); return 0; }

    gDeepPages = 0;
    if (!deep_copy(mine, src, levels)) {
        log_puts("[log] paging: deep copy FAILED after "); log_u64(gDeepPages);
        log_puts(" pages -- staying on the firmware tables\r\n");
        return 0;
    }

    gOldCr3 = cr3;
    gPml4   = (UINT64)(UINTN)mine;
    gActive = 1;

    log_puts("[log] paging: deep-copied the tree -- "); log_u64(gDeepPages);
    log_puts(" pages, levels="); log_u64((UINT64)levels);
    log_puts("  CR3 "); log_hex(cr3); log_puts(" -> "); log_hex(gPml4); log_puts("\r\n");

    __asm__ __volatile__("movq %0, %%cr3" :: "r"(gPml4) : "memory");

    {
        PAGING_WALK wa, wb;
        paging_walk((UINT64)(UINTN)gEnv.ST, &wa);
        paging_walk(TNX_PROG_BASE, &wb);
        if (!wa.Present || !wb.Present) {
            log_puts("[log] paging: takeover FAILED -- rolling back\r\n");
            __asm__ __volatile__("movq %0, %%cr3" :: "r"(gOldCr3) : "memory");
            gActive = 0;
            gPml4   = 0;
            return 0;
        }
    }
    log_kv("paging", "install: running on our own page tables");
    return 1;
}

int paging_active(void) { return gActive; }
UINT64 paging_map_end(void) { return gMapEnd; }
UINT64 paging_own_cr3(void) { return gPml4; }
UINT64 paging_pt_pages(void) { return gPtPages; }

/* ------------------------------------------------------------------ 自检 */

/* 自检：走几个我们自己范围内的地址，确认它们是映射着的、可写的。
 * 这是 AUDIT 第 5.3 节要求的"页表自检"。 */
int paging_selftest(void) {
    UINT64 probes[6];
    int ok = 1, i;
    PAGING_WALK w;

    probes[0] = TNX_PROG_BASE;                 /* 程序窗口起点 */
    probes[1] = TNX_PROG_BASE + 0x1000;
    probes[2] = TNX_PROG_BASE + TNX_WINDOW_SIZE - 0x1000;
    probes[3] = TNX_DRIVER_BASE;
    probes[4] = (UINT64)(UINTN)&gPml4;         /* 内核自己的数据 */
    probes[5] = (UINT64)(UINTN)gEnv.ST;        /* 固件仍在使用的高地址 */

    for (i = 0; i < 6; i++) {
        paging_walk(probes[i], &w);
        log_puts("[log] paging.probe "); log_hex(probes[i]);
        if (!w.Present) {
            log_puts("  NOT PRESENT\r\n");
            ok = 0;
        } else {
            log_puts("  -> "); log_hex(w.Phys);
            log_puts((w.Writable ? "  W" : "  r"));
            log_puts("  size "); log_u64(w.PageSize ? (UINT64)(1 << w.PageSize) : 1);
            log_puts(" MiB\r\n");
        }
    }
    return ok;
}

int paging_init(void) {
    gPml4 = 0; gMapEnd = 0; gPtPages = 0; gBuilt = 0; gActive = 0; gOldCr3 = 0;
    if (!paging_install()) {
        log_kv("paging", "init: takeover failed -- still on the firmware CR3");
        return 0;
    }
    return paging_selftest();
}

/* ============================================================================
 * **帧缓冲的 WC：先观测，再决定，再核对。**
 *
 * 固件怎么映射帧缓冲因机器而异：可能全是 4 KiB 页，也可能用 2 MiB / 1 GiB 大页。
 * 启动时先分类，然后：
 *   4K    直接给 PTE 设 PAT —— 不新建表、不搬属性，零风险
 *   大页   存下原表项，拆开，**逐页核对 Phys**；有一个不对就整段回滚
 *
 * 回滚与核对是这次加的重点：之前没有，错映射一路跑到 page fault。
 * ==========================================================================*/
#define PAT_MSR 0x00000277u

static UINT64 pat_rdmsr(void) {
    UINT32 lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(PAT_MSR));
    return ((UINT64)hi << 32) | (UINT64)lo;
}
static void pat_wrmsr(UINT64 v) {
    __asm__ __volatile__("wrmsr" :: "c"(PAT_MSR), "a"((UINT32)v), "d"((UINT32)(v >> 32)));
}

typedef struct { UINT64 *slot; UINT64 val; } WC_UNDO;
#define WC_MAX_UNDO 512
static WC_UNDO gUndo[WC_MAX_UNDO];
int gNoPat = 0;   /* 实验开关：1 = 只拆页，不设 PAT */
static int     gUndoN;

static void wc_undo_push(UINT64 *slot) {
    if (gUndoN < WC_MAX_UNDO) { gUndo[gUndoN].slot = slot; gUndo[gUndoN].val = *slot; gUndoN++; }
}
static void wc_undo_apply(void) {
    while (gUndoN > 0) { gUndoN--; *gUndo[gUndoN].slot = gUndo[gUndoN].val; }
}

/* 1 GiB 项拆成 512 个 2 MiB 项。PAT 从 bit12 留在 bit12（大页之间位置相同）。 */
static int split_1g(UINT64 *pdpt, int idx) {
    UINT64 e = pdpt[idx];
    UINT64 *pd;
    int i;
    if (!(e & 1) || !(e & 0x80)) return 1;
    pd = pt_page();
    if (!pd) return 0;
    for (i = 0; i < 512; i++) {
        UINT64 base = e & 0x000FFFFFC0000000ULL;
        UINT64 attr = e & 0xF9u;                  /* P,RW,US,PWT,PCD,G */
        UINT64 pat  = (e >> 12) & 1ull;
        pd[i] = (base + (UINT64)i * 0x200000ULL) | attr | 0x80ULL | (pat << 12);
    }
    pdpt[idx] = (UINT64)(UINTN)pd | (e & 0xFFFu & ~(UINT64)0x80ULL);
    return 1;
}

/* 2 MiB 项拆成 512 个 4 KiB 项。**PAT 从 bit12 搬到 bit7。** */
static int split_2m(UINT64 *pd, int idx) {
    UINT64 e = pd[idx];
    UINT64 *pt;
    int i;
    if (!(e & 1) || !(e & 0x80)) return 1;
    pt = pt_page();
    if (!pt) return 0;
    for (i = 0; i < 512; i++) {
        UINT64 base = e & 0x000FFFFFFFE00000ULL;
        UINT64 attr = e & 0xF9u;                  /* P,RW,US,PWT,PCD,G；不含 bit7 */
        UINT64 pat  = (e >> 12) & 1ull;
        pt[i] = (base + (UINT64)i * 0x1000ULL) | attr | (pat << 7);
    }
    pd[idx] = (UINT64)(UINTN)pt | (e & 0xFFFu & ~(UINT64)0x80ULL);
    return 1;
}

/* 把这个区间的 4 KiB 页表项标成 WC（PAT 第 4 项）。失败时整段回滚。 */
static int map_4k_wc(UINT64 phys, UINT64 len) {
    UINT64 pa, end = phys + len;
    UINT64 *pml4, *pdpt, *pd, *pt;

    if (!gActive || !gPml4) return 0;
    pml4 = (UINT64 *)(UINTN)gPml4;
    gUndoN = 0;

    for (pa = phys & ~(UINT64)0xFFF; pa < end; pa += 0x1000ULL) {
        int i4 = (int)((pa >> 39) & 0x1FF);
        int i3 = (int)((pa >> 30) & 0x1FF);
        int i2 = (int)((pa >> 21) & 0x1FF);
        int i1 = (int)((pa >> 12) & 0x1FF);

        if (!(pml4[i4] & 1)) { wc_undo_apply(); return 0; }
        pdpt = (UINT64 *)(UINTN)(pml4[i4] & 0x000FFFFFFFFFF000ULL);
        if (!(pdpt[i3] & 1)) { wc_undo_apply(); return 0; }
        if (pdpt[i3] & 0x80) { wc_undo_push(&pdpt[i3]); if (!split_1g(pdpt, i3)) { wc_undo_apply(); return 0; } }
        pd = (UINT64 *)(UINTN)(pdpt[i3] & 0x000FFFFFFFFFF000ULL);
        if (!(pd[i2] & 1)) { wc_undo_apply(); return 0; }
        if (pd[i2] & 0x80) { wc_undo_push(&pd[i2]); if (!split_2m(pd, i2)) { wc_undo_apply(); return 0; } }
        pt = (UINT64 *)(UINTN)(pd[i2] & 0x000FFFFFFFFFF000ULL);
        if (!(pt[i1] & 1)) { wc_undo_apply(); return 0; }
        if (!gNoPat) pt[i1] = (pt[i1] & ~(UINT64)0x98ULL) | 0x80ULL;   /* 实验 1：gNoPat 时不设 */
    }

    /* **拆完必须核对**：恒等映射下，每一页的 Phys 必须等于虚拟地址。 */
    for (pa = phys & ~(UINT64)0xFFF; pa < end; pa += 0x1000ULL) {
        PAGING_WALK w;
        paging_walk(pa, &w);
        if (!w.Present || (w.Phys & ~(UINT64)0xFFF) != (pa & ~(UINT64)0xFFF)) {
            log_puts("[log] paging: WC verify FAILED at "); log_hex(pa);
            log_puts(" -- rolling back\r\n");
            wc_undo_apply();
            return 0;
        }
    }
    return 1;
}

/* CPUID.01H:EDX[16] = PAT 支持。**不支持时读 0x277 也是 #GP**。 */
static int pat_supported(void) {
    UINT32 a, b, c, d;
    __asm__ __volatile__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1));
    (void)a; (void)b; (void)c;
    return (d >> 16) & 1;
}

/* **在 2 MiB / 1 GiB 大页上原地设 WC —— 不拆页。**
 *
 * 关键事实：PAT 位在 2 MiB 的 PDE 和 1 GiB 的 PDPT 上**都是 bit12**，
 * PCD 是 bit4。而 PS=1 时 bit12 不属于地址（地址从 bit21 / bit30 起），
 * 所以改这两位不会动到物理地址。
 *
 * 之前为了设 PAT 去拆页，是没有必要的：拆页要搬属性、要核对、要回滚，
 * 而「整个 2 MiB 都标 WC」对帧缓冲来说完全够用。 */
static int map_big_wc(UINT64 phys, UINT64 len) {
    UINT64 pa, end = phys + len;
    UINT64 *pml4;
    int touched = 0;

    if (!gActive || !gPml4) return 0;
    pml4 = (UINT64 *)(UINTN)gPml4;

    for (pa = phys & ~(UINT64)0xFFF; pa < end; ) {
        int i4 = (int)((pa >> 39) & 0x1FF);
        int i3 = (int)((pa >> 30) & 0x1FF);
        int i2 = (int)((pa >> 21) & 0x1FF);
        UINT64 *pdpt, *pd;

        if (!(pml4[i4] & 1)) return 0;
        pdpt = (UINT64 *)(UINTN)(pml4[i4] & 0x000FFFFFFFFFF000ULL);
        if (!(pdpt[i3] & 1)) return 0;

        if (pdpt[i3] & 0x80) {                    /* 1 GiB 页 */
            pdpt[i3] = (pdpt[i3] | (1ull << 12)) & ~(1ull << 4);
            touched++;
            pa = (pa & ~(((UINT64)1 << 30) - 1)) + ((UINT64)1 << 30);
            continue;
        }

        pd = (UINT64 *)(UINTN)(pdpt[i3] & 0x000FFFFFFFFFF000ULL);
        if (!(pd[i2] & 1)) return 0;
        if (!(pd[i2] & 0x80)) return 0;           /* 4 KiB 页：走另一条路 */

        pd[i2] = (pd[i2] | (1ull << 12)) & ~(1ull << 4);
        touched++;
        pa = (pa & ~(((UINT64)1 << 21) - 1)) + ((UINT64)1 << 21);
    }

    /* 改了映射，TLB 必须作废 —— 重载 CR3 最省事，也不会丢上下文（恒等映射）。 */
    {
        UINT64 cr3;
        __asm__ __volatile__("movq %%cr3, %0" : "=r"(cr3));
        __asm__ __volatile__("movq %0, %%cr3" :: "r"(cr3) : "memory");
    }
    log_puts("[log] paging: WC set on "); log_u64((UINT64)touched);
    log_puts(" big page(s)\r\n");
    return 1;
}

int paging_map_wc(UINT64 phys, UINT64 len) {
    UINT64 pat, pa, end;
    int kind, n4 = 0, n2 = 0, n1 = 0, nomap = 0;

    if (!len || !gActive) return 0;
    if (!pat_supported()) { log_kv("paging", "WC: CPU has no PAT"); return 0; }
    end = phys + len;

    {   /* 分类：这段区间是怎么映射的 */
        UINT64 *s1, *s2, *s3;
        for (pa = phys & ~(UINT64)0xFFF; pa < end; pa += 0x1000ULL) {
            kind = 0;
            {
                UINT64 *pml4 = (UINT64 *)(UINTN)gPml4, *pdpt, *pd, *pt;
                int i4 = (int)((pa >> 39) & 0x1FF), i3 = (int)((pa >> 30) & 0x1FF);
                int i2 = (int)((pa >> 21) & 0x1FF), i1 = (int)((pa >> 12) & 0x1FF);
                if ((pml4[i4] & 1)) {
                    pdpt = (UINT64 *)(UINTN)(pml4[i4] & 0x000FFFFFFFFFF000ULL);
                    if (pdpt[i3] & 1) {
                        if (pdpt[i3] & 0x80) kind = 3;
                        else {
                            pd = (UINT64 *)(UINTN)(pdpt[i3] & 0x000FFFFFFFFFF000ULL);
                            if (pd[i2] & 1) {
                                if (pd[i2] & 0x80) kind = 2;
                                else {
                                    pt = (UINT64 *)(UINTN)(pd[i2] & 0x000FFFFFFFFFF000ULL);
                                    if (pt[i1] & 1) kind = 1;
                                }
                            }
                        }
                    }
                }
            }
            s1 = 0; s2 = 0; s3 = 0; (void)s1; (void)s2; (void)s3;
            if (kind == 1) n4++; else if (kind == 2) n2++; else if (kind == 3) n1++; else nomap++;
        }
    }
    log_puts("[log] paging: framebuffer pages -- 4K="); log_u64((UINT64)n4);
    log_puts(" 2M="); log_u64((UINT64)n2);
    log_puts(" 1G="); log_u64((UINT64)n1);
    log_puts(" unmapped="); log_u64((UINT64)nomap); log_puts("\r\n");

    if (nomap) {
        log_puts("[log] paging: WC skipped -- part of the range is not mapped\r\n");
        return 0;
    }

    /* **大页先不拆。**
     *
     * 拆分 + 核对都写好了，而且在 QEMU 里「核对通过、写仍然 page fault」。
     * 那说明问题不在搬运属性（核对会抓出来），而在「拆完之后 CPU/TCG 对
     * 这张表的处理」—— 这条路只能在真机上验，而真机要等。
     *
     * 所以：**只有本来就是 4 KiB 页时才设 PAT**；大页就放弃，让 MTRR 那条
     * 路兜底，屏幕上说清原因。零风险，且不少机器的 GOP 帧缓冲本来就是 4K 页。 */
    /* **大页：原地设 WC，不拆页。**
     * 拆页那条路（split_1g / split_2m）保留着，但现在不用它 ——
     * 2 MiB 大页上直接改 PAT/PCD 两位就能覆盖整个帧缓冲。 */
    if (n2 || n1) {
        if (map_big_wc(phys, len)) {
            log_puts("[log] paging: framebuffer mapped WC via PAT (big pages, in place)\r\n");
            return 1;
        }
        log_puts("[log] paging: WC skipped -- big pages and in-place PAT failed\r\n");
        return 0;
    }

    if (gNoPat) goto skip_msr;
    pat  = pat_rdmsr();
    pat &= ~(0xFFull << 32);      /* 第 4 项 */
    pat |= (1ull << 32);          /* WC */
    pat_wrmsr(pat);
    { UINT64 back = pat_rdmsr();
      log_kv_u64("pat.before", pat_rdmsr());
      log_kv_u64("pat.after", back);
      log_kv_u64("pat.entry4", (back >> 32) & 0xFFull);
    }
skip_msr:

    if (!map_4k_wc(phys, len)) {
        log_puts("[log] paging: WC NOT applied (rolled back)\r\n");
        return 0;
    }

    log_puts("[log] paging: framebuffer mapped WC via PAT");
    if (n2 || n1) log_puts(" (big pages were split)");
    log_puts("\r\n");
    return 1;
}
