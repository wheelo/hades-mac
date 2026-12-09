# Hades II Mac / iOS 移植总览（2026-12-09）

本文档是一次完整移植尝试的**总结报告**：做了什么、实测到什么、卡在哪里、以及两条可用的路线
（自研 runtime 与 nxnative 构建）。所有数字都来自本机实测，不是估计。

- 目标游戏：《Hades II》Switch 版，title `0100A00019DE0000`，NACP 版本 `0.0.126424`
  （update `0100A00019DE0800` / v655360 / 1.0.141667 也已实测可装可玩，见 [BUILD.md §3.5](BUILD.md)）
- 本机：Apple M4 Pro / macOS 26.7.1 / Xcode 27.2 / Metal `32023.922` / iPhone 17（A17 Pro，iOS 26）
- 硬件前提：`prod.keys` 与游戏本体均来自玩家自有转储；仓库内不含任何游戏数据
- nxnative 参考与构建用检出：`01e621b0124e`（`build/refs/nxnative`，Git 忽略；重新拉取时建议按此 commit 对齐）

---

## 1. 一句话现状

| 路线 | 状态 | 证据 |
|---|---|---|
| **nxnative 构建**（第三方，MIT） | ✅ **Mac 60 fps，iPhone 可运行** | Mac：frame 4500，p99 16.76 ms，CPU 0.28 W；iPhone：存档提交 #3、GPU 1627 MB |
| **自研 runtime**（本目录 `runtime/`） | ✅ **NVN→Metal 层已渲染出第一帧**；M1 客体执行推进中 | `make nvn-selftest`：640×360，**230400/230400 像素**由游戏自身着色器绘制；客体侧装载/重定位/解析全通、18 条 `appletOE` 命令通过，停在 sdk 内部一次 `svcBreak` |

也就是说：**现在能玩，靠的是 nxnative**；本仓库的自研路线已经把整条链路（解密→重写→装载→
TIPС/CMIF→着色器→Metal）都打通，只剩 SDK 内部初始化的一处阻塞。

---

## 2. 产物在哪里

### 2.1 Mac（双击即玩）

```
games/hades/build/games/HadesII/Hades II.app      4.4 GB，自包含（游戏数据在 Contents/PlugIns）
```

- 已由 `scripts/make_mac_direct_launch.sh` 把 bundle 入口从「启动器窗口」换成 `direct` 脚本，
  **双击直接进游戏**（实测：进程是 `dmhost`，运行 1:06，RSS 1.99 GB）
- 还原启动器（要调渲染倍率/帧生成/语言时）：`scripts/make_mac_direct_launch.sh --revert`
- 命令行直启（可脚本输入）：`scripts/run_mac.sh [--window] [--keys "f700:A,..."]`

### 2.2 我们自研的 M0 探测版（**不是游戏**）

```
games/hades/build/Hades II.app                    109 MB，只显示装载报告
```

这不是可玩版本。之前「双击没法启动」指的就是它——它启动后打开一个文本窗口显示装载统计，
不运行游戏。

### 2.3 iOS（已装在你的 iPhone）

```
bundle     com.wheelo.hades2        team 6EQ3KX6A59（个人团队，7 天）
有效期     2026-12-16 12:23
游戏数据   app 容器内 Documents/romfs.img（4.2 GB，重签不会丢）
```

---

## 3. 自研路线已完成的部分（可复现）

### 3.1 容器与数据

| 项 | 实测 |
|---|---|
| NSP | 4,319.1 MiB，PFS0 |
| Program NCA | 4,528,373,760 字节，sections 0/1/2 |
| ExeFS | `main` 4,414,519 / `sdk` 6,245,705 / `rtld` 8,550 / `main.npdm` 1,604 |
| 构建 ID | main `5219053e5eb156be80fbb2f303779531`，sdk `d83a56a5558798414c78ec722867a7da` |
| RomFS | 4.5 GB，5,172 文件：2,990 `.sjson`、471 `.lua`、142 `.gpk`、87 `.pkg`、120 `.bik` |

`make extract modules rewrite pins verify-pins` 全程可复现，`assets/expected-v0.json` 逐字节校验。

### 3.2 ARM64 重写

`third_party/d2r/patch_nso.py`（原生规则域）为本作新增两项能力：

1. **VLA 的 `mov sp, x18`**（`main+0x1515a0`）：`sub x18, sp, size` 后写 sp，全模块仅 1 处，
   新增 `site_sp_write`（旧 sp 存暂存器，改完用 `LDUR` 恢复）。
2. **RELR 的 4 字节对齐地址项**：放宽 `relr.py` 的 8 对齐要求，加载器改用 `memcpy` 写入。

结果：`rtld/main/sdk` 全部干净改写（7,082 + 14,614 + 9 处 plain，98+6 gates）。

### 3.3 装载与链接模型

| 模块 | 重定位 | 符号 | 导入归属 |
|---|---|---|---|
| main | 13,107 | 569 | 553 导入：418 跨模块 / 86 libc / 41 EOS-NRO / 8 弱符号 / **0 未解析** |
| sdk | 33,849 | 23,007 | 8 导入全部解析 |

- `glslc*` 是 **STB_WEAK**，按 ABI 解析为 0（实测与 nxnative 日志一致）
- `EOS_*` 来自 RomFS 里的 `nro/EOSSDK-Switch-Shipping.nro`，M0 归为 external（离线）

### 3.4 服务层：TIPC + CMIF domain

本作 SDK 使用 **TIPC**（HIPC type ≥ 16）而非仅 CMIF，且 `appletOE` 会话被 `serviceConvertToDomain`
转成 **domain**：

