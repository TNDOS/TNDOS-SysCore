/* ============================================================================
 * TNDDOS -- TNX 加载器
 *
 * 做四件事：读文件 -> 严格校验 -> 搬进固定映像窗口 -> 调入口。
 *
 * 关于"为什么现在还需要加载器"：
 *   PE 今天是免费的，因为 LoadImage 是固件替我们写的加载器。
 *   TNX 的不可替代价值在于：**当我们不能再调 LoadImage 的时候，我们还能加载程序。**
 *   也就是说这不是格式项目，是独立项目。
 *
 * v1 的已知边界（写清楚，不含糊）：
 *   - 没有分页，物理地址 == 虚拟地址，所以**一次只能装一个程序**，没有隔离。
 *     这不是缺陷 —— DOS 就是这样：固定段、一次一个、没有保护。
 *   - 程序跑在内核栈上、ring 0。它崩了系统就崩了。
 *     真正的答案需要异常处理，而异常处理需要自己的 IDT，而 IDT 需要 ExitBootServices。
 *   - 窗口每次加载都整体清零重写，不保留任何上一个程序的状态。
 * ==========================================================================*/
#include "tnd.h"
#include "tnd_api.h"

const TND_MODULE_DEF gModTnx = { "tnx", "TNX executable loader (fixed base, no relocs)", tnx_init };

static UINT64 gLoads = 0, gFails = 0;
static UINT64 gLastSize = 0;
static int    gLastCode = 0;

/* 定义在下面（tnx_report 之前），这里先声明 —— C 要先用先声明。 */
static void tnx_put_rc(int rc);

/* API 表本身不住在这里 —— 见 src/kernel/api.c（程序运行环境：句柄表 + argv）。
 * 本文件只管格式和加载：校验 -> 清零窗口 -> 逐段搬运 -> 调入口。 */

/* 入口也是 SysV：程序在 ELF 那边是默认 ABI，内核这边必须显式对齐 */
typedef int (TND_ABI *TNX_ENTRY)(const TND_API_TABLE *api);

/* ============================================================================
 * 在**程序自己的栈**上调用它的入口。
 *
 * 原来这里是一句普通的 C 调用 —— 程序于是跑在**内核栈**上。
 * 而 tnd_printf 里有一个 512 字节的 char buf[512]，
 * 再叠上 shell -> run_program -> tnx_run -> entry 这几层，
 * 内核栈就到底了。表现出来是：
 *
 *   *** CPU EXCEPTION ***  page fault
 *   RIP : 0x0000000002800F2F      <- 程序里 tnd_printf 的 o_uint
 *   CR2 : 0xFFFFFFFFFFC7EBC45     <- rbp 已经是野的
 *
 * 程序一进 tnd_printf 就 `mov rbp, rsp`，所以 rbp 坏 = 调用它的时候 rsp 已经越界。
 * hello 和 EXECOM 崩在同一个 CR2 模式，而且换基址之前就这样 —— 是老问题。
 *
 * 现在：跳进去之前把 rsp 切到程序窗口顶端，返回之后再换回来。
 * 窗口 8 MiB，映像只有几 KB，剩下的全是给它的栈。
 *
 * 参数走 MS ABI（内核是 windows-msvc 编的）：rcx=栈顶, rdx=入口, r8=api。
 * 调之前把 api 挪到 rdi —— 程序那边是 SysV。
 * ==========================================================================*/
