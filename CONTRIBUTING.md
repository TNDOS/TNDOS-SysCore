# 约定 / Conventions

## 0\. AI 参与 / AI contributions

AI 可以写代码，但责任不能外包。

这条不要求你读懂内核 —— 一个补丁为什么会踩坏块设备队列，那是评审要回答的问题。
它只要求你证明：**这段代码在你手上跑过。**

### 测试的四级 —— 每一级包含前面的等级

```
L1  功能        符合预期输入
                「它做的和它说的一样」

L2  普适        合法但未预期：换格式、换尺寸、换数量、换顺序、换加载组合
                「输入没被想到，但仍然是合法的，它依然正确」

L3  高压        违反\*\*已声明\*\*的前提：注释、文档、头文件里写着的 invariant
                「文档说『名字唯一』，那给它两个同名设备」

L4  超高压      违反\*\*未声明\*\*的前提：我们不知道自己有这个假设
                「先 A 后 B 和先 B 后 A 一样」这种话，从来没写下来过
```

**四级是累积的**：要到 L3，必须先过 L1 和 L2。跳过前面直接「打」，打出来的
是噪音，不是证据。

### 什么时候必须到哪一级

```
L1  每次改动

L2  改动涉及输入域：格式、布局、数量、组合、加载顺序

L3  以下任一条成立：
    · 涉及一条已经写下过的不变式
        例：块设备身份、名字唯一、阶段边界、交接区只能放 POD
    · 要测错误路径的语义（吞掉 / 崩溃 / 报错生效）
    · 怀疑写的是占位 / 示例代码（甚至严重怀疑）

L4  以下任一条成立：
    · 涉及内存布局、磁盘布局、驱动模型、启动链，
      且怀疑在违反了某个未声明的前提下很可能演化出问题
      —— 这一类最容易演化成系统乃至数据安全问题（基本这一步极易怀疑的）
    · 说不清它依赖什么前提
```

### L4 的定义里必须包含「可解释」

```
L4 = 违反未声明的前提  \*\*且\*\*  失败仍然可解释

可解释 = 返回值、日志、屏幕，三者对得上
```

**没有这一条，L4 就退化成「随机破坏一遍，没崩就算过」。** 那不是测试。

### 用这个项目自己的历史校准

```
L1  正常开机、dir、type                          一直过
L2  两盘两卷、换加载组合、二十轮                   抓到 D1P0 报 63488（几何串盘）
L3  违反已声明前提
    · 「我就是这块盘」被破                          blk\_ctx 陈旧，读到另一块盘
    · 「名字唯一」被破                              第二个同名分区被静默拒掉
L4  违反未声明前提
    · 硬件「说成功但只搬了半个扇区」                跨页 PRP1，无报错，数据少一半
    · 「先 A 后 B」＝「先 B 后 A」                  切回 C: 时 gVols\[0] 被覆盖
```

### 为什么只对 AI 产出的代码强制

人写代码时，脑子里有过「这个前提是什么」。AI 写代码时，这份前提是**隐式的、
没人检查过的** —— 测试就是那份检查。

人工写的代码不做强制要求：作者知道自己的前提，那是评审的事。

**做不到这一步的代码，不必提交 —— 不管它是谁写的。**

\---

### English

AI may write code. Responsibility cannot be outsourced.

This rule does not ask you to understand the kernel -- why a patch corrupts the
block device queue is a question for the reviewer, not a gate you must clear
before submitting. It asks one thing: **that you prove the code ran in your hands.**

### Four levels of testing -- each level contains the ones before it

```
L1  functional   expected input is handled
                 "it does what it says"

L2  general      legal but unexpected: other formats, sizes, counts, orders,
                 other driver combinations
                 "the input was not anticipated but is legal, and it still works"

L3  high         a \*\*declared\*\* assumption is violated: an invariant written in
    pressure     comments, docs or headers
                 "the docs say names are unique; now hand it two devices with the
                  same name"

L4  extreme      an \*\*undeclared\*\* assumption is violated: a premise nobody
    pressure     wrote down, because nobody knew it was a premise
                 "A then B behaves like B then A" -- that was never written anywhere
```

**The levels are cumulative.** Reaching L3 means L1 and L2 already pass. Skipping
straight to "banging on it" produces noise, not evidence.

### Which level a change must reach