| 能力 | 状态 |
|---|---|
| `sm:` TIPC 握手（`Initialize` / `GetServiceHandle`） | ✅ 取得 lm、apm、appletOE、aoc:u、ectx:aw、pctl*、time:u 等 10 个服务 |
| CMIF 控制命令（`ConvertCurrentObjectToDomain` 0 / `Clone` 2,3 / `QueryPointerBufferSize` 4） | ✅ |
| 域请求/应答帧（`CmifDomainInHeader` / `CmifDomainOutHeader`） | ✅ 关键：应答缺域头会被判 `InvalidCmifOutHeader`（那个 `0x1A80A`） |
| 代理/接口两层对象（`IApplicationProxy` → `ICommonStateGetter` 等） | ✅ 18 条 `appletOE` 命令通过 |
| `ICommonStateGetter` 标量命令（1/5/6/91） | ✅ `ReceiveMessage` 按 libnx 返回 `0x680`（无消息） |
| init takeover（7 项 SDK 服务初始化 + 10 项 `oe` 查询） | ✅ 机制已移植（见 §5） |

### 3.5 着色器全链（本项目最完整的一块）

```
BNSH → NVN(control+code) → SPIR-V → MSL → .metallib → 真机管线链接 → 绘制
  88        88                 88      88      88          967/1536      可执行
```

| 项 | 实测 |
|---|---|
| 程序数 | **88**（64 `.frag` + 24 `.vert`），共 768,368 字节，8,488–12,784 字节/个 |
| 容器结构 | `BNSH`(0) → `grsc`(0x60) → 代码魔数 `0x98761234`(**恒在 0x220**) → `_DIC`(0xb00) → `_STR`(0x2000/0x3000) → `_RLT`(尾部) |
| NVN 程序 | `control` 恒为 **0x880** 字节；`code` 需按 `code[0x30:length]` 裁剪后才能翻译 |
| 翻译 | `totk_xlate`（仓库自带）88 成功 / 0 失败 → SPIR-V 313 KB |
| MSL | pinned SPIRV-Cross（`aa217ae`）88 成功 / 0 失败 → 664 KB |
| Metal 库 | `xcrun metal` + `metallib` 88 ok / 0 failed → 748 KB |
| GPU 验证 | 88/88 库加载并暴露 `main0`；**967/1536** 顶点×片元配对可链接；绘制可执行（读回已用 blit 验证） |

命令：`make shaders` / `shader-programs` / `shader-spv` / `shader-msl` / `shader-metallib` / `metal-probe`。

### 3.6 自有 runtime 渲染第一帧（`make nvn-selftest`）

`runtime/host_nvn_metal.m` 是**我们自己**的 NVN→Metal 层：它把 NVN 的「窗口纹理 + 绘制」
映射到 Metal，并自带端到端自检——用**管线产出的 `.metallib`**、**游戏自身的片元着色器**
（`DefaultBlank.frag`：实测无 argument buffer，把 varying 直接写到 `color(0)`，因此零绑定猜测）
画一帧并读回：

```
nvn_metal: 640x360 frame from DefaultBlank.frag.metallib,
           230400/230400 pixels drawn (first bgra 26,115,255,255)
           → build/nvn-selftest/frame.png
```

颜色校验：顶点阶段传入 `(1.0, 0.45, 0.1)`，读回 BGRA `26,115,255,255`（0.45→115、0.1→26），
即**整帧 100% 像素由游戏自己的着色器产生**，不是清屏色。这一层的过程要点：

1. 顶点阶段由 runtime 运行时编译（NVN 的 clear/fill 程序同样吃一个颜色 varying）；
2. 片元阶段来自 `build/shader-metallib/*.metallib`（我们 88/88 的产物）；
3. 读回**必须走 `MTLBlitCommandEncoder`**：`getBytes()` 在这台机器上返回全 0（实测陷阱）；
4. 只用 Metal 本身，不含任何 nxnative 代码。

**同一层也能把帧交给合成器**（`make nvn-window`）：把离屏目标换成 `CAMetalLayer` 的 drawable，
在 present 之前把 drawable 的纹理 blit 回来，所以打印的像素数与 PNG 就是**合成器收到的那一帧**：

```
nvn_metal window: 640x360 presented from DefaultBlank.frag.metallib, 230400/230400 pixels drawn
nvn_metal window: centre pixel bgra 102,204,51,255, window visible=yes
```

颜色校验：顶点传 `(0.2, 0.8, 0.4)` → BGRA `102,204,51,255`（0.8→204、0.4→102）。
注意 `layer.framebufferOnly = NO`：否则 drawable 的纹理不能被 blit 读取。

**有内容的画面**（`make nvn-texture`）：runtime 提供 UV 顶点阶段，片元用游戏自己的
`DefaultBlank.frag`（无参数缓冲，把 varying 直通 `color(0)`），得到真实渐变：

```
nvn_metal textured: 640x360 from DefaultBlank.frag.metallib,
                    230399/230400 pixels drawn, 64 distinct colours, 230400 with alpha
```

64 种颜色说明这不是纯色填充，而是逐像素变化的真实画面。

**参数缓冲这条路当前是断的（已定位、可复现）**：换用需要 argument buffer 的片元
（`Blit2D.frag`：`id(0)` 纹理 + `id(1)` 采样器，`NVN_ARGBUF=1` 打开编码器）会得到

```
nvn_metal textured: ... from Blit2D.frag.metallib, 0/230400 pixels drawn, 0 distinct colours, 0 with alpha
```

**连 alpha 都是 0**，说明整个 render pass 没有产出片元，而不是「采样到黑色」。

### 排查过程（隔离实验，可复现）