__attribute__((naked)) int tnx_call_on_stack(void *sp, void *fn, const void *api) {
    __asm__ __volatile__(
        /* ---------------------------------------------------------------- */
        /* **保存 Windows x64 的全部被调用者保存寄存器。**                   */
        /*                                                                  */
        /* 内核是 --target=x86_64-pc-windows-msvc 编的，在那套 ABI 里        */
        /* rbx / rbp / rdi / rsi / r12..r15 / xmm6..xmm15 都是 callee-saved，*/
        /* 调用者指望它们跨调用不变。而被调的是 SysV 程序 —— 那套 ABI 里      */
        /* 只有 rbx / rbp / r12..r15 是 callee-saved，xmm 全是可以随便改的，  */
        /* rdi / rsi 更是彻底 caller-saved。                                 */
        /*                                                                  */
        /* 原来只存了 rbx / rdi / rsi —— 等于每跑完一个程序，内核的          */
        /* r12..r15 和 xmm6..xmm15 就被踩一遍。tnx_run 的栈帧、循环变量、     */
        /* 指针全在这些寄存器里，踩坏之后内核继续往"以为的"地址写，           */
        /* **包括写进程序的 .text** —— 这就是 CodeSet 被改写的来源。          */
        /*                                                                  */
        /* 症状对得上：程序跑第 N 个才崩、RIP 落在不可能出错的指令上、        */
        /* rax 出现循环里不可能的值、控制台偶尔丢字符。                       */
        /* ---------------------------------------------------------------- */
        "pushq %rbx\n"
        "pushq %rbp\n"
        "pushq %rdi\n"
        "pushq %rsi\n"
        "pushq %r12\n"
        "pushq %r13\n"
        "pushq %r14\n"
        "pushq %r15\n"
        "movq  %rsp, %rbp\n"        /* rbp = 保存区基址（8 次 push 之后）*/
        "subq  $160, %rsp\n"        /* xmm6..xmm15，10 x 16 字节 */
        "movdqu %xmm6,   0(%rsp)\n"
        "movdqu %xmm7,  16(%rsp)\n"
        "movdqu %xmm8,  32(%rsp)\n"
        "movdqu %xmm9,  48(%rsp)\n"
        "movdqu %xmm10, 64(%rsp)\n"
        "movdqu %xmm11, 80(%rsp)\n"
        "movdqu %xmm12, 96(%rsp)\n"
        "movdqu %xmm13,112(%rsp)\n"
        "movdqu %xmm14,128(%rsp)\n"
        "movdqu %xmm15,144(%rsp)\n"
        /* ---- 切到程序自己的栈，按 SysV 调它 ---- */
        "movq  %rcx, %rsp\n"
        "andq  $-16, %rsp\n"
        "movq  %r8,  %rdi\n"        /* SysV 的第一个参数 = api */
        "callq *%rdx\n"
        /* ---- 换回内核栈，逐个恢复 ---- */
        /* **用 rbp 做基址恢复 xmm。**
         *
         * 踩过一次：存的时候是 subq $160,%rsp 之后写的，所以 xmm6 在 rbp-160；
         * 恢复时先 movq %rbp,%rsp 把 rsp 拉回 rbp，那 xmm 就在 rsp-160 而不是 rsp+0。
         * 写成 0(%rsp) 又把 rsp 加了 160，等于从压栈区里读垃圾去恢复寄存器，
         * 还跳过了 8 次 pop —— 结果驱动一返回就跳到 0xB000。 */
        "movdqu -160(%rbp), %xmm6\n"
        "movdqu -144(%rbp), %xmm7\n"
        "movdqu -128(%rbp), %xmm8\n"
        "movdqu -112(%rbp), %xmm9\n"
        "movdqu  -96(%rbp), %xmm10\n"
        "movdqu  -80(%rbp), %xmm11\n"
        "movdqu  -64(%rbp), %xmm12\n"
        "movdqu  -48(%rbp), %xmm13\n"
        "movdqu  -32(%rbp), %xmm14\n"
        "movdqu  -16(%rbp), %xmm15\n"
        "movq  %rbp, %rsp\n"
        "popq  %r15\n"
        "popq  %r14\n"
        "popq  %r13\n"
        "popq  %r12\n"
        "popq  %rsi\n"
        "popq  %rdi\n"
        "popq  %rbp\n"
        "popq  %rbx\n"
        "retq\n"
    );
}

/* 本次要跑的程序参数。v1 一次只有一个程序，所以放文件级静态即可；
 * 将来有多进程时它会变成"每进程一份"。 */
static int   gRunArgc = 0;
static char *gRunArgv[8];

/* ---------------------------------------------------------------- 初始化 */
int tnx_init(void) {
    gLoads = gFails = gLastSize = 0;
    log_kv_u64("tnx.imageBase", TNX_IMAGE_BASE);
    log_kv_u64("tnx.windowSize", TNX_WINDOW_SIZE);
    log_kv_u64("tnx.headerSize", TNX_HEADER_SIZE);
    log_kv_u64("tnx.sectionSize", (UINT64)sizeof(TNX_SECTION));
    return 1;
}

static const char *tag_name(UINT32 t) {
    switch (t) {
        case TNX_TAG_CODE: return "CODE";
        case TNX_TAG_DATA: return "DATA";
        case TNX_TAG_RODT: return "RODT";
        case TNX_TAG_RSRC: return "RSRC";
        case TNX_TAG_SIGN: return "SIGN";
        default:           return "????";
    }
}

static void sec_flags_str(UINT32 f, char *out) {
    out[0] = (f & TNX_SEC_R) ? 'R' : '-';
    out[1] = (f & TNX_SEC_W) ? 'W' : '-';
    out[2] = (f & TNX_SEC_X) ? 'X' : '-';
    out[3] = (f & TNX_SEC_ZERO) ? 'Z' : '-';
    out[4] = 0;
}

/* 把整个文件读进 kmalloc 缓冲。调用方负责 kfree。 */
static EFI_STATUS read_whole(const char *path, void **out, UINTN *outSize) {
    EFI_FILE_PROTOCOL *f = 0;
    EFI_STATUS s;
    UINTN size = 0, got = 0;
    void *buf = 0;

    *out = 0; *outSize = 0;

    /* **能走 FatFs 就走 FatFs。**
     * 固件那条路在我们自己写过盘之后就坏了（EFI_MEDIA_CHANGED），
     * 而 TNX 程序映像必须读得到 —— 否则屏幕上只剩一句
     * "Bad command or file name"，文件明明就在目录里。 */
    if (fat_mount_any()) {
        int rc = fat_read_alloc(path, &buf, &size);
        if (rc == 0) { *out = buf; *outSize = size; return EFI_SUCCESS; }
        log_puts("[log] tnx: fat_read_alloc failed rc="); log_u64((UINT64)rc);
        log_puts("  path="); log_puts(path); log_puts("\r\n");
        return EFI_LOAD_ERROR;
    }

    s = vfs_open(path, 0, &f);
    if (EFI_ERROR(s) || !f) return s;

    {
        UINT8 info[512];
        EFI_FILE_INFO *fi = (EFI_FILE_INFO *)info;
        UINTN isz = sizeof(info);
        s = f->GetInfo(f, &gEfiFileInfoGuid, &isz, info);
        if (EFI_ERROR(s)) { f->Close(f); return s; }
        size = (UINTN)fi->FileSize;
    }
    if (size == 0 || size > (UINTN)TNX_WINDOW_SIZE) {
        f->Close(f);
        log_kv_u64("tnx.read.badSize", size);
        return EFI_LOAD_ERROR;
    }

    buf = kmalloc(size);
    if (!buf) { f->Close(f); log_kv("tnx", "kmalloc for image failed"); return EFI_OUT_OF_RESOURCES; }

    while (got < size) {
        UINTN want = size - got;
        s = f->Read(f, &want, (UINT8 *)buf + got);
        if (EFI_ERROR(s) || want == 0) break;
        got += want;
    }
    f->Close(f);

    if (got != size) {
        log_kv_u64("tnx.read.want", size);
        log_kv_u64("tnx.read.got", got);
        kfree(buf);
        return EFI_LOAD_ERROR;
    }
    *out = buf; *outSize = size;
    return EFI_SUCCESS;
}

