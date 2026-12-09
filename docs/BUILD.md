# 新机器上的最小构建步骤（Hades II 0.0.126424）

本文件只讲「换一台 Apple silicon Mac 怎样最快得到 `Hades II.app`」，以及每一步的**实测**耗时与
磁盘占用。原理与缺口见 [PORT_STATUS.md](PORT_STATUS.md)，目标与限制见 [../README.md](../README.md)。

## 1. 环境

| 项 | 要求 | 本机实测 |
|---|---|---|
| 芯片 | Apple silicon | Apple M4 Pro |
| 系统 | macOS 26+ | 26.7.1 |
| Xcode 命令行工具 | 提供 `xcrun clang` 与 Objective-C/Cocoa SDK | Xcode 27.2 (27B52)，clang 21.0.0 |
| Python | 3.10+（用到 `lz4`、`capstone`、`cryptography`） | 3.15.2 |
| 网络 | 仅 `make deps` 首次安装 Python 依赖时需要 | — |

本作**不需要** Homebrew 的 `opus` / `libvpx`（那是 Odyssey/TOTK 音频路径的要求），也不需要固件——
字体随游戏 RomFS 分发（`Fonts/`）。

## 2. 只需要两样输入

1. 你自己转储的 **Hades II 0.0.126424 基础 NSP**（`0100A00019DE0000`）。
2. 你自己主机导出的 **`prod.keys`**（含 `header_key` 与 `titlekek_0b` 即可；本作 NCA 头部为 gen 11）。

密钥只放在工作区**外**的任意路径，通过 `KEYS=` 传入；仓库的 `games/hades/.gitignore` 已忽略
`prod.keys` / `title.keys` / `*.keys`，避免误提交。本项目不协助获取密钥或游戏文件。

## 3. 最小步骤

```bash
cd games/hades

make deps                       # 创建 .venv 并安装 cryptography / lz4 / capstone

GAME="/path/to/Hades II [0100A00019DE0000][0.0.126424][US][Base].nsp"
KEYS="/path/to/your/prod.keys"

make extract modules rewrite pins check-link tables \
  GAME="$GAME" KEYS="$KEYS"
make loader                     # M0 检查点：装载并停止，退出码 0
make app GAME="$GAME" KEYS="$KEYS"
open "build/Hades II.app"
```

也可以一次跑完：

```bash
make extract modules rewrite pins verify-pins check-link tables loader app \
  GAME="$GAME" KEYS="$KEYS"
```

所有目标都是**幂等**的：已完成且校验通过的产物会被跳过；报错修好后重跑同一条命令即可。

## 3.5 升级到 update 版本（可选）

update 版（例如 `0100A00019DE0800` / v655360 / 1.0.141667）**不需要额外参数**：
把 update 的 NSP 放在与 base 同一个文件夹里，打包脚本会自动配对（它扫描文件夹里的
NSP，识别 base 与 update，选最高版本）。

以 nxnative 那条线为例（本机实测）：

```bash
cd games/hades
ln -s "/path/Hades II [0100A00019DE0800][v655360][Up v1.0.141667].nsp" \
      "build/games/HadesII/Hades II [0100A00019DE0800][v655360][Up v1.0.141667].nsp"

# 重打 Mac 版（会自动识别 update）
cd build/refs/nxnative
.venv/bin/python scripts/build_ipa_from_nsp.py \
  "$PWD/../../games/HadesII" -k <prod.keys> --platform mac-app
```

实测差异（base v0 → update v655360）：

| 项 | base v0 | update v655360 |
|---|---|---|
| 提取产物 | 4.2 GB | **4.6 GB / 5,262 文件**（`extract/` 下同时保留 `v0` 与 `v655360`） |
| 着色器 | 88 个 | **55 个**（update 换了着色器集） |
| 游戏内 SDK | `nnSdk-19_3_9` | **`nnSdk-20_5_15`**（日志里可核对） |
| Mac app 体积 | 4.4 GB | 4.8 GB |
| iOS 游戏数据 | 4.2 GB | **4.96 GB**（必须重推） |

iOS 端升级后要做三件事（与首次安装相同）：