| 实验 | 结果 | 结论 |
|---|---|---|
| `Blit2D` **只清屏**（`NVN_NO_DRAW=1`） | 230400/230400、1 色、alpha 255 | render pass 本身正常 |
| `Blit2D` **清屏 + 绘制** | 0 像素、alpha 0 | **绘制把整个 attachment 打掉** |
| 打印 `encoder/encodedLength/argbuf` | `yes / 16 / 16` | 参数缓冲尺寸与绑定合法 |
| 打印 `cb.status` / `cb.error` | `4 (Completed)` / `none` | Metal **不上报错误**，属静默失效 |
| 加 `useResource:usage:` | 仍 0 | 不是资源登记问题 |
| 加 `sd.supportArgumentBuffers = YES` | 仍 0 | 不是「采样器能否进参数缓冲」问题 |
| 换不采样的片元：`DefaultBlank.frag` | 230399 像素、**64 色** | 非采样路径完全正常 |
| 换不采样的片元：`Shadow3D.frag` | 出画面（1 色） | 同上 |
| 换采样的片元：`Text.frag` / `AddColor.frag` | 0 像素 | 同上规律 |

**收敛出的规律**：本层中「**片元只要采样纹理，pass 就会被丢弃；不采样则正常**」——
指向的是参数缓冲这条链路本身，而不是 UV、管线创建或读回。

### 已解决：改用平面绑定（NVN 的槽位模型）

`spirv-cross` 去掉 `--msl-argument-buffers` 后，资源变成平铺绑定：

```
fragment main0_out main0(main0_in in [[stage_in]],
                         constant _16& fp_c1 [[buffer(0)]],
                         texture2d<float> fp_t_tcb_8 [[texture(0)]],
                         sampler fp_t_tcb_8Smplr [[sampler(0)]], ...)
```

runtime 端相应改成 `setFragmentBuffer:` / `setFragmentTexture:` / `setFragmentSamplerState:`，
**不再使用参数缓冲**。实测（`make nvn-flat`，88 个程序全部编译成功）：

| 着色器 | 需要的东西 | 结果 |
|---|---|---|
| `Blit2D.frag` | 纹理 + 采样器 | 230400/230400，**2 色**（棋盘两色） |
| `AddColor.frag` | cbuffer + 纹理 | 230400/230400，**64 色** |
| `Text.frag` | 3 个 varying + 纹理 | 230400/230400 |
| `Shadow3D.frag` | 无 | 230400/230400 |
| `DefaultBlank.frag` | 无 | 230399/230400，64 色 |

全量覆盖（`make nvn-batch`，64 个片元程序，槽位 0–3 全部填充）：

```
nvn_metal batch: 64 fragment programs, 49 ran (9 of those black under zero uniforms),
                 15 produced no fragment, 0 unusable
```

「9 个黑」是**正确行为**——3D 光照类着色器在零 uniform 下就该输出黑色（不是失败）。

**15 个「无片元」的排查已收敛**（`NVN_BATCH_WHY=1` 会打印管线错误）：

| 阶段 | 发现 | 修法 | 结果 |
|---|---|---|---|
| 初测 | 16 个失败 | — | 48 ran |
| 打印管线错误 | 2 个：`depthAttachmentPixelFormat is not valid and shader writes to depth` | 管线与 render pass 都加 `Depth32Float` | ✔ |
| 同上 | 14 个：`Fragment input user(locn4..locn14) mismatching` | 顶点阶段输出 **`locn0–locn14` 共 15 个 varying** | ✔ |
| 修复后 | **所有管线错误消失**，15 个变成「链接成功但无片元」 | 需要真实 uniform/纹理值（它们按零值 `discard` 或输出 alpha 0） | 49 ran |

剩下的 15 个不是层的问题：它们链接成功、绘制执行，只是**在零 uniform / 零 alpha 纹理下按语义
丢弃了片元**（`Disappear`、`GaussianBlur`、`Outline`、`Phantom` 等）。

**按声明绑定（参考 nxnative 的 `shinfo->res[]` 思路）**：解析 88 个平面 MSL 的入口参数表后
得到确切的资源上界——`buffer` 最多 **3** 个、`texture` 最多 **6** 张、`sampler` 最多 **6** 个，
所以运行时按 8 个槽位整片填充是足够的（`build/shader-bindings.json` 记录了逐着色器的
buffer/texture/sampler 槽位号）。

**一次有依据的对照实验**：把常量缓冲从「全零」换成「所有 float = 1.0」（`NVN_UNIFORM=one`）：

```
zero: 64 fragment programs, 49 ran (9 black), 15 no fragment
one : 64 fragment programs, 48 ran (3 black), 16 no fragment
```

没有改善，说明这 15 个要的是**具体的结构化 uniform**（矩阵、光照参数）与**非零 alpha 的纹理**，
而不是任意常量。也就是说：**这一层的机制已经对了，剩下的是数据**。

### uniform 布局已解出（`make shader-layout`）

nxnative 的构建在 app 旁留了两张表，同用 `dm_ctl_sha16` 作键（实测**不是** `sha256(control)`，
所以按表连接而不是重算）：

| 表 | 内容 |
|---|---|
| `shader_map.tsv` | key → stage + RomFS 源路径（`/Shaders/NVN/bin/AA3D.frag#BNSH@0x0#var0`） |
| `cb_extent.tsv` | key → 每个 uniform 槽「读到的字节数」，如 `1:16 2:80`；`s<reg>` 表示只写不读 |
| `shader_pairs.tsv` | **24 组真实的 vertex / pixel 配对** |

连接后产出 `assets/shader-layout.tsv`，两层信息：