/* ---------------------------------------------------------------- 校验 */
/* 校验是全篇最该较真的地方：这个加载器将来要吃的是"别人的程序"。
 * 每一条失败都有具体理由，绝不静默继续 —— 静默是 bug 的温床。 */
/* 本机的架构标识 —— 编译期定死。
 * 加载器**不需要知道整张表**，它只跟自己这一个值比。表是给人看的。 */
#if defined(__x86_64__) || defined(_M_X64)
#  define TND_BUILD_MACHINE      TNX_MACHINE_AMD64
#  define TND_BUILD_MACHINE_STR  "AMD64"
#elif defined(__i386__) || defined(_M_IX86)
#  define TND_BUILD_MACHINE      TNX_MACHINE_IA32
#  define TND_BUILD_MACHINE_STR  "IA32"
#elif defined(__aarch64__) || defined(_M_ARM64)
#  define TND_BUILD_MACHINE      TNX_MACHINE_AARCH64
#  define TND_BUILD_MACHINE_STR  "AArch64"
#elif defined(__arm__) || defined(_M_ARM)
#  define TND_BUILD_MACHINE      TNX_MACHINE_ARMV7
#  define TND_BUILD_MACHINE_STR  "ARMv7"
#elif defined(__loongarch64)
#  define TND_BUILD_MACHINE      TNX_MACHINE_LOONGARCH64
#  define TND_BUILD_MACHINE_STR  "LoongArch 64"
#elif defined(__loongarch__)
#  define TND_BUILD_MACHINE      TNX_MACHINE_LOONGARCH32
#  define TND_BUILD_MACHINE_STR  "LoongArch 32"
#elif defined(__riscv) && (__riscv_xlen == 64)
#  define TND_BUILD_MACHINE      TNX_MACHINE_RISCV64
#  define TND_BUILD_MACHINE_STR  "RISC-V 64"
#elif defined(__riscv)
#  define TND_BUILD_MACHINE      TNX_MACHINE_RISCV32
#  define TND_BUILD_MACHINE_STR  "RISC-V 32"
#elif defined(__ia64__)
#  define TND_BUILD_MACHINE      TNX_MACHINE_IA64
#  define TND_BUILD_MACHINE_STR  "IA64"
#else
#  define TND_BUILD_MACHINE      TNX_MACHINE_INVALID
#  define TND_BUILD_MACHINE_STR  "(unknown)"
#endif

const char *tnx_machine_name(tnx_u8 m) {
    switch (m) {
    case TNX_MACHINE_AMD64:       return "AMD64";
    case TNX_MACHINE_IA32:        return "IA32";
    case TNX_MACHINE_ARMV7:       return "ARMv7";
    case TNX_MACHINE_AARCH64:     return "AArch64";
    case TNX_MACHINE_RISCV32:     return "RISC-V 32";
    case TNX_MACHINE_RISCV64:     return "RISC-V 64";
    case TNX_MACHINE_LOONGARCH32: return "LoongArch 32";
    case TNX_MACHINE_LOONGARCH64: return "LoongArch 64";
    case TNX_MACHINE_IA64:        return "IA64";
    default:                      return "(unregistered)";
    }
}

/* 拒绝的理由要写对 —— 它决定别人下一步能做什么。
 * "不支持的架构" 让人无从下手；说清"这是什么、本机是什么"就指明了出路。 */
static const char *mismatch_why(tnx_u8 m) {
    switch (m) {
    case TNX_MACHINE_AMD64:
        return "this is an AMD64 program; this kernel is " TND_BUILD_MACHINE_STR " -- rebuild it for " TND_BUILD_MACHINE_STR;
    case TNX_MACHINE_IA32:
        return "this is an IA32 program; this kernel is " TND_BUILD_MACHINE_STR " -- rebuild it for " TND_BUILD_MACHINE_STR;
    case TNX_MACHINE_ARMV7:
        return "this is an ARMv7 program; this kernel is " TND_BUILD_MACHINE_STR " -- rebuild it for " TND_BUILD_MACHINE_STR;
    case TNX_MACHINE_AARCH64:
        return "this is an AArch64 program; this kernel is " TND_BUILD_MACHINE_STR " -- rebuild it for " TND_BUILD_MACHINE_STR;
    case TNX_MACHINE_RISCV32:
    case TNX_MACHINE_RISCV64:
        return "this is a RISC-V program; this kernel is " TND_BUILD_MACHINE_STR " -- rebuild it for " TND_BUILD_MACHINE_STR;
    case TNX_MACHINE_LOONGARCH32:
    case TNX_MACHINE_LOONGARCH64:
        return "this is a LoongArch program; this kernel is " TND_BUILD_MACHINE_STR " -- rebuild it for " TND_BUILD_MACHINE_STR;
    case TNX_MACHINE_IA64:
        return "this is an IA64 program; this kernel is " TND_BUILD_MACHINE_STR " -- rebuild it for " TND_BUILD_MACHINE_STR;
    default:
        return "this program is for an unregistered architecture (see the TNX spec, 3.3)";
    }
}

