/* ============================================================================
 * TNDDOS — 内部公共接口
 * ==========================================================================*/
#ifndef TND_H
#define TND_H

#include "efi.h"
#include "tnd_utf8.h"
#include "tnx.h"
#include "tnd_api.h"   /* TND_API_TABLE —— 程序运行环境的类型 */

/* ---------------------------------------------------------------- 地址图
 * 在此之前 TNDDOS 没有地址规划：PMM 从 1MB 起首次适配地发页，
 * 内核被固件扔在 ~221MB，谁也不管谁。TNX 强制固定加载地址，这张图就躲不掉了。
 *
 *   0x0000000000000000 - 0x00000000000FFFFF   保留（实模式 / BIOS 遗迹）
 *   0x0000000000100000 - 0x0000000000FFFFFF   PMM 常规分配区（内核堆在这里长）
 *   0x0000000001000000 - 0x00000000017FFFFF   TNX 程序映像窗口（固定，PMM 永不发放）
 *   0x0000000001800000 - .....................  其余交给 PMM
 *
 * 窗口由 PMM 在初始化时就占住（标位图 + 真向固件 AllocatePages），
 * 否则堆会先把它吃掉，加载程序就永远失败。
 */
/* **映像窗口不止一个。** 每个窗口一个固定基址 ——
 * 这正是「无重定位」这条反目标的代价，也是它的收益：加载器不用做任何重定位。
 *
 * 为什么要两个：**驱动是常驻的，程序是临时的。**
 * 只有一个窗口的话，加载程序之前那次清零会把常驻的驱动一起抹掉。
 * 分了窗口，加载程序只清它自己那一块，碰不到驱动。 */
/* **程序窗口从 0x1000000 挪到了 0x2800000。**
 *
 * 原因：0x1000000..0x1800000 在退出 Boot Services 之前被固件占着，
 * AllocatePages(AllocateAddress) 拿不到。拿不到的那一个窗口，加载器会拒绝，
 * 于是所有 TNX 外部程序（tree / attrib / fc / more）在退出前全部
 *   REJECTED: ImageBase is not a registered window
 * 而那句话会把人往"基址写错了"的方向带 —— 其实基址是对的，是地址本身不可用。
 *
 * 0x2800000 是探测出来的：开机时挨个试 AllocatePages(AllocateAddress)，
 * 它和 0x3000000 都是空的，而 0x1000000 是 taken。
 * 窗口 8 MiB，所以占 0x2800000..0x3000000，正好接在驱动窗口后面，不重叠。
 *
 * **改这里必须同时改 SDK/linker/tnx.ld 的默认基址，并重链所有 TNX 程序。** */
#define TNX_PROG_BASE    0x0000000002800000ULL   /* 40 MiB —— 程序窗口 */
#define TNX_DRIVER_BASE  0x0000000002000000ULL   /* 32 MiB —— 驱动窗口，常驻 */
#define TNX_WINDOW_SIZE  0x0000000000800000ULL   /*  8 MiB，每个窗口一样大 */

/* **驱动窗口里一格的大小。** 8 MiB / 1 MiB = 8 个驱动槽。
 *
 * 2026-10 踩过：所有驱动都链到同一个基址 0x2000000，加载第二个就把第一个
 * 整段覆盖了 —— 症状是「调用第一个驱动的回调时跳进一段函数序言」，
 * 看不出和「加载了第二个驱动」有任何关系。所以每个驱动有自己的槽。 */
#define TNX_DRIVER_SLOT_SIZE  0x0000000000100000ULL   /* 1 MiB */
#define TNX_DRIVER_SLOTS      8

/* 旧名字，等于程序窗口。大量代码还在用它。 */
#define TNX_IMAGE_BASE   TNX_PROG_BASE

#define TND_NAME    "TNDDOS"
#define TND_ALIAS   "2NDDOS"
#define TND_VERSION "0.3.2-M4-SP2.5"

