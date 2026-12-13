# 维护者内部约定 / Maintainer notes

**这些不是贡献者的义务。** 它们是维护者（以及替维护者干活的 AI）在**这个仓库里**
必须遵守的做法。写在这里，是因为它们对**改这个代码库**的人有用，而不是对**用这个
系统**的人有用。

离开维护者视角，它们没有任何意义：一个只用 TNDDOS 的人不需要知道脚本必须带 BOM。

**These are not obligations for contributors.** They are the practices a maintainer
(and any AI working for a maintainer) must follow **inside this repository**. They
live here because they matter to people **changing this codebase**, not to people
**using the system**.

Outside the maintainer's point of view they mean nothing: someone who only uses
TNDDOS does not need to know that a script must carry a BOM.

---

## 0. 内部默认最低 L3 / Internal default is L3

**凡是内部改动，默认按 L3 走** —— 不需要每次论证「这次算不算高压」。

允许**脚本批量化**，但有两条要求：

```
1  脚本必须报出「哪一格失败」，不是只报「跑完了」
2  判据要落在盘上或计数器上；脚本读屏幕文字不算判据
```

内部默认 L3 的理由：这个项目的改动几乎总在动「已经写下过的不变式」
（块设备身份、名字唯一、阶段边界、交接区 POD）—— 那就正好是 L3 的入口。

**Every internal change defaults to L3** -- no need to argue each time whether
it counts as high pressure.

**Scripted batch runs are allowed**, with two requirements:

```
1  the script must report WHICH cell failed, not just "finished"
2  the criterion must live on disk or in a counter; reading text off the
   screen from a script is not a criterion
```

Why L3 as the default: nearly every change here moves an invariant that was
already written down (device identity, unique names, the stage boundary,
POD-only handoff) -- which is exactly the L3 trigger.

---

## 1. 控制台输出一律 ASCII / Console output is ASCII only

UEFI 固件的点阵字体**不保证**带 ASCII 以外的字形。OVMF 实测结果：
中文 codepoint 找不到字形，屏幕上是一片**纯空白**。读不出字的控制台比没有更糟。

所以 `con_*` / `log_*` / `dputs` 的字符串**全部英文**。

源码**注释**保持中文 —— 那是给人读源码的，不经过任何字体。
文档（README / docs/）保持中文为主，按第 1 条的要求配英文全文。

The dot-matrix font built into UEFI firmware does **not** guarantee glyphs outside
ASCII. Measured on OVMF: a Chinese codepoint has no glyph and the screen shows
**pure blank**. A console you cannot read is worse than no console.

So every string passed to `con_*` / `log_*` / `dputs` is **English only**.

Source **comments** stay Chinese -- they are for people reading the source, and
never go through any font. Documents (README / docs/) stay Chinese-first, with the
full English text required by rule 1.

---

## 2. 不写死任何机器相关的路径 / No hardcoded tool paths

所有外部工具从环境变量取，取不到就自动探测，再取不到就**报错并把 `setx` 命令打给用户**。

| 变量 | 用途 |
|---|---|
| `TNDDOS_LLVM_BIN` | 含 `clang.exe` 与 `ld.lld.exe` 的目录 |
| `TNDDOS_QEMU` | `qemu-system-x86_64.exe` 完整路径 |
| `TNDDOS_TOOLKIT` | TNDOS-ToolsKit 仓库根目录 |

Every external tool comes from an environment variable. If it is missing, probe
for it; if probing fails, **fail with the exact `setx` command the user needs**.

| Variable | Purpose |
|---|---|
| `TNDDOS_LLVM_BIN` | directory holding `clang.exe` and `ld.lld.exe` |
| `TNDDOS_QEMU` | full path to `qemu-system-x86_64.exe` |
| `TNDDOS_TOOLKIT` | root of the TNDOS-ToolsKit repository |

---

## 3. PowerShell 脚本必须有 UTF-8 BOM

Windows PowerShell 5.1 没有 BOM 就按 ANSI 读文件，
**中文注释会让整个脚本语法错误** —— 而且报的错和真正的原因毫无关系。

编辑工具会吃掉 BOM，所以每次改完 `.ps1` 都要检查一遍。

Without a BOM, Windows PowerShell 5.1 reads the file as ANSI. **A Chinese comment
then turns into a syntax error for the whole script** -- and the error it reports
has nothing to do with the real cause.

Editors eat BOMs, so check every `.ps1` after editing it.

---

## 4. 行尾统一 LF

见 `.gitattributes`。`*.ps1` / `*.bat` / `*.cmd` 例外，保持 CRLF。

See `.gitattributes`. `*.ps1` / `*.bat` / `*.cmd` are the exception and stay CRLF.

---

## 为什么单独成文 / Why this is a separate document

CONTRIBUTING 是**给贡献者看的**：怎么提交、怎么描述、什么会被拒。
而上面这几条是**仓库内部卫生**：控制台字符集、脚本编码、行尾、路径。
混在一起会让贡献者以为「不写 BOM 就不能提交」—— 那是错的。

CONTRIBUTING is **for contributors**: how to submit, how to describe it, what gets
rejected. The items above are **repository hygiene**: console character set, script
encoding, line endings, paths. Mixed together they make contributors believe
"no BOM means the patch is refused" -- which is not true.