/* 已登记的映像窗口。**加载器只认这几个基址** —— 别的都是错的，
 * 不是「不支持」，是这个文件根本没打算被我们加载。 */
static const UINT64 kWindows[] = { TNX_PROG_BASE, TNX_DRIVER_BASE };
#define TNX_WINDOW_COUNT ((int)(sizeof(kWindows) / sizeof(kWindows[0])))

/* **基址不必等于窗口起点，必须落在某个窗口之内。**
 *
 * 原来这里是 base == kWindows[i] —— 那意味着**每个窗口只能放一个映像**，
 * 而驱动窗口要同时放好几个驱动（块设备 + 输入，缺一不可）。
 * 现在驱动窗口里按 TNX_DRIVER_SLOT_SIZE 分槽，基址必须在槽边界上。 */
static int window_ok(UINT64 base) {
    for (int i = 0; i < TNX_WINDOW_COUNT; i++) {
        if (base < kWindows[i] || base >= kWindows[i] + TNX_WINDOW_SIZE) continue;
        /* **这个窗口必须真的从固件手里拿到了。**
         * 拿不到还往里写，就是在覆盖固件自己的内存 —— 后果是 ExitBootServices
         * 里固件断言死循环，而屏幕上只看到"卡住"（实测 RIP=0x493e8, IF=0）。 */
        if (!pmm_window_ok(kWindows[i])) {
            log_puts("[log] tnx: window "); log_hex(kWindows[i]);
            log_puts(" was never claimed -- refusing to load\r\n");
            return 0;
        }
        if (kWindows[i] == TNX_DRIVER_BASE)
            return ((base - kWindows[i]) % TNX_DRIVER_SLOT_SIZE) == 0;
        return 1;
    }
    return 0;
}

static EFI_STATUS validate(const TNX_HEADER *h, UINTN fileSize, const char **why) {
    if (h->Magic != TNX_MAGIC)          { *why = "bad magic (not a TNX)"; return EFI_LOAD_ERROR; }
    if (h->Version != TNX_VERSION_10 && h->Version != TNX_VERSION_11) {
        *why = "unsupported version"; return EFI_LOAD_ERROR;
    }
    /* 架构判据 —— 规范 3.3。
     * **v1.0 按 AMD64 处理，不是"按本机"**：v1.0 的二进制只在 AMD64 上产生过，
     * 别的架构接受它等于接受一个必然跑不了的映像。 */
    {
        tnx_u8 m;
        if (h->Version == TNX_VERSION_10) {
            m = TNX_MACHINE_AMD64;
        } else {
            if (h->HeaderSize < TNX_HEADER_SIZE_V11) {
                *why = "v1.1 file with HeaderSize below 56"; return EFI_LOAD_ERROR;
            }
            m = (tnx_u8)h->Machine;
            if (m == TNX_MACHINE_INVALID) {
                *why = "v1.1 file without a machine id (0x00 is invalid)"; return EFI_LOAD_ERROR;
            }
        }
        if (m != TND_BUILD_MACHINE) { *why = mismatch_why(m); return EFI_UNSUPPORTED; }
    }
    if (h->HeaderSize < TNX_HEADER_SIZE){ *why = "HeaderSize below 48"; return EFI_LOAD_ERROR; }
    if (h->HeaderSize > fileSize)       { *why = "HeaderSize beyond file"; return EFI_LOAD_ERROR; }
    if (h->Flags & ~TNX_KNOWN_FLAGS)    { *why = "unknown flag bits set"; return EFI_UNSUPPORTED; }
    if (h->SectionCount == 0)           { *why = "no sections"; return EFI_LOAD_ERROR; }
    if (h->SectionCount > 16)           { *why = "too many sections (max 16)"; return EFI_LOAD_ERROR; }
    if (!window_ok(h->ImageBase))       { *why = "ImageBase is not a registered window"; return EFI_UNSUPPORTED; }
    if (h->ImageSize == 0)              { *why = "ImageSize is 0"; return EFI_LOAD_ERROR; }
    if (h->ImageSize > TNX_WINDOW_SIZE) { *why = "image larger than window"; return EFI_OUT_OF_RESOURCES; }
    if (h->EntryRVA >= h->ImageSize)    { *why = "entry point outside image"; return EFI_LOAD_ERROR; }
    if ((UINT64)h->HeaderSize + (UINT64)h->SectionCount * sizeof(TNX_SECTION) > (UINT64)fileSize) {
        *why = "section table runs past end of file"; return EFI_LOAD_ERROR;
    }
    return EFI_SUCCESS;
}

/* ---------------------------------------------------------------- 加载 */
/* 按 DOS 的规矩找一个可执行文件：
 *   1) 当前目录优先
 *   2) 然后依次查 PATH 的每一项（分号分隔）
 *   3) 名字里没有 '.' 就补上 .TNX —— TNDDOS 的程序就是 TNX
 * 找到就把解析后的路径写进 out，返回 1。 */
