# 遗留任务清单（2026-12-09 暂停点）

这份文件是「下次接着做」的入口：现状快照、每一块剩余工作的确切范围与数量、可复现的验证命令，
以及哪些工具已经造好可以直接用。

先读 [PORT_REPORT.md](PORT_REPORT.md) 了解整体（两条路线、产物位置、构建与签名步骤），
本文件只讲**剩下什么**。

---

## 0. 现状快照

| 能力 | 状态 | 数字 |
|---|---|---|
| NSP 解密 / ExeFS / RomFS / pin 复现 | ✅ | `make verify-pins` 全绿 |
| ARM64 重写 | ✅ | 3 模块，0 异常 |
| 装载器（映射/重定位/解析） | ✅ | 553 导入 0 未解析 |
| `sm:` TIPC + CMIF domain | ✅ | 10 个服务、21 条 appletOE 命令 |
| init takeover | ✅ | 17 条（7 服务初始化 + 10 `oe` 查询） |
| 着色器全链 | ✅ | BNSH→SPIR-V→MSL→metallib **88/88/88/88** |
| 片元管线合法 | ✅ | **64/64**，0 管线错误 |
| NVN→Metal 层（离屏/窗口/纹理/画廊） | ✅ | 230400/230400 像素、`window visible=yes` |
| uniform 布局 | ✅ | 声明槽 **73/73**，实测最小用量 55/73 |
| 一键回归 | ✅ | `make verify-layer` → 7 passed |
| **客体跑过 SDK 初始化（M1d）** | ❌ | 停在 `sdk+0xc8f808`，3 个服务 |
| **可玩（nxnative 路线）** | ✅ | Mac 60 fps；iPhone 已装（7 天签名） |

---

## 1. 阻塞项：M1d —— 客体执行（最大的一块）

### 1.1 停点与已确认的事实

```
nn::init::Start → sdk 自身初始化 → nn::oe::SetupGpuErrorHandler
   sdk+0x3f8480: 取接口对象 → ldr x8,[x8,#0x190] → blr x8 → 返回非 0 → panic
```

用 `HADES_HOOK_PC=sdk:0x3f84a0` 已解到：被调用者是 CMIF 代理桩，命令号 **130**
（`appletOE`，在 `ILibraryAppletCreator` 对象上），已按 libnx 语义改为「域头 + 移动句柄」应答。

再往里是 `oe` 对象 `sdk+0xc02150` 的**状态机**：

| 项 | 已解出 | 结果 |
|---|---|---|
| 状态字节 `+0x28` | 必须为 1 或 2（`sdk+0x1399b0` 分派） | `HADES_OE_STATE=2` → panic 移到 `sdk+0xc8f650`（更深） |
| 字段 `+0x14` / `+0x10` | `sdk+0x13e3a0` / `0x13e400` 的访问器 | 写 1 后 panic **退回** `sdk+0xc8f808`（更差） |

**结论**：逐字段猜测已到边际收益 0——对象是 SDK 内部状态机，缺的是整层服务实现。

### 1.2 为什么不能靠打补丁跨过

nxnative 有 **1,150 条** `HLE_FORCE` 接管，我们 17 条。这不是补丁差距，是一整套服务层工程量。

### 1.3 HLE 待补清单：124 条（按服务分组）

`main` 的 553 个导入里，nxnative 覆盖 134 条，我们已接管 10 条 → **待补 124 条**。
完整符号列表在 `build/hle-gap.json`（Git 忽略，本地生成）。按建议顺序：

| 顺序 | 服务 | 条数 | 参考实现 |
|---|---|---|---|
| 1 | `nn::fs` | 28 | `nxnative/dm/host/hle_fs.c`、`games/d3r/runtime/host_fs.c` |
| 2 | `nn::codec` + `nn::audio` | 18 + 18 | `hle_codec.c`、`hle_audio.c` |
| 3 | `nn::account` | 14 | `hle_account.c` |
| 4 | `nn::hid` | 13 | `hle_hid.c`（142 条，最大的一块） |
| 5 | `nn::nifm` / `socket` / `ssl` | 8 / 6 / 5 | `hle_net.c`、`hle_ssl.c` |
| 6 | `nn::ro` / `time` / `diag` / `web` | 5 / 3 / 2 / 1 | `hle_misc.c` |

做法：**抄语义不抄代码**——nxnative 每个 `HLE_FORCE` 都写了「为什么必须接管」，
那是我们最需要的部分。每补完一组就跑 `make run` 看停点是否前移。

---

## 2. 着色器/图形层：剩下的都是「要客体数据」

### 2.1 15 个片元程序不出片元

`make nvn-batch` → **49/64 出片元，0 管线错误**。剩余 15 个（`Disappear`、`GaussianBlur`、
`Outline`、`Phantom`、`Shadow3D`…）链接成功、绘制执行，但在**占位 uniform + 零 alpha 纹理**下
按语义 `discard`。

- 已试：全零 uniform、全 1.0 uniform（`NVN_UNIFORM=one`）都不改善。
- 结论：需要**真实矩阵 / 顶点缓冲 / 纹理内容**，只有客体能给 → 依赖 §1。

### 2.2 18 个着色器缺「实测最小用量」

- 声明槽位与缓冲尺寸：**73/73**（从平面 MSL 解析，恒为 64 KiB）
- 实测最小用量：**55/73**（来自 `cb_extent.tsv`，16–272 字节）

缺的 18 个不影响正确性（运行时按声明分配 64 KiB），只影响优化。要补需解 control 块（0x880）里
「槽号→字节数」的编码——已确认**不是**明文 u32/u16，可能是位压缩或用 16 字节为单位。
`tools/scan_control.py` 是为此写的差分工具。

### 2.3 NVN 运行时接线（未开始）