1. `--platform ios --romfs separate --prepare-xcode --team-id <TEAM> --bundle-id <BUNDLE>` 重新准备工程；
2. `xcodebuild ... -allowProvisioningUpdates build` + `devicectl device install app`；
3. **重推游戏数据**，路径换成新版本：`scripts/push_romfs.sh <UDID> <bundle> <.../extract/v655360/RomFS.img>`
   —— update 改了 RomFS，不推会停在旧数据上。

### 同步存档（Mac ↔ iPhone）

存档位置两端一致：`save/` 下的 `ProfileN.sav`，加上一个 16 字节的 `activeProfile`
（`SGB1` + u32 长度 + `ProfileN`，它决定游戏加载第几格）。

```bash
# 把一份 Profile4.sav 装到 Mac 与 iPhone（默认源：~/Downloads/d3r/H2_1.0_100_Save by CloversDad）
games/hades/scripts/sync_saves.sh --slot 4

# 只装一端
games/hades/scripts/sync_saves.sh --slot 4 --to ios
games/hades/scripts/sync_saves.sh --source /path/Profile2.sav --to mac

# 反过来：把手机上的存档拉回 Mac
games/hades/scripts/sync_saves.sh --pull

# 先看会做什么
games/hades/scripts/sync_saves.sh --slot 4 --dry-run
```

脚本会先把目标 `save/` 复制到带时间戳的 `save-backups/`（手机端同样），再替换文件，
并更新 `activeProfile` 指向该槽。**运行前请先退出游戏**（两端都要），因为存档是按事务换目录的。

### 双击没反应 / 图标一直抖动时

`direct` 入口现在把输出写进 **`~/Library/Logs/Hades II/direct.log`**（Finder 启动没有终端，
不重定向就什么都看不到）。按这个顺序查：

1. **是否已有实例在跑**——这是本机实测最常见的原因：

   ```bash
   pgrep -fl "Hades II.app/Contents/MacOS/dmhost"
   pkill  -f  "Hades II.app/Contents/MacOS/dmhost"   # 有就杀掉，再双击
   ```

   这层把 guest 映射在固定虚拟地址上，第二个实例映射失败会在初始化阶段 abort，
   表现就是「图标抖动一下就没了」。

2. **看日志**：`tail -40 ~/Library/Logs/Hades II/direct.log`。
   出现过 `font_load_init.cold.1` + `main+0x2a5f9c` 的 abort 栈，就是上面那条并发实例导致的。

3. **一劳永逸的替代入口**（带终端输出）：

   ```bash
   games/hades/scripts/run_mac.sh --log /tmp/hades.log
   ```

两个容易忘的点：

- **Mac 版重建会覆盖 `Info.plist`**，直启入口要重跑 `games/hades/scripts/make_mac_direct_launch.sh`；
- **iOS 首次启动会停在启动器设置页**，可以用 `Documents/env.txt` 关掉：写入
  `DM_LAUNCHER=0`（顺带 `DM_SHOW_FPS=1` 显示帧率）。

> 注意：本仓库**自研**那条线（`probe/`、`rewritten/`、`assets/expected-v0.json`）固定针对 **base v0**。
> 升级 update 不会动它，`make verify-pins` 仍按 base 校验；若要改成针对 update，需要重新
> `make extract modules rewrite pins` 并换一份 pin。

## 4. 实测耗时（M4 Pro，macOS 26.7.1，页缓存已热）

| 步骤 | 目标 | 实测 | 产物 | 占盘 |
|---|---|---|---|---|
| 依赖安装 | `make deps` | 0.4 s（已装；首次联网约数十秒） | `.venv/` | 37 MB |
| ExeFS 提取 | `make extract` | **0.2 s** | `probe/exefs/`（4 文件）、`probe/extraction-manifest.json` | 10 MB |
| 模块分析 | `make modules` | **0.5 s** | `probe/elf/`（ELF + 符号清单 + `modules.json`） | 26 MB |
| ARM64 重写 | `make rewrite` | **22.0 s** | `rewritten/v0/`（3 个 `.patched.bin` 及 fixups/gates/sites） | 104 MB |
| 图标与 NACP | `make build/AppIcon.icns` | **0.5 s** | `build/AppIcon.icns`、`probe/control.json` | 2.4 MB |
| 写入 pin | `make pins` | **0.1 s** | `assets/expected-v0.json`、`probe/main-npdm.json` | 20 KB |
| 校验 pin | `make verify-pins` | 0.18 s | — | — |
| 链接校验 | `make check-link` | 0.49 s | `probe/link.json` | 40 KB |
| 运行时表 | `make tables` | **21.4 s** | `build/runtime_tables.h`、`runtime-layout.json` | 3.4 MB |
| 装载器编译 | `make build/hades-loader` | 1.2 s | `build/hades-loader` | 3.5 MB |
| App 二进制 | `make build/app/hades-app` | 1.5 s | `build/app/hades-app` | 3.6 MB |
| 打包 | `make app` | 0.7 s | `build/Hades II.app` | 109 MB |
| RomFS 列表（可选） | `make romfs-list` | 0.06 s | 仅打印统计 | — |