int tnx_find(const char *name, char *out, UINTN cap) {
    char dirs[8][TND_MAX_PATH];
    int  ndirs = 0;
    int  hasDot = 0;
    char file[TND_MAX_PATH];

    if (!name || !*name) return 0;
    for (const char *p = name; *p; p++) if (*p == '.') { hasDot = 1; break; }

    t_strncpy(file, name, sizeof(file));
    if (!hasDot) t_strncpy(file + t_strlen(file), ".TNX", sizeof(file) - t_strlen(file));

    /* 当前目录用空串：这样返回的路径就是裸文件名，不带 ".\" 前缀 */
    dirs[ndirs][0] = 0; ndirs++;
    {
        const char *path = env_get("PATH");
        while (path && *path && ndirs < 8) {
            char one[TND_MAX_PATH]; UINTN k = 0;
            while (*path && *path != ';' && k + 1 < sizeof(one)) one[k++] = *path++;
            one[k] = 0;
            if (*path == ';') path++;
            if (one[0]) t_strncpy(dirs[ndirs++], one, TND_MAX_PATH);
        }
    }

    for (int d = 0; d < ndirs; d++) {
        char cand[TND_MAX_PATH];
        UINTN l = t_strlen(dirs[d]);
        t_strncpy(cand, dirs[d], sizeof(cand));
        if (l && cand[l - 1] != '\\' && l + 1 < sizeof(cand)) { cand[l] = '\\'; cand[l + 1] = 0; }
        t_strncpy(cand + t_strlen(cand), file, sizeof(cand) - t_strlen(cand));
        if (vfs_exists(cand)) { t_strncpy(out, cand, cap); return 1; }
    }
    return 0;
}

/* 带命令行参数跑一个 TNX 程序。
 * Shell 解析完命令行之后走这条路径；tnx_load 自己不带参数是有意的 ——
 * 查看/调试的调用方不关心 argv。 */
EFI_STATUS tnx_run(const char *path, int argc, char **argv, int *outCode) {
    int i;
    gRunArgc = (argc > 8) ? 8 : (argc < 0 ? 0 : argc);
    for (i = 0; i < gRunArgc; i++) gRunArgv[i] = (argv && argv[i]) ? argv[i] : "";
    return tnx_load(path, outCode, 0);
}

/* ============================================================================
 * **从已经读进内存的映像启动。**
 *
 * 存在这个入口，是因为驱动必须在**任何一个驱动跑起来之前**全部读进内存：
 * NVMe 驱动一复位控制器，固件挂着的那个卷就作废了，后面要打开的文件会得到
 * EFI_MEDIA_CHANGED —— 实测 VMware 和 VirtualBox 都是同一个文件、同一句话。
 *
 * buffer 归本函数所有（成功失败都会 kfree），调用方不要再碰它。
 * ==========================================================================*/
static UINT64 gResumeBase = 0, gResumeEntry = 0;

/* **阶段 B 再进一次入口。**
 *
 * 驱动映像在阶段 A 已经载入并调过一次入口（那次走 tnx_devices()）。
 * 这里不再读文件、不再搬段：窗口没变，入口地址也没变，直接再进一次。
 * SDK 的 tnx_entry 会看 caps() 判断当前阶段，于是这次走 tnx_main()。 */
UINT64 tnx_last_base(void)  { return gResumeBase; }
UINT64 tnx_last_entry(void) { return gResumeEntry; }

/* **按记录指定的窗口再进一次。**
 *
 * 全局的 base/entry 只记得「最后一次载入的那个」—— 而驱动有四个，
 * 认领完之后全局就只剩最后一个。用它来 resume，四个驱动会全部跑成
 * 最后那一个（实测：只有 AHCI 注册，NVMe 一块盘都不出现）。
 * 所以调用方必须把「哪个窗口、哪个入口」一起传进来。 */
EFI_STATUS tnx_resume_at(UINT64 base, UINT64 entry, int *outCode) {
    void *stackTop;
    int rc;
    if (!base || !entry) return EFI_LOAD_ERROR;
    stackTop = (void *)(UINTN)(base + TNX_WINDOW_SIZE - 64);
    api_setup(gRunArgc, gRunArgv);
    rc = tnx_call_on_stack(stackTop, (void *)(UINTN)entry, api_get_table());
    api_teardown();
    if (outCode) *outCode = rc;
    return EFI_SUCCESS;
}

EFI_STATUS tnx_resume(int *outCode) {
    void *stackTop;
    int rc;

    if (!gResumeEntry) return EFI_LOAD_ERROR;   /* 还没有任何映像被载入过 */
    stackTop = (void *)(UINTN)(gResumeBase + TNX_WINDOW_SIZE - 64);
    api_setup(gRunArgc, gRunArgv);
    rc = tnx_call_on_stack(stackTop, (void *)(UINTN)gResumeEntry, api_get_table());
    api_teardown();
    if (outCode) *outCode = rc;
    return EFI_SUCCESS;
}