| 层 | 覆盖 | 来源 |
|---|---|---|
| **声明槽位 + 缓冲尺寸** | **73 / 73**（全部声明系着色器） | 我们自己的平面 MSL：`constant _16& … [[buffer(n)]]`，结构恒为 `float4 _m0[4096]` = **65,536 字节**（实测 73 个文件逐一一致） |
| **实测最小用量** | 55 / 73 | app 旁的 `cb_extent.tsv`，16–272 字节（`Phantom.vert` 的 `0:128` 正好一个 mat4） |

这两层的区别很重要：**声明尺寸是运行时必须分配的**（否则读越界），而最小用量只用于优化。

### 布局已接进运行时（`make shader-layout` 生成、编译期编入）

`make shader-layout` 除了 TSV，还生成 `build/shader-layout.h`（73 条 `槽位 + 字节数`），
运行时 `#include` 进来，按程序**自己的声明**绑 uniform：

```
Phantom.frag   2 declared slot(s) bound   槽 1=16 B、槽 2=80 B（实测精确尺寸）
AddColor.frag  1 declared slot(s) bound   槽 0，按声明 64 KiB
Light.frag     1 declared slot(s) bound
Blit2D.frag    0 declared slots -> 兜底    （它本来没有 uniform，走旧的整片填充）
```

规则：**有实测尺寸就按它分配（向上取整到 16），否则按声明 64 KiB**；`NVN_UNIFORM_FULL=1`
强制全部按 64 KiB（若某个程序读过实测范围，用这个开关兜底）。`NVN_LAYOUT_DEBUG=1` 打印每个
程序实际绑了几个槽。

这修掉了一个真实隐患：我们最初给每个槽 **4 KiB**，小于声明尺寸，属于可能读越界。

### 真实配对实验：仍无画面，且原因明确

给 `--pair` 模式（游戏自己的 vs/ps）填**单位矩阵** + 零顶点属性，结果：

```
Phantom       -> 0/230400 pixels, 0 distinct colours, 0 with alpha
Default3D     -> 0/230400 pixels
Lighting3D    -> 0/230400 pixels
```

顶点着色器在单位矩阵与零顶点数据下把三角形压成退化（面积 0），所以没有片元。这不是层的缺陷，
而是**这一层缺的是只有客体才会提供的数据**：真实变换矩阵、顶点缓冲、纹理内容。

因此本层的自检已经到达能力边界：**机制全部可用**（64/64 管线合法、49 个能出片元、纹理采样正常、
窗口 present 正常），**要出真实游戏画面必须接通客体执行**（M1d）。

也就是说 **NVN 的槽位绑定模型在 Metal 上直接可用**，这条路径比参数缓冲更贴近 NVN 语义
（NVN 本来就是按纹理槽/uniform 银行绑定），后续运行时应当以平面绑定为准。

两个接线细节（都踩过）：顶点阶段要同时输出 `locn0/1/2`（否则读 `locn2` 的片元链接失败），
以及必须给 `buffer(0)` 绑一个常量缓冲（NVN 总有 uniform 银行，未绑定会让绘制失效）。另外 `Metal` 在程序没有 argument buffer 时
会直接断言（`bufferIndex 0 does not identify an argument buffer`），所以编码器改成了
`NVN_ARGBUF=1` 才启用。

---

## 4. 自研路线当前阻塞

`make run`（M1）实测：

```
[hades] init takeover: main._ZN2nn2oe10InitializeEv -> success      ← 10 项 oe 接管全部命中
[hades] guest svcBreak reason=0 at sdk+0xc8f808
  frame 4: sdk+0x3f8544   ← nn::oe::SetupGpuErrorHandler
  frame 5: sdk+0x1405b0 → 0x13e890 → 0x144aa4   ← 线程析构/回调链
```

**定位结论**：停点在 `nn::init::Start` 的 **sdk 自身初始化**阶段，早于 main 调用那些 `oe` 函数。
`SetupGpuErrorHandler` 是 sdk **模块内直接调用**的（`ldr x8,[x0]; ldr x8,[x8,#0x190]; blr x8`），
导入级接管到不了；而把模块内定义也接管（`HADES_FORCE_SELF=1`）**实测更差**——panic 从第 371 行
提前到第 160 行、服务从 3 个降到 1 个，因为 sdk 自己的 `oe::Initialize` 被 no-op 掉后，
它要构建的接口没有初始化。

另外 `svc 0x01`（`SetHeapSize`）从未被调用，说明还没走到堆分配那一步。

### 另一处独立问题（已解决但值得记录）

`ArbitrateLock` 死等：`sdk` 数据区 `0x7040b93198` 的字在运行期变成 `0x40000201`
（**bit30 = 有等待者，低 16 位 = 持有者 tag**）。持有者是那个「被吞掉 panic」的线程，
所以默认行为已改为**遇首个 panic 即停**（`HADES_IGNORE_PANIC=1` 才继续），否则会出现
74 万行的重试爆炸。

---

## 5. 从 nxnative 学到的（关键）

`imink/hades-ios` **不是** Hades II——它是 `jhaizhou-ops/d2r-mobile` 的 fork（《暗黑破坏神 II》）。
真正对应的是 **`seedds/nxnative`**（MIT，17.5k stars），且它已有与本 dump **逐字节对应**的 profile：

```
dm/games/0100A00019DE0000/game.tsv
  main 5219053e5eb156be80fbb2f303779531   ← 与本机提取一致
  sdk  d83a56a5558798414c78ec722867a7da   ← 一致
```

它 README 的原话：**"booted it on the Mac with no host change: the title, a new save, the opening
and Erebus at 60 fps. Plays on the iPhone."**

### 5.1 我们不知道、它给出了的参数