/* 系统文件布局：除 BOOTX64.EFI 外全部在 \EFI\TNDOS\ */
#define TND_DIR        "\\EFI\\TNDOS"
#define TND_KERNEL     "\\EFI\\TNDOS\\kernel.efi"
#define TND_EFIDOS_SYS "\\EFI\\TNDOS\\efidos.sys"   /* 系统配置，先加载 */
#define TND_CONFIG_SYS "\\EFI\\TNDOS\\config.sys"   /* 用户配置 */
#define TND_AUTOEXEC   "\\EFI\\TNDOS\\autoexec.bat"
/* 阶段能力位在 tnd_api.h 里（对外契约），这里不重复定义。 */

int      handoff_init(void);                                  /* 阶段 A：划出交接区 */
int      handoff_put(const char *tag, const void *src, UINT32 len);
int      handoff_get(const char *tag, void *dst, UINT32 cap);
void     handoff_sweep(const char *when);                     /* 边界处记账 */
UINT32   tnd_caps(void);
const void *tnd_fw_table(void);          /* 阶段 A 才非 0 */
void       *tnd_fw_image_handle(void);   /* 阶段 A 才非 0 */

#define TND_AUTOTNX  "\\EFI\\TNDOS\\autotnxr.bat"   /* stage B startup script */

#define TND_MAX_LINE   256
#define TND_MAX_ENV    64
#define TND_FILE_CAP   16384   /* 配置文件足够 */
#define TND_BLOB_CAP   65536   /* 读 PE 映像用 */
#define TND_MAX_MODULES 16
#define TND_MAX_PATH   256

/* 全局运行环境，由各入口填好 */
typedef struct {
    EFI_HANDLE        ImageHandle;
    EFI_SYSTEM_TABLE *ST;
    EFI_BOOT_SERVICES    *BS;
    EFI_RUNTIME_SERVICES *RT;
    EFI_SERIAL_IO_PROTOCOL *Ser;
    EFI_FILE_PROTOCOL *Root;            /* ESP 根目录 */
    EFI_HANDLE EspHandle;               /* ESP 设备句柄 */
} TND_ENV;

extern TND_ENV gEnv;

/* ============================ 模块框架 ==================================== */
typedef struct {
    const char *name;
    const char *desc;
    int (*init)(void);          /* 返回 0 = 失败，非 0 = 成功 */
} TND_MODULE_DEF;

/* **Boot Services 已经交还给固件了吗。**
 * ExitBootServices 之后它是 1 —— 所有走固件的路（ConIn / Stall / SFS /
 * LoadImage / AllocatePool）都不再可用。凡是运行时会分支的地方都看它。 */
extern int gBsGone;
int  boot_exit(void);            /* 0 = 成功 */

extern const TND_MODULE_DEF gModTrap;   /* 最前：异常处理得先装好 */
extern const TND_MODULE_DEF gModVfs;
extern const TND_MODULE_DEF gModPmm;
extern const TND_MODULE_DEF gModHeap;
extern const TND_MODULE_DEF gModDrv;
extern const TND_MODULE_DEF gModTnx;
extern const TND_MODULE_DEF gModConf;
extern const TND_MODULE_DEF gModPci;
extern const TND_MODULE_DEF gModBlk;    /* 块设备层 */
extern const TND_MODULE_DEF gModFat;    /* FAT 文件系统（不靠固件） */

/* ---- PCI（kernel/pci.c）
 * 走 ECAM（内存映射的配置空间）—— 内核是 MS ABI，碰不到 0xCF8/0xCFC。
 * 设备扫出来之后交给驱动模型认领，别的驱动不用自己碰 PCI。 */