EFI_STATUS tnx_image(const char *path, void *file, UINTN fsize, int *outCode, int verbose) {
    TNX_HEADER *h;
    TNX_SECTION *sec;
    const char *why = 0;
    EFI_STATUS s;
    UINT64 entryRva, imageSize, imageBase;
    int rc = -1;

    if (outCode) *outCode = -1;

    if (verbose) { con_puts("\r\n  [TNX] "); con_puts(path); con_puts("\r\n"); }

    if (!file || fsize < sizeof(TNX_HEADER)) { kfree(file); gFails++; return EFI_LOAD_ERROR; }

    h = (TNX_HEADER *)file;

    /* **阶段能力不符就拒绝，而不是让它跑起来再崩。**
     *
     * 需要固件文件系统的程序只能在阶段 A 跑：exitboot 之后固件的文件系统、
     * 内存池、回调全部作废。让它跑，它会在某个完全无关的时刻崩 —— 那是最
     * 难查的一类。这里直接说清楚，一句话就能让人知道该把它放进 autoexec。 */
    if ((h->Flags & TNX_FLAG_NEEDS_FW_FS) && gBsGone) {
        con_puts("        REJECTED: needs the firmware file system ");
        con_puts("(stage A only) -- this is stage B, boot services are gone\r\n");
        con_puts("        put it in autoexec.bat instead of autotnxr.bat\r\n");
        log_puts("[log] tnx reject: needs fw fs but boot services are gone\r\n");
        kfree(file);
        gFails++;
        return EFI_UNSUPPORTED;
    }

    s = validate(h, fsize, &why);
    if (EFI_ERROR(s)) {
        con_puts("        REJECTED: "); con_puts(why); con_puts("\r\n");
        log_puts("[log] tnx reject: "); log_puts(why); log_puts("\r\n");
        kfree(file);
        gFails++;
        return s;
    }

    if (verbose) {
        con_puts("        image "); con_u64(h->ImageSize);
        con_puts(" bytes @ "); con_hex(h->ImageBase);
        con_puts("\r\n        entry RVA "); con_u64(h->EntryRVA);
        con_puts("   sections "); con_u64((UINT64)h->SectionCount);
        con_puts("\r\n");
    }

    /* 段表 */
    sec = (TNX_SECTION *)((UINT8 *)file + h->HeaderSize);
    for (UINT32 i = 0; i < h->SectionCount; i++) {
        if (verbose) {
            char fs[5]; sec_flags_str(sec[i].Flags, fs);
            con_puts("        #"); con_u64(i);
            con_puts("  "); con_puts(tag_name(sec[i].Tag));
            con_puts("  "); con_puts(fs);
            con_puts("   file "); con_u64(sec[i].FileSize);
            con_puts("  mem "); con_u64(sec[i].MemSize);
            con_puts("  rva "); con_hex(sec[i].RVA);
            con_puts("\r\n");
        }

        /* 逐段校验 —— 任何一条不过就整体拒绝，不做部分加载 */
        if (sec[i].Tag != TNX_TAG_CODE && sec[i].Tag != TNX_TAG_DATA &&
            sec[i].Tag != TNX_TAG_RODT && sec[i].Tag != TNX_TAG_RSRC &&
            sec[i].Tag != TNX_TAG_SIGN) {
            con_puts("        REJECTED: unknown section tag\r\n"); goto reject;
        }
        if (sec[i].FileSize > sec[i].MemSize) {
            con_puts("        REJECTED: FileSize > MemSize\r\n"); goto reject;
        }
        if ((sec[i].Flags & TNX_SEC_ZERO) && sec[i].FileSize != 0) {
            con_puts("        REJECTED: ZERO section carries file data\r\n"); goto reject;
        }
        if (sec[i].FileOffset + sec[i].FileSize > (UINT64)fsize) {
            con_puts("        REJECTED: section data past end of file\r\n"); goto reject;
        }
        if (sec[i].RVA + sec[i].MemSize > h->ImageSize) {
            con_puts("        REJECTED: section runs past image end\r\n"); goto reject;
        }
        if (sec[i].RVA & (TNX_SECTION_ALIGN - 1)) {
            con_puts("        REJECTED: section RVA not 16-byte aligned\r\n"); goto reject;
        }
    }

    /* --- 清零整个映像窗口，再逐段搬 ---
     *
     * **清的是这个文件自己的窗口**，不是「那个固定地址」。
     * 驱动常驻在它自己的窗口里，程序加载时碰不到它 —— 这就是多窗口的全部意义。
     *
     * imageBase 必须在 kfree(file) 之前拷出来：h 指向 file 内部，释放后就悬空了。 */
    entryRva  = h->EntryRVA;
    imageSize = h->ImageSize;
    imageBase = h->ImageBase;
    t_memzero((void *)(UINTN)imageBase, (UINTN)imageSize);

    for (UINT32 i = 0; i < h->SectionCount; i++) {
        UINT8 *dst = (UINT8 *)(UINTN)(imageBase + sec[i].RVA);
        if (sec[i].FileSize) t_memcpy(dst, (UINT8 *)file + sec[i].FileOffset, (UINTN)sec[i].FileSize);
        if (sec[i].MemSize > sec[i].FileSize)
            t_memzero(dst + sec[i].FileSize, (UINTN)(sec[i].MemSize - sec[i].FileSize));
    }

    /* **回读几个位置，确认"写进去的"和"读出来的"一致。**
     *
     * 起因：用 QEMU 的 pmemsave 抓 0x2800000 那段物理内存做快照，
     * 发现 0x0F30 处是固件残留、加载之后都没变；而 0x1F30 处变了但内容不对。
     * 两种可能：(a) 加载器没写那里 (b) 虚拟 0x2800000 和物理 0x2800000 不是一回事。
     * 这几行直接回答：内核自己按虚拟地址读回来的值，和文件里的字节对不对得上。 */
    /* **源 vs 目标逐点对比。**
     *
     *   file 缓冲区里的字节（也就是从磁盘读进来的原始数据）
     *   映像里的字节（也就是拷贝之后、CPU 会执行的那份）
     *
     * 两者一致而内容错 -> 读盘没读对（FAT / VFS 那条路）
     * 两者不一致       -> 拷贝没拷对（加载器本身）
     * 两者都对而程序仍崩 -> 之后被踩了
     *
     * 这条链是唯一能把"文件系统的锅"和"加载器的锅"分开的办法。 */
    {
        UINT8 *src0 = (UINT8 *)file + sec[0].FileOffset;
        log_kv_u64("tnx.sec0.filesize", sec[0].FileSize);
        log_kv_u64("tnx.sec0.fileoff",  sec[0].FileOffset);
        log_kv_u64("tnx.sec0.rva",      sec[0].RVA);

        log_kv_u64("tnx.src.f30",  *(volatile UINT64 *)(UINTN)(src0 + 0x0F30));
        log_kv_u64("tnx.dst.f30",  *(volatile UINT64 *)(UINTN)(imageBase + 0x0F30));
        log_kv_u64("tnx.src.1f30", *(volatile UINT64 *)(UINTN)(src0 + 0x1F30));
        log_kv_u64("tnx.dst.1f30", *(volatile UINT64 *)(UINTN)(imageBase + 0x1F30));
        log_kv_u64("tnx.src.last", *(volatile UINT64 *)(UINTN)(src0 + sec[0].FileSize - 8));
        log_kv_u64("tnx.dst.last", *(volatile UINT64 *)(UINTN)(imageBase + sec[0].FileSize - 8));
    }

    kfree(file);
    file = 0;

    log_kv_u64("tnx.load.imageBase", imageBase);
    log_kv_u64("tnx.load.imageSize", imageSize);
    log_kv_u64("tnx.load.entryRva", entryRva);

    /* --- 跑 ---
     * 直接敲程序名执行时（verbose = 0）不打印加载器自己的东西 ——
     * DOS 跑一个程序也不会先跟你汇报段表。只有返回值非 0 才吭一声。 */
    if (verbose) con_puts("        running ...\r\n");
    {
        TNX_ENTRY entry = (TNX_ENTRY)(UINTN)(imageBase + entryRva);
        /* **栈顶在窗口末端**：映像在窗口底部，栈从顶上往下长，中间空着 7 MB 多。 */
        void *stackTop = (void *)(UINTN)(imageBase + TNX_WINDOW_SIZE - 64);
        log_kv_u64("tnx.stack.top", (UINT64)(UINTN)stackTop);
        log_kv_u64("tnx.stack.imageBase", (UINT64)imageBase);
        api_setup(gRunArgc, gRunArgv);      /* 装好 fd 0/1/2 与 argv */

        /* **状态槽：窗口最后 8 字节。**
         *
         * 栈从 stackTop（窗口末端 - 64）往下长，所以这 8 字节不归栈用。
         * tnx_entry 的第一条指令会把"它实际收到的 api 指针"写进来。
         * 这里调用前清零、调用后读回，和 api_get_table() 一比就知道
         * MS->SysV 桥有没有把第三个参数传对。
         *
         * 起因：gApi 里出现了一个 32 位符号扩展的野值 0xFFFFFFFFC7EBEC0D，
         * 而它只可能来自 tnx_entry 的入参。这个比对是唯一直接的判定。 */
        {
            volatile UINT64 *slot = (volatile UINT64 *)(UINTN)(imageBase + TNX_WINDOW_SIZE - 8);
            /* **先确认栈顶和状态槽所在的页是映射着的。**
             *
             * 窗口是 8 MiB，映像只有几 KB，栈从末端往下长。但"物理内存归我们了"
             * 不等于"固件的页表把这段虚拟地址映射了" —— 这是 AUDIT 里的怀疑 1。
             * 如果末端没映射，callq 压返回地址的那一刻就缺页，
             * 表现出来就是"程序还没进去就崩了"。 */
            {
                PAGING_WALK w;
                paging_walk((UINT64)(UINTN)stackTop, &w);
                log_kv_u64("tnx.stack.present", w.Present);
                log_kv_u64("tnx.stack.entry",   w.Entry);
                paging_walk((UINT64)(UINTN)(imageBase + TNX_WINDOW_SIZE - 8), &w);
                log_kv_u64("tnx.slot.present", w.Present);
                paging_walk((UINT64)(UINTN)entry, &w);
                log_kv_u64("tnx.entry.present", w.Present);
                log_kv_u64("tnx.entry.phys",    w.Phys);
            }
            UINT64 expected = (UINT64)(UINTN)api_get_table();
            *slot = 0;
            rc = tnx_call_on_stack(stackTop, (void *)entry, api_get_table());
            log_kv_u64("tnx.entry.expected", expected);
            log_kv_u64("tnx.entry.received", *slot);
            log_kv_u64("tnx.entry.match", (*slot == expected) ? 1 : 0);
            if (*slot != 0 && *slot != expected) {
                con_puts("        ** tnx_entry got the wrong api pointer: ");
                con_hex(*slot);
                con_puts(" != "); con_hex(expected); con_puts(" **\r\n");
            }
        }
        api_teardown();                     /* 关掉程序忘了关的句柄 */
    }
    if (verbose || rc != 0) {
        /* **按有符号打。** DOS 的退出码负数表示错误，
         * 硬转成无符号会打成 18446744073709551611 —— 看不出是 -5。 */
        con_puts("        returned "); tnx_put_rc(rc);
        con_puts("\r\n");
    }

    /* **记住这个窗口和入口。**
     *
     * 驱动是「一个映像进两次」：阶段 A 调 tnx_devices() 认领，阶段 B 调
     * tnx_main() 运转。第二次不再重新读文件、也不再搬段 —— 映像还在窗口里，
     * 直接再进一次入口就行。 */
    gResumeBase = imageBase;
    gResumeEntry = imageBase + entryRva;

    gLoads++; gLastSize = imageSize; gLastCode = rc;
    if (outCode) *outCode = rc;
    return EFI_SUCCESS;

reject:
    kfree(file);
    gFails++;
    return EFI_LOAD_ERROR;
}