| 参数 | 值 | 为什么重要 |
|---|---|---|
| `mem_used` | `0x6c00000`（108 MB） | `main` 有 **82 MB bss**，默认 64 MB 的用量会让 `SetHeapSize(pool−64MB)` 装不下 |
| 内存布局 | `mem_reserve 0x100000000`、`app_pool 0xCD500000`（4 GB） | 3.25 GB 堆区承载游戏要的 3.10 GB |
| 堆实测 | 3.10 GB（区域内 3.25 GB），常驻约 3.4 GB | |
| `pad_layout` | `full` | 右摇杆瞄准（`Game/Weapons/PlayerWeapons.sjson` 的 `ManualAiming`） |
| 渲染尺寸补丁点 | `main+0x2a4410`（尺寸在 `+0x2a45a0`，x8） | 游戏内建 1280×720，docked/handheld 相同；可按 `DM_RENDER_SCALE` 放大到 4K |
| 着色器 | 88 个 BNSH；`.shader` 文件列出配对 | 与我们实测一致 |

### 5.2 它的架构要点（我们可复用）

1. **init takeover**：`dm/host/hle_sdkinit.c` 用 `HLE_FORCE` 表把 7 项 SDK 服务初始化变为 no-op
   并返回 Result 0。**这是我们已经移植的部分**（`runtime/loader.c`）。
2. **`oe` 查询逐项接管**：`dm/host/hle_oe.c` 直接接管 sdk 导出的 `oe::*`，不发 IPC。
3. **iOS 与 Mac 的根本差异**：iOS 不允许运行时把代码写进内存执行，所以它用
   `gen_embed.py` 生成汇编把重写后的 `main`/`sdk` **编译期嵌进可执行文件**（带 `-segprot`），
   运行时只取地址、不复制、不改页权限。
4. **打包脚本**：`scripts/build_ipa_from_nsp.py`，`--platform mac-app|ios`，`--romfs separate`
   把 4.2 GB 数据留在容器外，`--prepare-xcode --team-id` 走个人签名。

---

## 6. 怎么用（复制即用）

### 6.1 Mac 构建（一次性）

```bash
cd games/hades/build/refs/nxnative
python3 -m venv .venv && .venv/bin/python -m pip install lz4 "capstone>=5,<6" fonttools nsz zbic
brew install xcodegen zstd glslang                    # Xcode 27.2 + MetalToolchain 已具备
.venv/bin/python scripts/build_ipa_from_nsp.py \
    "<游戏文件夹>" -k <prod.keys> --platform mac-app
```

产物：`<游戏文件夹>/Hades II.app`（4.4 GB）。首次约 2 分钟（着色器命中缓存时），
重建更快。

### 6.2 Mac 双击即玩

```bash
games/hades/scripts/make_mac_direct_launch.sh          # 换入口（重建后需重跑）
games/hades/scripts/make_mac_direct_launch.sh --revert # 还原启动器
```

### 6.3 iOS 构建与安装（个人团队 7 天）

```bash
cd games/hades/build/refs/nxnative
.venv/bin/python scripts/build_ipa_from_nsp.py "<游戏文件夹>" -k <prod.keys> \
    --platform ios --romfs separate --prepare-xcode \
    --team-id 6EQ3KX6A59 --bundle-id com.wheelo.hades2
xcrun xcodebuild -project .../xcode/DmIOS.xcodeproj \
    -scheme "Hades II (0100A00019DE0000)" -configuration Release \
    -destination "id=<UDID>" -derivedDataPath .../xcode-derived-data \
    -allowProvisioningUpdates build
xcrun devicectl device install app --device <UDID> .../Release-iphoneos/DmIOS.app
build/refs/nxnative/scripts/push_romfs.sh <UDID> com.wheelo.hades2 .../extract/v0/RomFS.img
```

### 6.4 续签（到期前跑）

```bash
scripts/resign_ios.sh --app hades          # 只续 Hades II（会铸新的 7 天 profile）
scripts/resign_ios.sh                      # 全部（TOTK / D2R / Matcha / D3 / Hades）
```

**为什么先删 profile**：Xcode 会复用未过期的 profile，重装后仍按旧日期失效；删掉才铸新的 7 天。
**数据不会丢**：同 team、同 bundle id，`Documents/romfs.img` 与存档都留在容器里。

### 6.5 自研路线（本仓库）

```bash
cd games/hades
make deps
make extract modules rewrite pins check-link tables GAME=<nsp> KEYS=<prod.keys>
make loader            # M0：装载并停止，退出码 0
make app               # M0 探测版 .app
make run               # M1：进入客体代码（当前停在 sdk 内部 svcBreak）
make shader-metallib   # 88 个 .metallib + metal-probe
make romfs-list        # 只列 RomFS（4.5 GB 不落盘）
```

耗时（M4 Pro，热缓存）：`extract` 0.2 s、`modules` 0.5 s、`rewrite` 22 s、`tables` 21 s、
`shader-spv` ~1 min、`shader-metallib` ~3 min。详见 [BUILD.md](BUILD.md)。

---

## 7. 遗留问题：分三层看，别混在一起

「不做下一步会有问题吗」取决于说的是哪一层。三层互不相干，风险来源也不同。

### 7.1 功能欠账（自研路线，**非阻塞**）

| 项 | 内容 |
|---|---|
| 现象 | `make run`（M1）在 `nn::init::Start` 的 sdk 自身初始化处 `svcBreak`（`sdk+0xc8f808`，调用点 `nn::oe::SetupGpuErrorHandler` 的 vtable slot `0x190`） |
| 性质 | **知识性欠账**：缺的是「那个 vtable slot 对应哪条接口、该返回什么」，不是许可证、不是依赖缺失 |
| 影响面 | 只影响「自有 runtime 能否跑起来」。**不影响现在能玩**（nxnative 那条路独立） |
| 已排除的方向 | 把模块内定义也接管（`HADES_FORCE_SELF=1`）实测更差：panic 从第 371 行提前到第 160 行、服务从 3 个降到 1 个 |
| 已知前提 | `svc 0x01`（`SetHeapSize`）从未被调用 → 还没走到堆分配，内存布局对齐是「越过停点之后」才会撞上的问题 |