int      pci_init(void);
void     pci_scan(void);
int      pci_ready(void);
UINT64   pci_ecam_base(void);
UINT32   pci_read32(UINT8 bus, UINT8 dev, UINT8 fn, UINT8 off);
/* 把一个 PCI 设备从固件的驱动手里摘下来（DisconnectController）。
 * 返回被摘掉的驱动个数；0 = 没找到那个设备，<0 = 内核这边出错。 */
int      pci_disown(int bus, int dev, int fun);
void pci_own_defer(int bus, int dev, int fun);   /* 先登记，等驱动阶段结束再摘 */
void pci_flush_deferred(void);                   /* 统一执行上面的登记 */
int      pci_device_count(void);
const TND_DEVICE *pci_device(int i);
void     pci_report(void);

void module_init_all(void);
void module_report(void);

/* ============================ 驱动加载（DEVICE=） ======================== */
#define TND_MAX_DRIVERS 16
#define TND_MAX_BLK     64      /* 最多几个块设备（磁盘 + 分区；一个盘通常切 1-4 个） */

/* ------------------------------------------------------- 块设备层（blk 模块）
 * 驱动通过 API 的 blk_register 把读扇区交进来，文件系统从这里取。 */
int                blk_register(const TND_BLOCK *b);   /* API 那边转发到这里 */
int                blk_register_storage(const TND_STORAGE *st);   /* 存储后端接口 -> 块设备 */
int                blk_count(void);
int                blk_cur_ctx(void);   /* 正在为第几个块设备服务（0 起） */
int                blk_add_partition(int parent, UINT64 lba, UINT64 sectors, const char *name);
int                blk_is_partition(int idx);   /* 1 = 这是分区，不是整盘 */
const TND_BLOCK   *blk_at(int i);
int                blk_read(int idx, UINT64 lba, UINT32 count, void *buf);
int                blk_write(int idx, UINT64 lba, UINT32 count, const void *buf);

/* ------------------------------------------------------- FAT 文件系统（fat 模块）
 * 在块设备上找一个 FAT 卷并读它。**不依赖任何固件服务。** */
int  fat_mount(int blkIdx);
void fat_report(void);        /* 把根目录列出来 */
int  fat_selftest(void);      /* FATWRITE：建 / 写 / 读回 / 比对 */
void fat_list(const char *path);   /* 列指定目录；path 为空 = 当前目录 */
int  fat_read_text(const char *path, char *buf, UINTN cap, UINTN *outLen);
int  fat_mkdir(const char *path);
int  fat_exists(const char *path);
int  fat_read_alloc(const char *path, void **out, UINTN *outLen);
void fat_resolve(const char *in, char *out, UINTN cap);   /* DOS 路径 -> FatFs 路径 */
int  fat_unlink(const char *path);
int  fat_rmdir(const char *path);    /* 目录必须空,否则拒绝 */
int  fat_rename(const char *from, const char *to);
int  fat_copy(const char *from, const char *to);
int  fat_ready(void);
int  fat_mount_any(void);   /* 幂等：把所有块设备都挂上 */
int  fat_vol_count(void);   /* 已挂载的卷数 */
int  fat_use(int idx);      /* 切换当前卷（换入换出），成功返回 1 */
const char *fat_vol_label(int idx);   /* BPB 里的卷标，没有则 "(no label)" */
int  fat_stat(const char *path, UINT32 *sizeOut, UINT32 *attrOut);

/* 目录枚举：取 dirPath 里的第 index 项（8.3 名字）。
 * 给 api.c 的 findfirst/findnext 用 —— 按序号取，调用方自己递增，
 * 这样不需要维护任何句柄状态。attr 里 TND_ATTR_DIR 表示目录。 */
int  fat_enum(const char *dirPath, int index, char *name, UINTN nameCap,
              UINT32 *attrOut, UINT32 *sizeOut);