从零到 `.app`（不含首次 `make deps`）约 **49 秒**；两个大项是重写（22 s）与运行时表（21 s）。

## 5. 磁盘

| 内容 | 大小 |
|---|---|
| 输入 NSP | 4.3 GB |
| `.venv` + `probe` + `rewritten` + `build` | 约 300 MB |
| 可选 RomFS 抽取（`make romfs-tree`） | +4.5 GB（5,172 文件，写入 `game/romfs`） |

即：只做 Mac 端打包准备约 5 GB；同时解包 RomFS 约 9.5 GB。

## 6. 可复现性

- 重写是确定性的：删掉 `rewritten/` 重跑 `make rewrite` 后，`make verify-pins` 与
  `assets/expected-v0.json` **逐字节一致**（本机已实测）。
- `assets/expected-v0.json` 只含哈希、Build ID、导入/导出计数与 NACP 版本，不含任何密钥或游戏数据。
- `make extract` 会校验 ExeFS 的 FS 头、哈希表与每个数据块；签名（RSA）不校验。

## 7. 常见失败与定位

| 现象 | 原因与处理 |
|---|---|
| `Missing header_key in prod.keys` | 密钥文件不完整；换用自有主机导出的完整 `prod.keys` |
| `Missing titlekek_0b in prod.keys` | 密钥代际不足（本作 gen 11）；更新自有导出的密钥文件 |
| `Expected base game 0100A00019DE0000; updates, DLC… unsupported` | 传入的不是本作基础版 NSP，或选错了文件 |
| `verify-pins` 报 `NACP display version` 不一致 | 不是 0.0.126424；本工作区的 pin 只对这一版有效 |
| `verify-pins` 报某个 `rewritten/*.patched.bin` 不一致 | 重写规则或输入被改动；先 `make rewrite` 再看差异 |
| `check-link` 出现新的 `unresolved` | 该符号没有归属；若是新服务/NRO，需在 `scripts/check_link.py` 归类并补宿主实现 |
| `make tables` 报 `RELR relocation outside writable image` | 遇到新的对齐/编码形态；参考 `third_party/d2r/relr.py` 的现有放宽逻辑 |
| `make rewrite` 报 `writes sp: …` | 遇到了新的「写 sp」指令形态；参考 `patch_nso.py` 的 `site_sp_write` |
| `make nvn` 找不到头文件 | 该目标需要一份 `nvn.h`，用 `NVN_H=/path/to/nvn.h` 指定；已生成好的表已随仓库提供，平常不需要跑 |

## 8. 可选步骤

```bash
# 只列 RomFS（不落盘）
make romfs-list

# 解包整个 RomFS 到 game/romfs（约 4.5 GB）
make romfs-tree

# 读任意一个 RomFS 文件（例如一个预编译着色器）
.venv/bin/python tools/romfs_read.py Shaders/NVN/bin/Default.vert \
  --keys "$KEYS" --out /tmp/Default.vert

# 重建 NVN 入口表（需要 nvn.h）
make nvn NVN_H="/path/to/nvn.h"

# M1：真正进入客体代码（会停在 SDK 断言，见 PORT_STATUS.md §4）
make run
```

## 9. 合法边界

`build/Hades II.app` 含游戏代码（重写后的模块与游戏图标），只能在本机使用，**不得分发**。
仓库内不存放 NSO/BNSH/RomFS 内容、密钥或 SDK 文件。