现在只做到「用游戏着色器渲染一帧」；真正的运行时还需要：

| 项 | 说明 |
|---|---|
| 从 control 块解出 cbuf / texture / sampler 布局 | `build/games/HadesII/.../dm/shader_map.tsv` + `c1_full.tsv` 可参考 |
| `nvnWindowAcquireTexture` / `PresentTexture` 接到 drawable | 已有 `nvn_metal_window` 可作为骨架 |
| 管线缓存（按 control+code 的 key） | key 已在 `assets/shader-programs.tsv` |
| 混合/深度/模板状态从 control 翻译 | 目前管线是固定状态 |

---

## 3. 其他服务层（音频 / 输入 / 存档）

都已确认是「host 侧实现」，可以参照 `games/d3r/runtime/host_*.c` 与 nxnative 的 `hle_*.c`：

| 层 | 现状 | 参考 |
|---|---|---|
| 音频（FMOD bank/fsb + `nn::audio`/`nn::codec`） | 未开始 | `hle_audio.c`、`hle_codec.c` |
| 输入（`nn::hid` 31 导入） | 未开始 | `hle_hid.c`、`games/d3r/runtime/host_hid.c` |
| 存档（`nn::fs` 29 导入） | 未开始 | `hle_fs.c`、`host_fs.c` |

---

## 4. 维护性遗留（与上面独立，现在就适用）

| 项 | 触发条件 | 处理 |
|---|---|---|
| **iOS 7 天签名** | 2026-12-16 12:23 之后 app 打不开 | `scripts/resign_ios.sh --app hades`（数据不丢） |
| Mac 重建后入口被还原 | 每次重新打包 Mac 版 | `games/hades/scripts/make_mac_direct_launch.sh` |
| 9.9 GB 产物不在 Git | 删 `build/` 或换机器 | 用自有 NSP + keys 重建（约 2 分钟），并向手机重推 4.2 GB |
| 换 bundle id / team | iOS 会分配新容器 | `push_romfs.sh <UDID> <bundle> <RomFS.img>` 重推 |
| `totk_xlate` 被 SIGKILL | 带 quarantine 的 linker-signed 二进制 | `tools/translate_shaders.py` 已自动复制去属性 |
| 地址/偏移时效性 | 换游戏版本 | `make verify-pins` 会直接报错拦住 |

---

## 5. 怎么恢复工作（命令都在）

```bash
cd games/hades

# 一键回归（改动着色器/图形层后必跑）
make verify-layer            # ~10 s；7 项断言
make verify-layer-quick      # 不重建

# 客体执行（M1d）
make loader                  # M0：装载并停止，退出码 0
make run                     # M1：进入客体代码（默认首个 panic 即停）

# 诊断开关（都是本轮造的，默认关闭）
HADES_IPCVERBOSE=1           # 每条 CMIF/TIPC 命令（服务名、cmd、token、载荷偏移）
HADES_HOOK_PC=sdk:0x3f84a0   # 单点断点：打印寄存器并把 thunk 解析到真实实现
HADES_PANIC_PROBE=1          # panic 时解析对象 / vtable / 槽链
HADES_OE_STATE=1|2           # 种 oe 对象状态字节（诊断）
HADES_OE_HANDLE=<v>          # 种 oe 对象字段（实测更差，仅供对照）
HADES_IGNORE_PANIC=1         # 遇 panic 继续（否则默认停止）
HADES_STUB_FILL=1            # 填未被重定位的 stub 槽（实测更差）
HADES_LOCK_TIMEOUT_MS=<ms>   # ArbitrateLock 等待上限（默认 2000）

# 着色器链
make shader-programs shader-spv shader-msl-flat shader-metallib-flat shader-layout
make nvn-selftest nvn-window nvn-texture nvn-flat nvn-batch nvn-gallery
```

### 诊断工具（`tools/`）

| 工具 | 用途 |
|---|---|
| `reloc_of.py <slot>...` | 某个 GOT 槽由哪条 RELA/JMPREL 绑定、符号是什么 |
| `who_writes.py <slot>...` | 哪个 `adrp`+`str`/`add` 写这个槽；以及 RELR 是否覆盖 |
| `scan_control.py [name]` | 在 control 块里定位已知的 uniform 尺寸，用于反推编码 |
| `check_assets.py` | CI 用：校验提交的 pins / 布局表 / 名单（不需要游戏数据） |
| `romfs_read.py <路径>` | 从 NSP 里取单个 RomFS 文件（不落盘 4.5 GB） |

### 参考材料（本地，Git 忽略）

| 路径 | 内容 |
|---|---|
| `build/refs/nxnative`（438 MB，commit `01e621b0124e`） | 完整的 HLE 服务层与 Metal/Vulkan 后端；`dm/games/0100A00019DE0000/` 是本作 profile |
| `build/refs/libnx` | `nx/source/services/applet.c` 是本轮所有命令语义的依据 |
| `build/games/HadesII/0100A00019DE0000_build/dm/*.tsv` | nxnative 构建留下的 `shader_map` / `cb_extent` / `shader_pairs` |
| `build/hle-gap.json` | 124 条待补符号的完整清单 |

---

## 6. 一句话建议

- **想玩**：用 nxnative 那条线，已经在跑（Mac 60 fps / iPhone 可运行），只需记得续签。
- **想自主**：从 §1.3 的 `nn::fs`（28 条）开始，每补完一组跑 `make run` 验证停点前移；
  图形侧的机制已经完备，不需要重做。

## 7. 合法边界

仓库内不含任何游戏程序、纹理、文本、数据表或着色器，也不含密钥。`assets/` 只有哈希、构建号、
着色器表头字段与公共 SDK 接口名。生成的 `.app` / `.ipa` 含重写后的游戏代码，**仅限本机使用，不得分发**。