/* 按路径加载：先读文件，再交给 tnx_image。 */
EFI_STATUS tnx_load(const char *path, int *outCode, int verbose) {
    void *file = 0;
    UINTN fsize = 0;
    EFI_STATUS s = read_whole(path, &file, &fsize);

    if (EFI_ERROR(s) || !file) {
        con_puts("  cannot read "); con_puts(path);
        con_puts("  ("); con_puts(vfs_efi_error(s)); con_puts(")\r\n");
        gFails++;
        return s;
    }
    return tnx_image(path, file, fsize, outCode, verbose);
}

/* ---------------------------------------------------------------- 只看不跑 */
int tnx_info(const char *path) {
    void *file = 0;
    UINTN fsize = 0;
    TNX_HEADER *h;
    TNX_SECTION *sec;
    EFI_STATUS s = read_whole(path, &file, &fsize);

    if (EFI_ERROR(s) || !file) {
        con_puts("  cannot read "); con_puts(path); con_puts("\r\n");
        return 0;
    }
    h = (TNX_HEADER *)file;
    con_puts("\r\n  TNX: "); con_puts(path);
    con_puts("   ("); con_u64((UINT64)fsize); con_puts(" bytes on disk)\r\n");

    if (h->Magic != TNX_MAGIC) {
        con_puts("        REJECTED: bad magic, not a TNX file\r\n");
        kfree(file);
        return 0;
    }
    /* 版本是**两段式**：major 在高 16 位，minor 在低 16 位。
     * 0x00010000 = 1.0，0x00010001 = 1.1 —— 别当成 major.minor.patch。 */
    con_puts("        version  "); con_u64(h->Version >> 16); con_puts(".");
    con_u64(h->Version & 0xFFFF); con_puts("\r\n");
    con_puts("        header   "); con_u64(h->HeaderSize); con_puts(" bytes\r\n");
    {
        static const char hexd[] = "0123456789ABCDEF";
        /* v1.0 的文件没有这一个字段，按 AMD64 显示（见规范 3.3） */
        tnx_u8 vm = (h->Version == TNX_VERSION_10) ? TNX_MACHINE_AMD64 : (tnx_u8)h->Machine;
        char hx[3];
        hx[0] = '0'; hx[1] = hexd[vm & 0xF]; hx[2] = 0;
        con_puts("        machine  0x"); con_puts(hx);
        con_puts("  "); con_puts(tnx_machine_name(vm));
        if (h->Version == TNX_VERSION_10) con_puts("   (v1.0: no Machine field, assumed AMD64)");
        con_puts("\r\n");
    }
    con_puts("        flags    "); con_hex(h->Flags); con_puts("\r\n");
    con_puts("        image    "); con_u64(h->ImageSize); con_puts(" bytes, entry RVA ");
    con_u64(h->EntryRVA); con_puts("\r\n");
    /* 这个文件会用**哪个**窗口 —— 一眼看出它是程序还是驱动 */
    con_puts("        window   "); con_u64(h->ImageBase);
    con_puts(h->ImageBase == TNX_PROG_BASE ? "   (program, loads fresh each run)"
                                           : "   (driver, stays resident)");
    con_puts("\r\n");
    con_puts("        sections "); con_u64((UINT64)h->SectionCount); con_puts("\r\n");

    sec = (TNX_SECTION *)((UINT8 *)file + h->HeaderSize);
    for (UINT32 i = 0; i < h->SectionCount && i < 32; i++) {
        char fs[5]; sec_flags_str(sec[i].Flags, fs);
        con_puts("          "); con_puts(tag_name(sec[i].Tag));
        con_puts("  "); con_puts(fs);
        con_puts("   file "); con_u64(sec[i].FileSize);
        con_puts(" -> mem "); con_u64(sec[i].MemSize);
        con_puts("   rva "); con_u64(sec[i].RVA);
        con_puts("\r\n");
    }
    kfree(file);
    return 1;
}