```
L1  every change

L2  changes touching the input domain: formats, layouts, counts, combinations,
    load order

L3  any one of:
    . touches an invariant that was already written down
        e.g. block device identity, unique names, the stage boundary,
        POD-only handoff data
    . you need to test error-path semantics (swallowed / crash / reported)
    . suspicion that the code is placeholder or example code (including strong
      suspicion)

L4  any one of:
    . touches memory layout, disk layout, the driver model or the boot chain,
      and is suspected of plausibly evolving into a problem once an undeclared
      premise is violated (This step is basically very prone to suspicion.)
      -- this is the kind most likely to become a system or data-safety problem
    . the person (or AI) writing the code cannot say what premises it relies on
```

### L4 must include "explainable"

```
L4 = an undeclared premise is violated  \*\*and\*\*  the failure stays explainable

explainable = the return value, the log and the screen agree with each other
```

**Without that clause, L4 collapses into "break things at random, and if nothing
crashes, call it a pass".** That is not testing.

### Calibrated against this project's own history

```
L1  normal boot, dir, type                        always passed
L2  two disks, two volumes, other driver
    combinations, twenty rounds                   caught D1P0 reporting 63488
                                                  (geometry from the wrong disk)
L3  a declared premise broken
    . "I am this particular disk" broken          stale blk\_ctx, read another disk
    . "names are unique" broken                   second same-named partition was
                                                  silently rejected
L4  an undeclared premise broken
    . hardware "succeeded" but moved half a
      sector                                      page-crossing PRP1, no error,
                                                  data silently short
    . "A then B" == "B then A"                    switching back to C: overwrote
                                                  gVols\[0]
```

### Why only AI-produced code is held to this

When a human writes code, the question "what are the premises" was in their head.
When AI writes code, those premises are **implicit and unchecked** -- testing is
that check.

Human-written code is not held to it: the author knows their premises, and that is
what review is for.

**If you cannot get that far, do not submit -- whoever wrote it.**

\---

## 1\. 提交信息：AI 产出的必须双语 / Bilingual required for AI-produced commits

**一句话**：谁写的决定要不要双语。

```
你自己写的（没有借助 AI）   中文或英文，一种就行
借助 AI 产出的             主题行必须是「中文 + English」
```

为什么这样分：强制所有人双语确实是在难为不写中文的人。但**AI 产出的东西**
是机器翻的，多给一行英文不增加任何人的负担 —— 而它能让公开仓库里看不懂
中文的人知道这次提交干了什么。

**主题行格式（需要双语时）**：

```
提交初始代码 Submit the initial code
```

正文可以只写中文。完整例子：

```
TNX 加载器 + 裸程序名执行；工具链拆到独立仓库

TNX loader + run programs by bare name; split toolchain out

- 新增 TNX 可执行格式 v1 与加载器
- 敲程序名（扩展名可选）直接执行，TNX <file> 改为查看信息

- add TNX executable format v1 and its loader
- running a program is now just typing its name; TNX <file> inspects
```

**AI 参与的提交还要带署名尾行**（和 README 里那条一致）：

```
Co-authored-by: DeepSeek <noreply@deepseek.com>
```

\---

### English

**Who wrote it decides whether it is bilingual.**

```
written by you, without AI      one language is fine
produced with AI                the subject line must be "Chinese + English"
```

Why split it this way: forcing everyone to write bilingual subjects really is
unfair to people who do not write Chinese. But when AI produced the change, the
English line costs nobody anything -- and it is what lets a public repository
tell a non-Chinese reader what happened.

**Subject format (when bilingual is required):**

```
提交初始代码 Submit the initial code
```

The body may be Chinese only. Full example:

```
TNX 加载器 + 裸程序名执行；工具链拆到独立仓库

TNX loader + run programs by bare name; split toolchain out

- 新增 TNX 可执行格式 v1 与加载器
- 敲程序名（扩展名可选）直接执行，TNX <file> 改为查看信息

- add TNX executable format v1 and its loader
- running a program is now just typing its name; TNX <file> inspects
```

**Commits with AI involvement also carry the trailer:**

```
Co-authored-by: DeepSeek <noreply@deepseek.com>
```

\---

## 2\. 失败要响，不许静默 / Fail loud, never silently

这条是两次最贵的教训换来的：

* `t\_read\_file` 缓冲区满了却不报，内核映像被截断 1.5 KB，
`LoadImage` 只回了一个没头没脑的 `Unsupported`
* `pmm\_reserve` 因为 `gReady` 还没置位而**静默地什么都没做** ——
位图上看不出来，日志里也没有任何迹象