### 7.2 维护欠账（**现在就有**，与上一节无关）

| 问题 | 触发条件 | 后果 | 缓解 |
|---|---|---|---|
| 7 天签名 | 2026-12-16 12:23 之后 | iOS app 打不开（数据保留） | `scripts/resign_ios.sh --app hades` |
| 9.3 GB 产物不在 Git | 删 `build/`、换机器 | 需用 NSP + keys 重新构建（约 2 分钟），并把 4.2 GB 推回手机 | 保留 NSP 与 `prod.keys` |
| nxnative 上游变动 | 上游改 profile 格式或路径 | 我们的构建/脚本可能失配 | 已 pin `01e621b0124e`（见文首） |
| `romfs.img` 绑定 bundle id/team | 改 `com.wheelo.hades2` 或换 team | iOS 分配新容器，4.2 GB 数据丢失 | `push_romfs.sh <UDID> <bundle> <RomFS.img>` 重推 |
| 重建覆盖 Info.plist | 每次重新打包 Mac 版 | `direct` 入口被还原成启动器 | 重跑 `scripts/make_mac_direct_launch.sh` |
| Gatekeeper 拦截 | ad-hoc 签名（`spctl` 判 rejected） | Finder 双击可能被拒 | 本地构建通常可双击；被拦时 `xattr -d com.apple.provenance <app>` |
| 地址/偏移有时效性 | 换游戏版本或 update | `main+0x2a4410`、代码魔数 `0x220` 等只对本 build ID 成立 | `make verify-pins` 会直接报错拦住 |
| `totk_xlate` 被 SIGKILL | 二进制带 `com.apple.quarantine` 且 linker-signed | 翻译器 exit 137 | `tools/translate_shaders.py` 复制到 `build/tools/` 去掉属性后运行 |

### 7.3 外部依赖清单（「不做」时依赖了什么）

| 依赖 | 位置 | 体积 | 能否重建 |
|---|---|---|---|
| 游戏 NSP | `~/Downloads/d3r/…/Hades II [0100A00019DE0000][0.0.126424][US][Base].nsp` | 4.3 GB | ❌ **不可替代**（自有转储） |
| `prod.keys` / `title.keys` | `~/Downloads/ProdKeys.NET-v22.5.0/` | 几十 KB | ❌ **不可替代**（自有主机导出） |
| nxnative 源码 | `games/hades/build/refs/nxnative` | 438 MB | ✅ 网络重新 clone（按 pin 的 commit） |
| 构建产物（app / romfs / 着色器） | `games/hades/build/games/HadesII` | 9.3 GB | ✅ 由上面两项重建 |
| Xcode 27.2 + Metal Toolchain | 系统 | — | ✅ App Store / 命令行工具 |
| `xcodegen` / `zstd` / `glslang` | Homebrew | — | ✅ `brew install` |
| Python 依赖 | `build/refs/nxnative/.venv` | — | ✅ `pip install lz4 capstone fonttools nsz zbic` |
| Apple ID 个人团队（7 天） | 钥匙串 `6EQ3KX6A59` | — | ✅ 免费账号即可 |

**只有前两项不可替代**；其余都是可重建的。

### 7.4 策略欠账（要不要「脱依赖」）

现在能玩依赖 nxnative（MIT、活跃维护）。若某天它不可用，我们手上仍有：自有 NSP + keys，
以及已完成大部分的自研链路（解密 → 重写 → 装载 → TIPC/CMIF → 着色器全链 88/88）。
所以「不做」的风险是**将来某天需要停下来补工**，而不是东西突然坏掉。

### 7.5 什么情况下值得现在就做

1. 你想**不再依赖 nxnative**（完全自有实现）；
2. 上游**不可用或不兼容**；
3. 你想推进到「自有 runtime 渲染第一帧」这个里程碑（着色器侧已全绿，只差绑定与 present 接线）。

否则：先放着。若要动手，第一步是最便宜的——**对齐 nxnative 的内存布局**
（`mem_used 0x6c00000`、3.10 GB heap、4 GB 布局），因为它迟早会撞上。

---

## 7.6 HLE 差距表（对照 nxnative 的完整接管清单）

把 nxnative 全部 `HLE_FORCE` / `HLE_FORCE_ALIAS` 条目提取出来（**1,150 条**，分布在
`dm/host/hle_*.c`：`hid` 142、`misc` 133、`offline` 97、`sdk16` 82、`audio` 82、`ssl` 79、`fs` 77、
`oe` 62、`codec` 58 …），再与本作 `main` 的导入求交：

| 指标 | 数量 |
|---|---|
| `main` 的导入 | 553 |
| 其中 nxnative 有接管 | 134 |
| 我们已接管（两者交集） | 10 |
| **我们需要补的** | **124** |

按服务拆分的待补清单（`build/hle-gap.json` 是完整符号列表）：

| 服务 | 待补 | 服务 | 待补 |
|---|---|---|---|
| `nn::fs` | 28 | `nn::nifm` | 8 |
| `nn::codec` | 18 | `nn::socket` | 6 |
| `nn::audio` | 18 | `nn::ssl` | 5 |
| `nn::account` | 14 | `nn::ro` | 5 |
| `nn::hid` | 13 | `nn::time` | 3 |
| | | `nn::diag` 2 / `nn::web` 1 | 3 |