int  drv_init(void);
EFI_STATUS drv_load(const char *path);
EFI_STATUS drv_stage(const char *path);      /* 只读进内存，不运行 */
EFI_STATUS drv_stage_class(const char *path, UINT32 cls8);  /* 没有对应 PCI class 就跳过 */
EFI_STATUS drv_start_all(void);             /* 阶段 B：把读好的按顺序启动 */
void       drv_start_efi(void);             /* 阶段 A：只跑 EFI 驱动（固件跑） */
void       drv_claim_all(void);             /* 退出步骤：TNX 驱动只认领，不运转 */

/* ---- 驱动模型（v2.5）：驱动是 TNX 程序，调 drv_register 登记自己后常驻。
 * 返回 0 成功；负数是具体原因，**名字重复也失败，不静默覆盖**。 */
int  drv_register(const TND_DRIVER_DESC *d);
int  drv_desc_count(void);
const TND_DRIVER_DESC *drv_desc(int i);

/* 驱动模型另一半：设备从哪来。内置设备（8042 之类）现在只有一张静态表；
 * PCI 设备将来由 PCI 总线驱动产出。drv_scan() 把已知设备过一遍让人认领。 */
void   drv_scan(void);
int    drv_binding_count(void);
const TND_DRIVER_DESC *drv_binding_desc(int i);
const TND_DEVICE      *drv_binding_dev(int i);
void  *drv_binding_ctx(int i);
void drv_report(void);
int  drv_count(void);
int  drv_ok_count(void);

/* ============================ TNX 加载器 ================================= */
int  tnx_init(void);
EFI_STATUS tnx_load(const char *path, int *outCode, int verbose);
EFI_STATUS tnx_image(const char *name, void *file, UINTN fsize, int *outCode, int verbose);
EFI_STATUS tnx_resume(int *outCode);   /* 阶段 B：在同一个窗口里再进一次入口 */
EFI_STATUS tnx_resume_at(UINT64 base, UINT64 entry, int *outCode);
UINT64     tnx_last_base(void);
UINT64     tnx_last_entry(void);
EFI_STATUS tnx_run(const char *path, int argc, char **argv, int *outCode);

/* ============================ 程序运行环境（API v2） ==================== */
void  api_setup(int argc, char **argv);      /* 程序开跑前：装好 fd 0/1/2 与 argv */
void  api_teardown(void);                    /* 程序返回后：关掉它没关的句柄 */
int   api_redirect_stdout(const char *path, int append);   /* 重定向，返回 1 成功 */
int   api_redirect_stdin(const char *path);
void  api_restore_stdio(void);
const TND_API_TABLE *api_get_table(void);
int  tnx_info(const char *path);
int  tnx_find(const char *name, char *out, UINTN cap);
void tnx_report(void);

/* ============================ 日志 / 控制台 =============================== */
void log_init(EFI_SYSTEM_TABLE *st);
void log_puts(const char *s);
void log_putc(char c);
void log_u64(UINT64 v);
void log_hex(UINT64 v);
void log_kv(const char *k, const char *v);
void log_kv_u64(const char *k, UINT64 v);

void con_puts(const char *s);
void con_putc(char c);
void con_write(const char *s, UINTN n);
void con_set_attr(UINTN attr);
void con_reset_attr(void);
void con_cursor(int visible);
UINTN con_cols(void);
UINTN con_rows(void);
void  con_gotoxy(UINTN x, UINTN y);

/* **光标位置也必须走后端接口。**
 * 教训：shell 的行编辑原来直接读 gEnv.ST->ConOut->Mode->CursorColumn/Row，
 * 切到 fb 之后那是**过期值** —— 我们自己写像素，从来没通知过 ConOut。
 * 结果重画落在错误位置，屏幕上出现 "ddidir" 这种鬼东西（命令本身是对的，
 * 只是显示乱了）。任何"当前光标在哪"的问题，答案只能来自当前后端。 */
void  con_getxy(UINTN *x, UINTN *y);
UINTN con_get_attr(void);