**任何"可能悄悄没生效"的地方都要有断言或日志。**

### English

This rule comes from the two most expensive mistakes:

* `t\_read\_file` stopped silently when its buffer filled up; the kernel image was
truncated by 1.5 KB and `LoadImage` answered with a bare `Unsupported`
* `pmm\_reserve` did **nothing at all, silently**, because `gReady` was not set
yet -- nothing showed in the bitmap and nothing showed in the log

**Anywhere a change can fail to take effect silently, there must be an assertion
or a log line.**

\---

## 3\. 编译器看不见的东西必须埋运行期自检

结构体偏移、ABI、格式布局，编译器一声不吭。所以：

* `LoadedImage.SystemTable == SystemTable` —— 校验 `EFI\_LOADED\_IMAGE\_PROTOCOL` 的偏移
* `FirmwareVendor == "EDK II"` —— 校验 `EFI\_SYSTEM\_TABLE` 的偏移
* TNX 加载器的 `validate()` —— 每条规则失败都有**具体**理由，绝不部分加载

### English

Struct offsets, ABIs and format layouts are invisible to the compiler. So:

* `LoadedImage.SystemTable == SystemTable` -- validates the
`EFI\_LOADED\_IMAGE\_PROTOCOL` offset
* `FirmwareVendor == "EDK II"` -- validates the `EFI\_SYSTEM\_TABLE` offset
* the TNX loader's `validate()` -- every failed rule has a **specific** reason,
and a partial load is never allowed

\---

## 4\. 每个改动都要能真的跑一遍

不是"看起来对"，是**在 QEMU 里启动过**。
`tools/build-run.ps1` 一键完成：编译 -> 组 ESP -> 造 FAT16 映像 -> QEMU/OVMF 启动 -> 打印串口日志。

`tnxdump -Validate` 可以在不启动 QEMU 的情况下校验一个 TNX —— 构建流水线里优先用它。

### English

Not "it looks right" -- **it was booted in QEMU**.

`tools/build-run.ps1` does the whole chain in one go: compile -> assemble the ESP
-> build the FAT16 image -> boot QEMU/OVMF -> print the serial log.

`tnxdump -Validate` checks a TNX without booting QEMU; prefer it inside a build
pipeline.

\---

## 5\. 版本号跟着发布走 / Version numbers follow releases

**规则：一条 Release 交出去之后，再往主线加功能就要推进版本号。**

理由很具体：源码归档是按 tag 存的。如果 tag `v0.3.2` 指向的源码里写着
`TND\_VERSION "0.3.1-M3"`，那下载 0.3.2 源码的人编译出来会得到一个
**自称 0.3.1 的二进制** —— 二进制和源码对不上，出问题无从查起。

所以顺序是：

```
1. 改 TND\_VERSION 为目标版本，提交      <- 先改版本号
2. 打 tag 并推送
3. CI 自动建 Release（.github/workflows/release.yml）
4. 人工把构建产物传到那条 Release 上
```

**不要反过来**（先打 tag、之后再补版本号）。那样 tag 指向的源码是错的，
而且 tag 一旦推上去就不该再动 —— 动它等于悄悄换掉别人已经下载过的东西。

### English

**Rule: once a release has gone out, any further feature work on main bumps the
version number.**

The reason is concrete: source archives are stored per tag. If the source under
tag `v0.3.2` says `TND\_VERSION "0.3.1-M3"`, whoever downloads the 0.3.2 source
builds a binary that **calls itself 0.3.1** -- the binary and the source disagree,
and a problem becomes untraceable.

So the order is:

```
1. set TND\_VERSION to the target version and commit      <- version first
2. tag and push
3. CI creates the release (.github/workflows/release.yml)
4. a human uploads the build artifacts to that release
```

**Do not do it the other way round** (tag first, fix the version later). The tag
would point at the wrong source, and once a tag is pushed it should not move --
moving it silently replaces something other people have already downloaded.

\---

## 6\. 控制台层之外不许碰 `gEnv.ST->ConOut` / Never touch ConOut outside the console layer

**规矩：需要屏幕状态（尺寸、光标位置、当前属性）就问 `con\_\*`；需要清屏、定位、设置属性也走 `con\_\*`。**

这条不是洁癖，是**同一个 bug 已经犯了三次**：