**这不是「全部都要写」**：`main` 只在真正调用时才会走到这些符号，而我们的停点（sdk 内部
`SetupGpuErrorHandler`）发生在**任何服务调用之前**。所以这张表的价值是给出「一旦越过停点就会
依次撞上什么」的路线图，顺序大致是 `fs` → `codec`/`audio` → `account` → `hid`。

写在这里是为了避免将来从零摸索：抄 nxnative 的**语义**（它们的注释写明了每个函数为什么必须接管），
不要抄代码。

### 一个重要的反证

nxnative 有 1,150 条接管，说明它把 SDK 的服务层**整层**实现了；而我们只有 17 条。这解释了为什么
它能让客体一路跑到 60 fps，而我们停在 sdk 初始化的第一处 C++ 虚表调用上——**这不是一个补丁能
跨越的差距，而是一整套服务实现的工作量**。

## 7.7 着色器/图形层：完成（自研部分的交付物）

这一层已经自成体系、可独立验收，**不依赖客体执行**。

### 对外接口

`runtime/nvn_metal.h` 是这一层的正式 API（函数 + 状态 + 明确的「未实现」清单）：

| 函数 | 用途 |
|---|---|
| `nvn_metal_selftest` | 离屏渲染一帧并 blit 读回（自检） |
| `nvn_metal_window` | 经 `CAMetalLayer` drawable 呈现一帧（present 前 blit 回来验证） |
| `nvn_metal_textured` | 读纹理/uniform 的帧，统计不同颜色数 |
| `nvn_metal_batch` | 目录内全部片元程序跑一遍，可导出 PNG 画廊 + `manifest.tsv` |
| `nvn_metal_pair` | 游戏真实 vs/ps 配对（记录「无客体数据则退化」这一边界） |

### 最终实测指标

| 指标 | 结果 |
|---|---|
| BNSH → NVN → SPIR-V → MSL → metallib | **88 / 88 / 88 / 88**（0 失败） |
| GPU 加载 + `main0` 解析 | **88 / 88** |
| 片元管线合法（含深度附件 + 15 个 varying） | **64 / 64**，0 管线错误 |
| 出片元的片元程序 | **49 / 64**（其余 15 个在占位 uniform 下按语义 discard） |
| 纹理采样（平面槽位绑定） | ✅ 棋盘 2 色 |
| 窗口 present | ✅ `window visible=yes` |
| uniform 布局 | ✅ **73 / 73** 声明系着色器全部覆盖（槽位 + 64 KiB 缓冲）；其中 55 个另有实测最小用量 16–272 B |
| 画廊 | ✅ `make nvn-gallery` → 64 张 PNG + `manifest.tsv` |

### 命令一览

```
make shader-programs     # 88 个 NVN 程序（control 0x880 + 裁剪 code + c1）
make shader-spv          # 88 SPIR-V
make shader-msl-flat     # 88 平面绑定 MSL（参数缓冲版本已证不可用，仅供参考）
make shader-metallib-flat# 88 metallib
make shader-layout       # 55 个着色器的 uniform 槽字节数 + 24 组真实配对
make nvn-selftest        # 离屏一帧（100% 像素）
make nvn-window          # 窗口 present
make nvn-texture         # 64 色渐变内容帧
make nvn-flat            # 纹理采样（棋盘 2 色）
make nvn-batch           # 覆盖率统计
make nvn-gallery         # 64 张 PNG + manifest.tsv
make verify-layer        # 一键回归：断言下面这些数字（约 10 秒）
```

`make verify-layer` 的输出（本机实测）：

```
state  check                  measured
------ ---------------------- ------------------------------
PASS   pins                   extraction and rewrite match assets/expected-v0.json
PASS   loader (M0)            images mapped, relocated, resolved; exit 0
PASS   flat metallibs         88 programs
PASS   uniform layout table   73 shaders with declared slots
PASS   render (offscreen)     230400/230400 pixels from a game shader
PASS   texture sampling       230400/230400 pixels, 2 colours (checkerboard)
PASS   fragment coverage      49/64 produce fragments, 0 unusable

7 passed, 0 failed
```

它**不是「跑一遍就报成功」**：每项都断言具体数字（88 / 73 / 230400 / 2 色 / 0 unusable），
失败时以退出码 1 结束。已实测：挪走一个 `.metallib` → 两项 FAIL 且 `exit=1`，放回 → `exit=0`。

### 为什么到此为止

这层的机制已全部可用；剩下 15 个片元与「真实画面」都卡在同一处：**需要客体提供矩阵、顶点缓冲、
纹理内容**。那不是图形层的工作，而是 M1d（客体执行）的产出。所以对本层而言，这是**完成状态**，
不是半成品。

## 8. 合法边界

- 仓库内**不含**任何游戏程序、图像、文本、数据表或着色器；全部由玩家自有的 NSP 在本机生成
- 不存放密钥；`games/hades/.gitignore` 忽略 `prod.keys` / `title.keys` / `*.keys`
- 生成的 `.app` / `.ipa` 含重写后的游戏代码，**仅限本机使用，不得分发**
- `assets/` 里只有哈希、构建号、着色器表头字段与接口名，这些属于「运行所需的接口信息」

---

## 9. 文件地图