/* ---- Unicode 基础（lib/uni.c）
 * 字宽和字体无关：字体决定"画成什么样"，字宽决定"占几格"。
 * 中文排版错位是布局问题，不是字形问题 —— 所以这两件事要分开修。 */
/* ---- 点阵字体（lib/font.c）----
 * 字体是**我们的数据**，不是固件服务 —— UEFI 的字体协议是 Boot Services，
 * ExitBootServices 之后就没了。所以从磁盘读进来，之后不依赖固件。
 * 没加载成功时调用方退回内嵌的 8x12 字体，控制台照样能用。 */
/* ---- 端口 I/O
 * 内核是 MS ABI，**不能用内联汇编**（x64 上 MSVC/clang 都不支持）。
 * 所以用 clang 的 MS 内建函数；因为 -ffreestanding 没有 intrin.h，自己声明。
 * （TNX 驱动是 SysV，那边可以直接写内联汇编 —— 两条路都验证过。） */
UINT8          __inbyte(unsigned short Port);
void           __outbyte(unsigned short Port, unsigned char Data);
unsigned short __inword(unsigned short Port);
void           __outword(unsigned short Port, unsigned short Data);
unsigned long  __indword(unsigned short Port);
void           __outdword(unsigned short Port, unsigned long Data);

/* ---- PS/2 键盘（kernel/ps2.c）
 * **暂时编进内核** —— 驱动接口定了之后再抽成 TNX 驱动。
 * ps2_poll() 返回：>0 一个 ASCII；0 没按键；-1 是没产出字符的键。 */
int  ps2_init(void);
int  ps2_poll(void);
int  ps2_ready(void);
int  ps2_shift(void);
int  ps2_ctrl(void);
int  ps2_alt(void);
void ps2_echo_test(void);

/* ---- TNX 架构标识（kernel/tnx.c）
 * 只给显示用。加载器内部只跟编译期的 TND_BUILD_MACHINE 比，**不查表**。 */
const char *tnx_machine_name(tnx_u8 m);

/* ---- 单调时基（lib/time.c）
 * **不需要 IDT**：ticks() 是读时基，不是等中断。关掉时返回 0，不给假值。
 * 开关：SET TNDDOS_TIMER=ON|OFF（efidos.sys / config.sys）。 */
void   t_time_init(void);
int    t_time_on(void);
UINT64 t_time_ms(void);

int          font_load(const char *dosPath);

/* **字体文件的读取钩子。**
 *
 * font.c 留在 LibSrc 里（引导器和内核都要编），所以它不能直接依赖内核的
 * FAT 驱动。但字体是在**退出启动服务之后**才加载的（CONSOLE fb 在 autoexec
 * 里跑），那时固件的 SimpleFileSystem 已经没了 —— 字读不到，中文就退回
 * 内置的 8x12 点阵。
 *
 * 所以留一个函数指针：谁有文件系统谁就把它接上。内核在 vfs_init 里接
 * fat_read_alloc。约定和 EFI 一致：返回 0 = 成功。 */
extern int (*t_font_read_hook)(const char *path, void **out, UINTN *len);
int          font_ready(void);
UINTN        font_cell_h(void);
UINTN        font_narrow_w(void);
UINTN        font_wide_w(void);
const UINT8 *font_lookup(UINT32 cp, UINTN *outW);

int t_utf8_decode(const char *s, UINT32 *outCp);   /* 返回消耗字节数 */
int t_char_width(UINT32 cp);                        /* 0=组合 1=半角 2=全角 */
int   con_set_scale(int percent);
int   con_get_scale(void);
void  con_write_cells(UINTN x, UINTN y, UINTN w, UINTN h, const TND_CELL *cells, UINTN stride);
void  con_fill(UINTN x, UINTN y, UINTN w, UINTN h, UINTN ch, UINTN attr);
void  con_scroll(UINTN x, UINTN y, UINTN w, UINTN h, int dy, UINTN ch, UINTN attr);