|#|谁|症状|
|-|-|-|
|1|shell 的行编辑读 `ConOut->Mode->CursorColumn`|切到 fb 后光标位置是过期值，重画落错位置，屏幕上出现 `ddidir`|
|2|`api\_getattr` 读 `ConOut->Mode->Attribute`|返回过期属性|
|3|`api\_cls` / `api\_gotoxy` / `api\_cols` / `api\_rows` 直连 ConOut|**EDIT 拿到 100x31 而不是 160x50，清屏清的是 UEFI 控制台，定位移的是 UEFI 光标** —— 全屏程序整个错位|

**根因都一样**：ConOut 是**其中一个后端**，不是唯一的后端。fb 后端自己写像素，
从不通知 ConOut，所以 ConOut 里的状态**从切换那一刻起就是死的**。

**判据**：任何写成 `gEnv.ST->ConOut->...` 的地方，先问一句 ——
**"这句话在 fb 后端下还对吗？"** 答不上来就说明它该走 `con\_\*`。

后端不支持的操作用 `con\_\*` 也会得到诚实的答案（比如 UEFI 后端的缩放返回"不支持"），
而绕过服务层只会得到**一个看似合理但过期的值** —— 那比报错难查得多。

### English

**Rule: if you need screen state (size, cursor position, current attribute), ask
`con\_\*`. If you need to clear the screen, position the cursor or set an
attribute, also go through `con\_\*`.**

This is not tidiness: **the same bug has been made three times.**

|#|who|symptom|
|-|-|-|
|1|the shell's line editor read `ConOut->Mode->CursorColumn`|after switching to fb the column was stale, the redraw landed in the wrong place, `ddidir` appeared on screen|
|2|`api\_getattr` read `ConOut->Mode->Attribute`|returned a stale attribute|
|3|`api\_cls` / `api\_gotoxy` / `api\_cols` / `api\_rows` talked to ConOut directly|**EDIT got 100x31 instead of 160x50, cleared the UEFI console and moved the UEFI cursor** -- every full-screen program was misplaced|

**The root cause is always the same**: ConOut is **one backend**, not the only
backend. The fb backend writes pixels itself and never tells ConOut, so the state
inside ConOut **is dead from the moment we switch.**

**The test**: for any line written as `gEnv.ST->ConOut->...`, ask first -- **"is
this still true under the fb backend?"** If you cannot answer, it belongs behind
`con\_\*`.

An operation the backend does not support still gets an honest answer through
`con\_\*` (the UEFI backend reports "scaling not supported"), whereas bypassing the
service layer gets you **a plausible but stale value** -- which is much harder to
find than an error.

\---

## 7\. 英文不是摘要，是逐节全文直译

**发布说明、README、规范文档里的英文，必须是中文的逐节全文直译。**

不是摘要，不是「要点」，是**一节对一节、一条对一条**。

判断标准只有一条：

> \*\*把中文整段删掉，英文单独拿出来读，信息量应该一样。\*\*

以下这些都是摘要，不是翻译：

```
漏掉整节      实测 / 已知限制 / 下一版 —— 这三节最常被漏
把 N 条压成一句  六条已知限制写成一个短句
跳过表格与脚注  约定表、括号里的那句提醒
省略标题句     开头那句加粗的总结
```

**已经因为这个被纠正过两次。** 第一次是 SP1，第二次是 SP2 —— 所以它现在是规矩，
不再依赖谁记得。

理由：英文版是给不看中文的人看的。它少一节，那个人就少知道一件事 ——
**而他不会知道少了什么。**

### English

**English in release notes, READMEs and specification documents must be a
section-by-section full translation of the Chinese.**

Not a summary, not "the key points" -- **one section for one section, one bullet
for one bullet**.

There is exactly one test:

> \*\*Delete the Chinese entirely and read the English on its own; it must carry
> the same information.\*\*

These are summaries, not translations:

```
a whole section missing        measured / known limitations / next version --
                               these three are the ones most often dropped
N bullets squeezed into one    six known limitations written as one short sentence
tables and footnotes skipped   the conventions table, the remark in parentheses
the heading sentence skipped   the bold summary at the top
```

**This has already been corrected twice** -- once in SP1, once in SP2. That is why
it is a rule now, instead of depending on anyone remembering it.

The reason: the English version is for people who do not read Chinese. Lose one
section and they lose one fact -- **and they will not know what they lost.**