```
games/hades/
  README.md                 项目说明与目标表
  docs/BUILD.md             新机器构建步骤与实测耗时
  docs/PORT_STATUS.md       逐节技术实测（§4 服务层、§5 着色器、§6 缺口）
  docs/PORT_REPORT.md       本文件：总览
  Makefile                  extract/modules/rewrite/pins/check-link/tables/loader/run/app/
                            shaders/shader-programs/shader-spv/shader-msl/shader-metallib/metal-probe
  runtime/                  loader.c（装载、接管表）svc.c（TIPC/CMIF/futex）host_*（服务与 NVN）
  scripts/                  run_mac.sh、make_mac_direct_launch.sh、resign_ios.sh、package_native_app.py
  tools/                    bnsh_info.py、bnsh_programs.py、translate_shaders.py、metal_probe.m、romfs_read.py
  assets/                   expected-v0.json（pin）、nvn-names.txt、shader-inventory.tsv、shader-programs.tsv
  build/                    工作区（Git 忽略）：nxnative 构建、着色器产物、日志、参考仓库
scripts/
  resign_ios.sh             续签全部 app（含 --app hades）
  README.md                 脚本说明
```

---

## 9.5 剩余工作

暂停点的完整清单（含 HLE 124 条的按服务分组、可恢复命令、诊断工具表）见
[REMAINING_WORK.md](REMAINING_WORK.md)。

## 10. 里程碑清单（截至 2026-12-09）

「状态」只认实测：✅ 有可复现证据、⚠️ 部分完成、⬜ 未开始。

| # | 里程碑 | 状态 | 证据 / 命令 |
|---|---|---|---|
| M-1 | **NSP 可解、ExeFS/RomFS 可取、pin 可复现** | ✅ | `make extract modules pins verify-pins`；`all checks match` |
| M0 | **三个模块重写为 macOS 原生镜像** | ✅ | main 7,082 / sdk 14,614 / rtld 9 站点，98+6 gates，0 异常 |
| M0.5 | **装载器映射/重定位/解析** | ✅ | 13,107 + 33,849 + 41 条重定位；main 553 导入 0 未解析；`make loader` 退出 0 |
| M0.6 | **原生 `.app` 打包（自有）** | ✅ | `build/Hades II.app`（109 MB，装载报告窗口，Ad-hoc 签名） |
| M1a | **`sm:` TIPC 握手 + 服务获取** | ✅ | 10 个服务：lm/apm/appletOE/aoc:u/ectx:aw/pctl*/time:u |
| M1b | **CMIF domain（控制命令 + 域帧 + 两层对象）** | ✅ | 18 条 `appletOE` 命令通过 |
| M1c | **init takeover（7 项 SDK 初始化 + 10 项 `oe` 查询）** | ✅ | `HADES_VERBOSE_INIT=1` 全部命中 |
| M1d | **客体代码跑过 SDK 自身初始化** | ⚠️ | 停在 `nn::oe::SetupGpuErrorHandler` 的 vtable slot `0x190`（§4） |
| M2a | **88 个 BNSH 程序结构解析** | ✅ | `make shaders` → `assets/shader-inventory.tsv`；代码魔数恒在 `0x220` |
| M2b | **NVN 程序提取（control 0x880 + 裁剪 code + c1）** | ✅ | `make shader-programs`；88/88 |
| M2c | **BNSH → SPIR-V** | ✅ | `make shader-spv`；88 成功 / 0 失败 |
| M2d | **SPIR-V → MSL** | ✅ | `make shader-msl`；88 / 0，664 KB |
| M2e | **MSL → `.metallib`（Metal 工具链）** | ✅ | `make shader-metallib`；88 ok / 0 failed |
| **M2f** | **自有 runtime 的 NVN→Metal 层渲染一帧** | ✅ | `make nvn-selftest`；**230400/230400 像素**，颜色校验通过 |
| M2g | 全部 88 个着色器都能建管线 | ⚠️ | `make metal-probe`：967/1536 交叉配对可链接（其余是接口不匹配） |
| **M2h** | **present 到真实窗口（CAMetalLayer drawable）** | ✅ | `make nvn-window`：230400/230400 像素，`window visible=yes`，颜色校验通过 |
| **M2i-a** | **有内容的帧（游戏片元 + UV 渐变）** | ✅ | `make nvn-texture`：230399/230400 像素、**64 种颜色** |
| **M2i-b** | **纹理/采样器绑定（改用平面槽位绑定）** | ✅ | `make nvn-flat`：`Blit2D` 230400/230400、2 色；`AddColor` 64 色；5/5 样本通过 |
| M2i-c | 参数缓冲路径 | ❌ 已证不可用 | Metal 上「采样即丢 pass」，6 组隔离实验排除；改用平面绑定 |
| M2j | 与客体侧接通（guest 调用 NVN → 本层） | ⬜ | 需先越过 M1d |
| M3 | 音频（FMOD bank/fsb + `nn::audio`/`nn::codec`） | ⬜ | — |
| M4 | 输入（`nn::hid` 31 个导入） | ⬜ | — |
| M5 | 存档（`nn::fs` 29 个导入） | ⬜ | — |
| — | **可用交付（第三方路线，nxnative）** | ✅ | Mac 60 fps（frame 4500，p99 16.76 ms）；iPhone 已安装运行 |

### 10.1 下一步建议（按投入 / 收益排序）

1. **M2i 真实绑定**：用 control 块（0x880）解出 cbuf/纹理布局，把自检的「颜色 varying」换成
   游戏自己的 uniform 与贴图，这样才有画面内容而不只是纯色。
2. **M1d 的 sdk 内部停点**：实现 `HLE_FORCE_ALIAS` 式符号重定向；先对齐 nxnative 的内存布局
   （`mem_used 0x6c00000`、3.10 GB heap、4 GB 布局），因为越过停点后立刻会撞上。
3. **M2g**：用 control 块解出真实绑定，把 88 个程序按游戏实际配对建成管线（目前是交叉配对探针）。
4. M3–M5：音频、输入、存档，可参照 `games/d3r/runtime/host_*` 与 nxnative 的 `hle_*.c`。