/* ========================= 控制台服务层（M4-SP0）=========================
 * 目的是让内核**不再直接依赖 UEFI 的 ConOut**。
 *
 * 为什么必须分层：ExitBootServices 之后 ConOut 会跟着 Boot Services 一起消失，
 * 而输出是唯一能告诉你"为什么崩了"的东西。所以后端必须可换，而且要能提前换。
 *
 * 现在已经有两个后端：
 *   uefi   走 ConOut（默认，成熟）
 *   fb     自己写 framebuffer（GOP 取地址 + 内嵌字体画字）
 *
 * 接口约定：Write 收到的是**已经做过换行翻译**的字节流（\n -> \r\n 在
 * console.c 那一层做完），而且可能含 \0，所以必须带长度、不能靠 strlen。
 * UTF-8 -> 字形的转换由各后端自己负责 —— UEFI 要转 UCS-2，fb 要查码点。 */
typedef struct {
    const char *Name;
    int    (*Init)(void);                        /* 0 = 失败，后端保持不可用 */
    void   (*Write)(const char *s, UINTN n);
    void   (*Clear)(void);
    void   (*GotoXY)(UINTN x, UINTN y);
    void   (*GetXY)(UINTN *x, UINTN *y);
    void   (*SetAttr)(UINTN attr);               /* DOS 属性字节：fg | bg<<4 */
    void   (*Cursor)(int visible);
    UINTN  (*Cols)(void);
    UINTN  (*Rows)(void);

    /* 缩放。后端不支持就返回 0（UEFI 的字体由固件决定，改不了）。
     * 放在接口里而不是让调用方去猜后端是不是 fb —— 那又是绕过服务层。 */
    int    (*SetScale)(int percent);
    int    (*GetScale)(void);

    /* 批量原语。**后端可以不实现** —— 路由层会用 GotoXY+Write 逐格兜底
     * （慢但正确）。所以 UEFI 后端一行都不用改，fb 只加快速路径。 */
    void   (*WriteCells)(UINTN x, UINTN y, UINTN w, UINTN h, const TND_CELL *cells, UINTN stride);
    void   (*Fill)(UINTN x, UINTN y, UINTN w, UINTN h, UINTN ch, UINTN attr);
    void   (*Scroll)(UINTN x, UINTN y, UINTN w, UINTN h, int dy, UINTN ch, UINTN attr);
} TND_CONSOLE;

/* ---------------------------------------------------------- 时基 / 延时
 * t_delay_us 用的是**已校准的 TSC**，不碰任何固件服务 ——
 * ExitBootServices 之后 BS->Stall 就没有了，而等待循环还到处都在用。 */
void        t_delay_us(UINT64 us);
/* 关掉固件的看门狗定时器。**开机第一件事就该做。** 见 util.c 的注释。 */
void        t_disable_watchdog(void);

void        con_register(const TND_CONSOLE *c);

/* ---- 输入后端（和 TND_CONSOLE 一个路数）
 * 上层只问「当前后端」，不问固件。驱动注册一个之后键盘就不再依赖固件。 */
void        in_register(const TND_INPUT *in);
int         in_ready(void);
const char *in_current(void);
int         in_pollkey(void);   /* 非阻塞：(扫描码<<16)|UnicodeChar，0 = 没有 */
int         in_getkey(void);    /* 阻塞 */
int         con_select(const char *name);        /* 1 = 成功 */
const char *con_current(void);
void        con_report(void);                    /* 列出后端；当前那个打 * */

/* 内置的两个后端。注册在 log_init 里，但只**选中** uefi ——
 * fb 要等内核堆就绪、用户显式要求时才 Init（它要分配影子缓冲）。 */
extern const TND_CONSOLE gConUefi;
extern const TND_CONSOLE gConFb;
void con_u64(UINT64 v);
void con_hex(UINT64 v);
void con_clear(void);
void con_kv(const char *k, UINT64 v, const char *unit);   /* 对齐的 "标签 : 数字 单位" */

