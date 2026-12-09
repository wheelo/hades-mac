# 本项目的来源与致谢

这个工作区的思路来自 **[nxnative](https://github.com/seedds/nxnative)**（MIT）。它先证明了「自己的
Switch 游戏在 Apple 芯片上原生跑起来」这条路可行，本项目的价值在于**把它的做法逐条验证、写下来，
并在能独立复现的部分自己重做**。

下面如实区分三种关系：**参考了它的做法**、**只读它的产物/元数据**、**直接用它打包**。
本仓库**没有复制 nxnative 的任何代码**。

参考用的检出：`build/refs/nxnative`（Git 忽略），commit **`01e621b0124e`**（2026-12-09）。
重新拉取时按此对齐，否则 profile 路径/格式可能已经变化。

---

## 1. 参考它做法的部分（我们自己的实现）

| nxnative 的做法 | 位置 | 我们的实现 |
|---|---|---|
| **按 title 组织游戏 profile**：一个目录里放 `game.tsv`（内存布局、pad 布局、着色器分组）、`patches.py`（重写补丁）、`README.md`（验证到哪一步） | `dm/games/0100A00019DE0000/` | 采用同样「先认 title、再谈支持」的组织方式；我们的 `assets/expected-v0.json`（pin：哈希/构建号/计数）+ `docs/PORT_STATUS.md`（逐节实测）承担了对应角色 |
| **init takeover**：`nn::init` 调用的 7 个服务初始化（`oe::Initialize`、`aoc::Initialize`、`fs::InitializeForApplication`、`pctl::Initialize`、`err::InitializeContextWriterApi`、`diag::Startup`、`diag::InitializeApplicationAbortObserver`）在无服务进程的宿主上直接以 Result 0 接管 | `dm/host/hle_sdkinit.c` | `runtime/loader.c` 的 `sdk_init_takeover[]`（**逐个符号移植，注释写明为什么**） |
| **`oe` 环境查询逐项接管**：`GetOperationMode`/`GetPerformanceMode`/`GetDesiredLanguage` 等直接返回宿主默认值，而不是走 IPC | `dm/host/hle_oe.c` | `runtime/loader.c` 的 `oe_takeover[]`（10 条，覆盖 `main` 的全部 `oe` 导入） |
| **`HLE_FORCE` 表的概念**：把「必须由宿主接管、语义与真机不同」的导出函数集中成一张表 | `dm/host/hle_*.c`（1,150 条） | 我们只做了 17 条，但**把这 1,150 条提取出来，与本作 `main` 的 553 个导入求交**，得到可执行的差距表：134 条重叠、我们已补 10 条、**待补 124 条**（按服务分组见 `docs/REMAINING_WORK.md` §1.3） |
| **Metal 后端「按阶段、按槽位绑定」**：`put_buf`/`put_tex`/`put_smp` 按 vertex/fragment/compute 分别绑定，而不是塞进参数缓冲 | `dm/gfx/vk/hle_vk.m` | `runtime/host_nvn_metal.m` 的 `bind_uniform_banks` + 逐槽 `setVertex/ FragmentTexture`；这条结论帮我们确定 **平面绑定才是正路**（参数缓冲在 Metal 上会让采样片元丢掉整个 pass） |
| **iOS 与 macOS 的根本差异**：iOS 不允许运行时把代码写进内存执行，所以用生成汇编把重写后的模块**编译期嵌入**可执行文件（`-segprot`） | `dm/tools/gen_embed.py` | **尚未实现**，但已作为约束记录在 `docs/PORT_REPORT.md`；我们的 iOS 产物走 nxnative 的打包脚本，没有自己重做这一步 |
| **一条命令从 NSP 到 app**：`build_ipa_from_nsp.py --platform mac-app|ios`，`--romfs separate` 把大数据留在容器外，`--prepare-xcode --team-id` 走个人签名 | `scripts/build_ipa_from_nsp.py` | 我们直接使用它（见 §3），并把「为什么 `--romfs separate` 能让续签只装 153 MB」写进 `docs/BUILD.md` |

## 2. 只读它产物/元数据的部分

nxnative 的构建在 app 旁留下了几张由**我们自己的游戏文件**生成的表。我们**读取**它们来补全自己的
布局分析，没有把内容抄进仓库（仓库里只有我们自己重新生成的产物）：

| 表 | 内容 | 我们怎么用 |
|---|---|---|
| `shader_map.tsv` | `dm_ctl_sha16` → stage + RomFS 源路径 | 与 `cb_extent.tsv` 连接的钥匙 |
| `cb_extent.tsv` | 每个着色器 uniform 槽的**实测最小字节数**（16–272） | 补出 55 个程序的精确用量；另外 18 个我们从 MSL 声明推出 64 KiB |
| `shader_pairs.tsv` | 24 组真实的 vertex/pixel 配对 | 用它验证「真实配对在无客体数据时会产生退化三角形」 |

产物是我们自己的 `assets/shader-layout.tsv`（73 条声明槽 + 55 条实测尺寸）与
`tools/shader_layout.py`（含 `--emit-c`，生成运行时编译进去的 `build/shader-layout.h`）。

一个从它那里学到的**反向结论**：那 16 位 key **不是** `sha256(control)`（我们实测对不上），
所以连接必须走 `shader_map.tsv`，不能自己重算。

## 3. 直接使用它的部分（可玩那条线）

「现在就能玩」这条路线是**完全用 nxnative 构建的**，我们只提供：
游戏文件夹、密钥、以及本仓库的**续签脚本**（`games/hades/scripts/resign_ios.sh`、
根目录 `scripts/resign_ios.sh --app hades`）与 Mac 直启脚本（`scripts/run_mac.sh`、
`scripts/make_mac_direct_launch.sh`）。

这点必须说清楚，避免误解：**Mac 60 fps / iPhone 可运行，是 nxnative 的功劳**；
本仓库贡献的是把它打包好、把续签与直启流程固定下来、以及那条**自研**的图形层。

## 4. 其它致谢

| 项目 | 用途 | 许可 |
|---|---|---|
| **[libnx](https://github.com/switchbrew/libnx)** | Horizon 服务语义的权威依据：本轮所有 `appletOE` 命令号、`ReceiveMessage` 的 `0x680`、域应答格式、`ConvertCurrentObjectToDomain` 等都出自 `nx/source/services/applet.c` 与 `nx/include/switch/sf/cmif.h` | ISC |
| **[d2r-mobile](https://github.com/jhaizhou-ops/d2r-mobile)** | `third_party/d2r`（ARM64 重写器）与 `d2r-metal`/`d2r-mobile` 参考；本作新增的两项重写能力（VLA `mov sp,x18`、4 字节对齐 RELR）在它的基础上做的 | MIT（`LICENSE` 随附） |
| **Tears of the Kingdom / Odyssey 工作区**（本仓库同级目录） | `games/totk` 的 `bnsh_shaders` 给出了 BNSH 容器布局；`totk_xlate` 与 pinned SPIRV-Cross 直接用于着色器翻译；`games/d3r` 的 `host_*.c` 是服务层骨架 | 见各自目录 |

## 5. 没有采用的东西

- **没有**复制 nxnative 的代码（我们只移植了 17 条接管与若干思路，且逐条注明出处）。
- **没有**采用 Ryujinx：官方仓库已删除，社区镜像被 DMCA 封锁（HTTP 451），因此本轮一切服务语义
  都从 libnx 与真机行为的证据推导。
- **没有**采用 `imink/hades-ios`：它是 `d2r-mobile` 的 fork（《暗黑破坏神 II》），与 Hades II 无关。

## 6. 边界

仓库内不含任何游戏程序、纹理、文本、数据表或着色器，也不含密钥。`assets/` 只有哈希、构建号、
着色器表头字段与公共 SDK 接口名。生成的 `.app` / `.ipa` 含重写后的游戏代码，**仅限本机使用**。