/* 退出码按**有符号**打。DOS 的退出码负数表示错误 ——
 * 硬转成无符号会打成 18446744073709551611，看不出那是 -5。 */
static void tnx_put_rc(int rc) {
    if ((INT64)rc < 0) { con_puts("-"); con_u64((UINT64)(-(INT64)rc)); }
    else               { con_u64((UINT64)rc); }
}

void tnx_report(void) {
    con_puts("\r\n  TNX: ");
    con_u64(gLoads); con_puts(" run, "); con_u64(gFails); con_puts(" rejected");
    if (gLoads) {
        con_puts("   last: "); con_u64(gLastSize); con_puts(" bytes, returned ");
        tnx_put_rc(gLastCode);
    }
    con_puts("\r\n");
    for (int w = 0; w < TNX_WINDOW_COUNT; w++) {
        /* 程序窗口和驱动窗口分开列 —— 看到「哪个窗口被程序占了」是排障的第一步 */
        con_puts(w == 0 ? "  window prog    " : "  window driver  ");
        con_u64(kWindows[w]);
        con_puts(" .. "); con_u64(kWindows[w] + TNX_WINDOW_SIZE); con_puts("\r\n");
    }
    log_kv_u64("tnx.loads", gLoads);
    log_kv_u64("tnx.fails", gFails);
}