/* ============================ 字符串 / 内存工具 ========================== */
UINTN t_strlen(const char *s);
int   t_strcmp(const char *a, const char *b);
int   t_strncmp(const char *a, const char *b, UINTN n);
int   t_stricmp(const char *a, const char *b);
int   t_strnicmp(const char *a, const char *b, UINTN n);
void  t_strcpy(char *d, const char *s);
void  t_strncpy(char *d, const char *s, UINTN cap);
void  t_memzero(void *d, UINTN n);
void  t_memcpy(void *d, const void *s, UINTN n);
char *t_skip_ws(char *s);
void  t_rtrim(char *s);
void  t_utoa(UINT64 v, char *out);
int   t_is_space(char c);
int   t_toupper(int c);
void  t_upper(char *s);
const char *t_status_str(EFI_STATUS s);

/* ============================ 文件（UEFI 层） ============================ */
EFI_STATUS t_open_root(EFI_HANDLE image);
EFI_STATUS t_read_file(const char *name, char *buf, UINTN cap, UINTN *outLen);
EFI_STATUS t_read_file_alloc(const char *name, void **buf, UINTN *len);

/* ============================ VFS（M2） ================================== */
#define VFS_SEEK_SET 0

int  vfs_init(void);
const char *vfs_cwd(void);
void vfs_set_drive(char letter);
char vfs_drive(void);
EFI_STATUS vfs_resolve(const char *dos, char *out, UINTN cap);
EFI_STATUS vfs_open(const char *dos, int write, EFI_FILE_PROTOCOL **out);
EFI_STATUS vfs_read_all(const char *dos, char *buf, UINTN cap, UINTN *len);
int  vfs_exists(const char *dos);
EFI_STATUS vfs_create(const char *dos, EFI_FILE_PROTOCOL **out);
EFI_STATUS vfs_truncate(EFI_FILE_PROTOCOL *f);
int  vfs_dir(const char *dos);
int  vfs_type(const char *dos);
int  vfs_mkdir(const char *dos);
int  vfs_rmdir(const char *dos);
int  vfs_unlink(const char *dos);
int  vfs_rename(const char *a, const char *b);
int  vfs_copy(const char *a, const char *b);
int  vfs_chdir(const char *dos);
void vfs_report(void);
int  vfs_mount_all(void);
void vfs_remount(void);
void vfs_state(const char *tag);   /* 诊断：打出盘符 / cwd / 盘符表大小 */   /* 卷表变了之后重建盘符表（幂等） */   /* 枚举 SimpleFileSystem，把其余卷挂成 D: E: ... */
int  vfs_try_chdrive(const char *cmd);   /* 处理 "D:" 这种裸盘符切换 */
const char *vfs_efi_error(EFI_STATUS s);

/* ============================ PMM（M3） ================================== */
typedef struct {
    UINT64 TotalPages;      /* 位图覆盖的物理页总数 */
    UINT64 ManagedPages;    /* 纳入管理的 Conventional 页数 */
    UINT64 FreePages;
    UINT64 UsedPages;
    UINT64 ReserveLowPages; /* 低端保留区（1MB 以下） */
    UINT64 BitmapBytes;
    UINT64 AllocCount;
    UINT64 FreeCount;
    UINT64 FailCount;
} PMM_STATS;

int    pmm_init(void);
void   pmm_stats(PMM_STATS *out);
void   pmm_report(void);
int    pmm_page_is_free(UINT64 addr);   /* 给帧缓冲 WC 做安全检查用 */
int    pmm_window_ok(UINT64 base);      /* 那个 TNX 窗口真的从固件手里拿到了吗 */

/* 给帧缓冲那段内存开/关 write-combining（MTRR）。返回 0 成功。
 * **默认不开**：MTRR 设错会把普通内存变成 WC，那是数据损坏。
 * 所以调用前要过一道道检查，而且掉电即复位。 */
int    fb_set_wc(int on);
UINT64 fb_bench(void);
void   con_fb_sync(void);                    /* 把累积的脏屏一次画出来 */
void   con_fb_defer(int on);
void   con_fb_stats(UINTN *scrolls, UINTN *presents);                 /* 批处理期间推迟重画 */                  /* 量一次帧缓冲顺序写（TSC 增量），只看前后对比 */
int    fb_info(UINT64 *phys, UINT64 *size);   /* 帧缓冲物理基址 / 字节数；0 = 没有 */
UINT64 pmm_alloc_page(void);
UINT64 pmm_alloc_pages(UINTN count);
void   pmm_free_page(UINT64 addr);
void   pmm_free_pages(UINT64 addr, UINTN count);
int    pmm_reserve(UINT64 base, UINTN pages);   /* 1 = 真的从固件手里拿到了 */
int    pmm_selftest(void);

/* ---- 页表（paging.c）----
 *
 * 我们从来没有自己的页表：CR0.PG 一直是 1，CR3 里是固件的表。
 * paging_walk 走**当前** CR3，只读；paging_build 建我们自己的表但**不装**
 * （MMIO 缓存属性没解决之前装上去会黑屏或变慢）。
 *
 * PAGING_WALK 记录一次走表的结果。Present=0 时 Level 指出走到第几级就断了
 * （4=PML4 3=PDPT 2=PD 1=PT），Entry 是那一级的原始表项 —— 出问题时看这两位。 */
typedef struct {
    UINT64 Present;
    UINT64 Writable;
    UINT64 User;
    UINT64 PageSize;     /* 0 = 4 KiB，1 = 1 GiB，2 = 2 MiB */
    UINT64 Phys;         /* 对应到的物理地址（Present 时有效） */
    UINT64 Level;        /* 断在哪一级 */
    UINT64 Entry;        /* 那一级的原始表项 */
} PAGING_WALK;

extern const TND_MODULE_DEF gModPaging;
int    paging_init(void);
void   paging_walk(UINT64 va, PAGING_WALK *out);
int    paging_build(void);
int    paging_install(void);
int    paging_map_wc(UINT64 phys, UINT64 len);   /* 把一段物理区映射成 WC（PAT） */
int    paging_active(void);
UINT64 paging_map_end(void);
UINT64 paging_own_cr3(void);
UINT64 paging_pt_pages(void);
int    paging_selftest(void);

/* ============================ 内核堆（M3） =============================== */
typedef struct {
    UINT64 Chunks;
    UINT64 BlockCount;
    UINT64 FreeBlocks;
    UINT64 UsedBytes;
    UINT64 FreeBytes;
    UINT64 PeakUsed;
    UINT64 AllocCount;
    UINT64 FreeCount;
} HEAP_STATS;

int  heap_init(void);
void *kmalloc(UINTN size);
void  kfree(void *p);
void  heap_stats(HEAP_STATS *out);
void  heap_report(void);
int   heap_selftest(void);

/* ============================ 配置 / 环境 ================================ */
int  conf_init(void);
void conf_parse(const char *path, int isSystem);
const char *env_get(const char *name);
int  env_set(const char *kv);
void env_dump(void);

/* ============================ Shell ====================================== */
int  shell_start(void);
int  shell_preboot(void);   /* stage A: runs autoexec.bat only */
void phase_b(void);         /* 阶段 B：驱动 / 块设备 / 分区 / 挂卷 / 盘符 */
void fb_wc_report(void);    /* 在提示符处重打一次帧缓冲 WC 结论 */
void tnd_reboot(int to_fw, int delay_s);   /* -f 到固件设置；delay 秒后重启 */
void shell_exec_line(char *line);
void shell_exec_batch(const char *label, const char *text, UINTN len);

#endif /* TND_H */