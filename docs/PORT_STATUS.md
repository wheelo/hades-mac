# Hades II 0.0.126424 — 原生移植现状（M0 完成，M1 已测）

本文件记录**可复现的事实**，不是路线图承诺。所有数字都来自本机对玩家自有 NSP 的提取、重写与运行，
命令见文末「复现」；新机器上的最小步骤与实测耗时见 [BUILD.md](BUILD.md)。M0 = 装载器核心跑通；M1 = 开始执行客体代码。

## 0. 结论先说

- 这份 NSP 完整可解：`0100A00019DE0000`，base v0（版本串 `0.0.126424` 来自 NACP），
  Program NCA 4,528,373,760 字节，key generation 11（`titlekek_0b`），ExeFS 三个模块全部通过
  容器哈希校验。
- 三个模块都能干净重写为 macOS 原生镜像；本作要求重写器新增两类支持（见 §2）。
- 原生链接模型成立：`main` 的 553 个导入**全部有归属**（418 跨模块 / 86 宿主 libc /
  41 EOS NRO / 8 弱符号），未解析为 0。
- 装载器在真实镜像上完成映射、重定位与解析：13,107 + 33,849 + 41 条重定位，569 + 23,007 + 3 个符号。
- `build/Hades II.app` 可从 Finder 启动，在窗口里显示装载报告（108.9 MB，ad-hoc 签名）。
- 客体代码已开始执行：`nn::init::Start`（五参数版）→ `GetInfo` 系列 → rtld 回调 →
  `sm:` 连接 → 首个 IPC 请求 → 停在 SDK 断言（`svcBreak reason=0`，`sdk+0xc8f808`）。

## 1. 已核验的输入

| 项 | 值 |
|---|---|
| Title ID / 版本 | `0100A00019DE0000` / `0.0.126424`（NACP `display_version`） |
| 容器 | NSP（PFS0），4,319.1 MiB |
| Program NCA | `897dfed9499b8fd73c2b3705dc991b96.nca`，4,528,373,760 字节，sections 0/1/2 |
| Meta NCA | `121cc3cf1d67f5a189b1daa3729c423c.cnmt.nca`（CNMT：KeyGeneration 18） |
| Control NCA | `a998f6f145baa7b092624e329f4c2db4.nca`（NACP + 图标） |
| ExeFS | `main` 4,414,519；`sdk` 6,245,705；`rtld` 8,550；`main.npdm` 1,604 |
| 模块 Build ID | main `5219053e5eb156be…`；sdk `d83a56a555879841…`；rtld `2cf5725b70d9684e…` |
| NPDM | 程序名 `SupergiantIris`；权限含 `nvdrv`、`vi:u`、`audout:u`、`ssl`、`nifm:u` 等 |

`main` 的依赖只有两个：`nnSdk.nss` 与 `C:/Jenkins/workspace/Iris_Switch_Latest/Code/Libs/NX64/EOSSDK-Switch-Shipping.nrs`。

## 2. 重写（`make rewrite`）

`third_party/d2r/patch_nso.py`，`DM_RULESET=native`：

| 模块 | plain | cond | pcrel | br | sp | tpidr_r | tpidrro_r | tpidr_w | cntpct | svc | patch 字节 | gates |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| rtld | 9 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 6 | 600 | 6 |
| main | 7,082 | 96 | 72 | 4 | **1** | 132 | 0 | 0 | 0 | 0 | 307,976 | 0 |
| sdk | 14,614 | 171 | 55 | 8 | 0 | 2 | 123 | 3 | 40 | 58 | 1,411,144 | 98 |

本作为此新增的两项重写器能力（都在 `third_party/d2r` 内）：

1. **VLA 的 `mov sp, x18`**（`main+0x1515a0`）：`sub x18, sp, size` 后 `mov sp, x18` 是变长栈分配，
   x18 被当通用临时寄存器。新增 `site_sp_write`：先把旧 sp 存入暂存寄存器，改完 sp 后用 `LDUR`
   从旧 sp 处恢复暂存寄存器（基址=目标寄存器的编码合法）。全模块仅此 1 处。
2. **RELR 的 4 字节对齐地址项**：`main` 的 `DT_RELR` 表里有 8 字节指针落在 4 字节对齐地址
   （如 `0x6a4e64`），`relr.py` 原先强制 8 对齐会误判越界。放宽为「只校验范围与字长」，
   加载器改用 `memcpy` 写入以避免非对齐类型解引用。

## 3. 链接模型（`make check-link`）

| 模块 | 导入 | 跨模块 | 宿主 libc | 外部 NRO | 弱符号 | 未解析 |
|---|---|---|---|---|---|---|
| rtld | 2 | 2 | 0 | 0 | 0 | 0 |
| main | 553 | 418 | 86 | 41 | 8 | **0** |
| sdk | 8 | 3 | 5 | 0 | 0 | 0 |

- **41 个 `EOS_*`**：来自 RomFS 的 `nro/EOSSDK-Switch-Shipping.nro`（14,131,200 字节），不在 ExeFS。
  M0 不加载该 NRO，宿主以空实现应答并计为 `extern`；真正的离线 shim（正确的 `EOS_EResult` 码）
  属于服务里程碑的工作。
- **8 个 `glslc*`**：`binding=2`（STB_WEAK），按 ABI 解析为 NULL，游戏会走无编译器的回退路径。

`main` 的系统服务导入分布（共 553）：

| 服务 | 数量 | 服务 | 数量 |
|---|---|---|---|
| libc / math | 202 | account | 15 |
| `nn::os` | 44 | `nn::mem` | 11 |
| EOS（NRO） | 41 | `nn::oe` | 10 |
| libc++ | 38 | `nn::ro` | 8 |
| `nn::codec` | 34 | `nn::nifm` | 8 |
| `nn::hid` | 31 | glslc（弱） | 8 |
| `nn::fs` | 29 | `nn::ssl` | 6 |
| `nn::audio` | 22 | `nn::web` | 6 |
| `nn::socket` | 19 | 其余（vi/time/crypto/util…） | 16 |

## 4. 装载器（`make loader` / `make run`）

`build/hades-loader`（同一份代码也编进 `.app`）：

```
[hades] rtld at 0x7000000000, 80 KiB, 3 symbols, 41 relocs, 6 gates
[hades] main at 0x7020000000, 91504 KiB, 569 symbols, 13107 relocs, 0 gates
[hades] sdk  at 0x7040000000, 14128 KiB, 23007 symbols, 33849 relocs, 98 gates
module     relocs      cross     host   extern   loader   weak unresolved
rtld           41          2        0        0        0      0          0
main        13107        988       49       41        0      8          0
sdk         33849         10        0        0        0      0          0
```

`HADES_LOAD_ONLY=1`（`make loader`）在解析完成后停止并返回 0，是确定性的 M0 检查点。

`make run` 继续执行客体代码，本机实测走到：

1. `nn::init::Start`（五参数：handle, arg, init, main, finalize）——本作 SDK 导出
   `_ZN2nn4init5StartEmmPFvvES2_S2_`；装载器同时保留四参数旧形态的回退。
2. `svc 0x29`（`GetInfo`）一串查询：堆 `0x300000000`、别名 `0x380000000`、栈。
3. `svc 0x6`（`QueryMemory`）、`0xc`（`MapMemory`）、`0x25`（`SetMemoryAttribute`）。
4. `[hades] rtld callback: modules linked`，随后 `connect sm:`。

### 4.1 这是 TIPC，不是 CMIF（本作 SDK 的关键差异）

`sm:` 的首个请求头是 `10 00 00 00 | 00 00 00 80 | 01 00 00 00`：HIPC 的 type 字段为 **0x10**
（`TIPC_BASE = 16`），带 special header 与 pid，**没有 `SFCI` 魔数**。原实现只认 CMIF，扫描不到
魔数就不回包，SDK 拿到未作答的缓冲后 panic。补上 TIPC 后（帧格式：4 字节 result 起头、命令号 =
`type - 16`、moved handle 走 special 段），`sm:` 握手完成：

```
[hades] tipc sm cmd 0 -> success                                  # Initialize / RegisterClient
[hades] tipc GetService "lm" -> handle 0x400
[hades] tipc GetService "apm" -> handle 0x401
[hades] tipc GetService "appletOE" -> handle 0x402
[hades] tipc GetService "aoc:u" -> handle 0x403
[hades] tipc GetService "ectx:aw" -> handle 0x404
[hades] tipc GetService "pctl" / "pctl:s" / "pctl:a" / "pctl:r" -> 0x405..0x408
[hades] tipc GetService "time:u" -> handle 0x409
```

同时修正了两处 ABI：本作 SDK 的 `GetProcessId`(0x24) / `GetThreadId`(0x25) 包装把 **x1** 写回
输出指针（与 0x18/0x1f 同形）；此前留下原句柄当 ID，会让 SDK 的锁标签带上错误线程号。

### 4.2 服务命令阶段（已被 §4.4 取代，保留观测记录）

拿到句柄后，游戏开始向具体服务发命令，实测停在这里：

- 向 `appletOE`（handle `0x402`）发出的 CMIF 命令只得到「成功、无数据」的应答，SDK 在
  `cmd=1` 之后 panic（`guest svcBreak reason=0 at sdk+0xc8f808`，帧落回 `oe` 范围
  `sdk+0x3f8544` → `0x1405b0` → `0x13e890` → `0x144aa4`）；这就是**首个真实失败**。
- 随后主线程首次 `svc 0x1a`（`ArbitrateLock`）发现 sdk 数据区 `0x7040b93198` 的字已是
  `0x40000201`（静态数据里是 0，说明是客体自己写的；低 16 位正是线程句柄 `0x201`），
  即「同一线程已持锁」形态，宿主会等 2 秒后强制取得并打印一行诊断
  （`HADES_LOCK_TIMEOUT_MS` 可调），避免整进程死等。

这两处说明**服务命令的语义**（而不是握手）才是下一阶段的工作量。另外，宿主目前把 `svcBreak`
记录后返回，以便继续观察后续行为；正式的 panic 语义（终止/回溯）属于后续里程碑。

调试开关：

| 变量 | 作用 |
|---|---|
| `HADES_IPCVERBOSE=1` | 打印每条 CMIF/TIPC 命令（服务名、cmd、token）与请求结构 |
| `HADES_IPCDUMP=1` | 转储 TLS 前 0x80 字节 |
| `HADES_FUTEX_TRACE=1` | 打印前 24 次 lock/unlock/wait/signal |
| `HADES_LOCK_TIMEOUT_MS` | `ArbitrateLock` 的等待上限（默认 2000） |
| `HADES_IGNORE_PANIC=1` | 遇 guest panic 继续执行（默认停止，退出码 7） |
| `HADES_WATCH_WRITE=<module>:<offset>` | 软件写断点：页保护 + SIGBUS/SIGSEGV，抓到写入 PC/寄存器后恢复并继续 |

### 4.3 逐条核对 `appletOE` 的命令序列

把 `svc 0x21` 的请求按 libnx 的 HIPC/CMIF 结构逐字段解码（`HADES_IPCVERBOSE=1` 下的
`[ipc] struct` 行），实测有兩種形状：

| 会话 | type | special | pid | copy | move | data 起点 | CMIF 载荷 |
|---|---|---|---|---|---|---|---|
| `lm` / `apm` 等 | 7 | 0 | 0 | 0 | 0 | `+0x8` | `+0x10` |
| `appletOE` | 6 | 1 | 1 | 1 | 0 | `+0x18` | `+0x20` |

`appletOE` 上依次出现 cmd **0 → 0x14 → 0xb**（调用链已定位到
`nn::oe::InitializeApplet` → `0x1c984c` → `0x1d7984` → `0x1d7a90` → `0x14dcb4` → `0x14eb10`）。
三个关键实测结论：

1. **只替换 CMIF 头与数据（保留请求的 HIPC 头）会被接受**：SDK 继续走 cmd 0x14、0xb，
   随后照常去取 `aoc:u` / `ectx:aw` / `pctl*` / `time:u`，共 10 个服务。
2. **在应答里回 moved handle 会被拒绝**：无论用 `hipc_reply` 完整重写，还是按请求形状
   （`has_pid` + `nmove=1`、载荷仍对齐到 `+0x20`）构造，SDK 都以同一码值 panic：
   `info=0x1A80A`（4 字节）。也就是说本作对这些 `oe` 命令**不期待**子会话句柄。
3. **请求缓冲区会被复用**：type 6 请求的 pid 第二个字里能看到上一次应答留下的 `'SFCO'`
   残留——所以不要依赖“清零整个 TLS”的应答方式，只改该改的字段。

**修正（同轮后续实测）**：打开 `HADES_PANIC_STOP=1` 后可以确认，**首个 panic 就发生在
`appletOE` 的命令序列里**——之前的「继续」是因为宿主吞掉了 panic，随后发展成 §4.5 的死锁。
用 `HADES_IPCVERBOSE=1` 记录到的完整序列（16 条后 panic）：

```
appletOE cmd=0 0 20 11 0 1 2 1 3 4 1000 900 91 130 0 1  ->  svcBreak
```

字节级转储确认 `1000/900/91/130` **确实写在 cmd 字段**（例如 `SFCI | version=1 | 0x3e8 | 0`），
不是解析错位。同一会话的请求还有一段稳定的 4 词上下文（`type=6, ndata=0xc` 之后：
`3, 0x402, 0x00100001, N`），CMIF 头落在 `+0x20`。这些大命令号说明客体在调用
`oe` 的另一组接口（不是 `IApplicationProxy` 的 0/1/2/…），必须按接口定义实现。

载荷位置本身也是实测的一部分：CMIF 头在 **`+0x10`（type 7）/`+0x20`/`+0x30`（type 6）** 都出现过，
且 TLS 缓冲区复用会留下旧头，所以解析改为「从结构算出的 data 起点向上找第一个 `SFCI`」，
并在结构位置没有魔数时回退扫描。**决定性判据**：同一会话里 `+0x28` 的值会变化（`0xc` → `0x3e8`），
若那是对象 id 就应保持不变——因此它确实是**命令号**，`1000/900/91/130` 是真实命令，
不是解析错位。

仓库内没有 `oe` 接口定义（libnx/Ryujinx 的 `oe` 实现）可参照，下一步应引入一份接口定义
再实现，而不是继续猜。

下一步优先级调整为：

1. **`ArbitrateLock` 的 `0x40000201` 字**：静态数据为 0、运行期没有 svc 写入它，说明是客体
   自己写的；用硬件写断点（lldb `watchpoint set expression -w write`）抓到写入点即可定性。
2. 抓 `0x1A80A` 的来源：在 `0x42fb60` / `0x42c884` 路径上确认它是 Result 还是消息 id
   （`R_MODULE(0x1A80A)=0xD4`，`R_DESCRIPTION=0xA`）。
3. 之后再按服务优先级补命令（`appletOE` → `apm`/`lm` → `time:u`）。

### 4.4 CMIF domain 已实现（`appletOE` 从崩溃推进到跑完接口建立）

命令表来自 **libnx 源码**（`nx/source/services/applet.c`，ISC；已克隆到 `build/refs/libnx` 仅作参考，
不入库），线格式来自 `nx/include/switch/sf/cmif.h`：

```
域请求  CmifDomainInHeader {u8 type; u8 n_in_objects; u16 data_size; u32 object_id; u32 pad; u32 token}
        CmifInHeader       {magic 'SFCI', version, command_id, token}
域应答  CmifDomainOutHeader {u32 n_out_objects; u32 pad[3]}
        CmifOutHeader      {magic 'SFCO', version, result, token}
        data[…]; objects[…]            ← 对象 id 落在 hdr+16+data_size 之后
```

之前的应答只写 `SFCO`，SDK 解析域应答时把 `SFCO` 当成 `n_out_objects`，直接报
**InvalidCmifOutHeader** 并 panic —— 这正是那个 `info=0x1A80A` 的来源。

本作实测的 `appletOE` 命令与 libnx 一一对应（都是 `_appletCmdGetSession`，各返回一个域对象）：

| cmd | 接口 | cmd | 接口 |
|---|---|---|---|
| 0 | ICommonStateGetter | 11 | ILibraryAppletCreator |
| 1 | ISelfController | 20 | IFunctions |
| 2 | IWindowController | 21/22/23 | GlobalState/ApplicationCreator/CommonFunctions |
| 3 | IAudioController | 1000 | IDebugFunctions |
| 4 | IDisplayController | 10 | IProcessWindingController |

注意这是**两层**结构：`appletOE` 的 cmd 0 返回 **IApplicationProxy**，代理对象上再用 0/1/2/3/4/11/20…
取各接口。把同一张表套到接口对象上是错的（`ICommonStateGetter` 自己的 cmd 1 是
`ReceiveMessage`、cmd 5 是 `GetOperationMode`、cmd 6 是 `GetPerformanceMode`、cmd 91 是取配置）。

当前实测进度：

- `appletOE` 的 18 条命令全部按域语义应答通过（此前 SIGSEGV 发生在第 6 条）；
- `ICommonStateGetter` 的 `ReceiveMessage`（cmd 1）按 libnx 语义返回 **0x680**
  （`R_FAILED(res) = res != 0`，`R_VALUE(res) = res & 0x3FFFFF`，调用方据此 continue），已被接受；
- 停点随后前移到 `nn::oe::SetupGpuErrorHandler`（`sdk+0x3f8480`）：它取一个接口后调用
  **C++ vtable slot `0x190`**，返回非 0 即 panic。注意 slot 偏移是 C++ 虚表索引（第 50 项），
  **不等于 CMIF 命令号**，映射它需要该 C++ 接口声明（libnx 只提供扁平代理，无法直接换算）；
- 已顺带实现 libnx 有据的一条：`ICommonStateGetter` cmd **110** = `appletOpenMyGpuErrorHandler`
  → 返回 `IGpuErrorHandler` 域对象，其 cmd 100 返回 u64 大小。实测该命令尚未被执行到（停点更早），
  作为后续步骤的脚手架保留；
- 默认行为改为**遇首个 panic 即停**（`HADES_IGNORE_PANIC=1` 才继续）：继续执行会让 panic 线程
  停在 abort 机制里并反复重试，实测产生过 74 万行日志。

### 4.6 已实现 init takeover（本轮），停点定位到 sdk 内部

按 nxnative 的 `dm/host/hle_sdkinit.c`（MIT）移植了 **init takeover** 机制到 `runtime/loader.c`：

| 接管 | 内容 |
|---|---|
| SDK 服务初始化（7 项） | `nndiagStartup`、`oe::Initialize`、`aoc::Initialize`、`err::InitializeContextWriterApi`、`fs::InitializeForApplication`、`pctl::Initialize`、`diag::InitializeApplicationAbortObserver` |
| `nn::oe` 环境查询（10 项） | main 的全部 `oe` 导入：`GetOperationMode`→1（掌机）、`GetPerformanceMode`→0、`GetDesiredLanguage`→`en-US`、`TryPopNotificationMessage`→无消息、`GetNotificationMessageEvent`→0、四个 `Set*`→0 |

机制说明：这些条目在**导入解析**阶段生效（与 nxnative 的 `force_lookup` 同一层），返回 **Result 0**（原 `host_stub` 是 `void` 返回，返回值会被 `R_FAILED` 检查，不能复用）。开关：`HADES_VERBOSE_INIT=1` 打印每次命中。

**实测结果**：10 个 `oe` 导入全部命中（日志可证），但 panic 位置**未变**（`sdk+0x3f808`/`0x3f8544`，`nn::oe::SetupGpuErrorHandler`），且 `svc 0x01`（`SetHeapSize`）从未被调用。

**因此结论更精确了**：停点发生在 `nn::init::Start` 的 **sdk 自身初始化**里，早于 main 调用这些 `oe` 函数；`SetupGpuErrorHandler` 是 sdk **模块内直接调用**的，导入级接管到不了。**本轮新增的探针与结论**（`HADES_PANIC_PROBE=1`）：

停点处的调用链已解到最后一层：`nn::oe::SetupGpuErrorHandler` 通过 thunk `sdk+0x62ef40` 取接口对象，
而该 thunk 是 `adrp page 0xb7c000 + ldr [x16,#0x172*8]` → **GOT `sdk+0xb7cb90`**（文件里是 0x62ef40，
一个 PLT 式跳板），跳板再经 **GOT `sdk+0xb76ff8`**。实测运行时：

```
[probe] sdk+0xb7cb90 = 0x70401c61c0 (getter, a thunk)
[probe] sdk+0xb76ff8 = 0            ← 槽是 0：没有被填充
```

**完整排查结果（三步，最后一步推翻了中间假设）**：

| 步 | 工具 | 结果 |
|---|---|---|
| 1 | `tools/reloc_of.py` | `DT_RELA`/`DT_JMPREL` 中**没有**指向 `0xb7cb90`/`0xb76ff8` 的重定位 |
| 2 | `tools/who_writes.py` | 三个模块的 text 里**没有任何** `adrp`+`str`/`add` 写向 `0xb76ff8` |
| 3 | 同上 | `DT_RELR`（14,682 条）**不覆盖**该槽 |

结论修正：`0xb76ff8` 是**由 dyld 惰性绑定**的槽（arm64e 的 authenticated-GOT 惯用法：
`adrp x16,page; ldr x17,[x16,#off]; add x16,x16,#off; br x17`），不是由 sdk 初始化写入的。
因此**这个跳板不在 panic 路径上**——「初始化写了槽但 panic 了」的假设不成立。

这一步是否定结果，但把范围缩小了：panic 仍然是 `nn::oe::SetupGpuErrorHandler` 里 slot `0x190`
那次调用的返回值问题；要定位它，需要拿到**被调用者**（而不是它的取用跳板）。可行的下一步是用
同样的探针在 `blr x8` 之前抓 `x8` 的值并 describe_pc——这需要在该 PC 上下断点，而不是在 panic 时回溯。

### 4.7 单点钩子把 M1d 的失败调用定位到具体命令（本轮）

新增 `HADES_HOOK_PC=<module>:<offset>`：把一条 guest 指令临时改成 `BRK`，在该 PC 打印寄存器，
再把原指令写回并让 CPU 重新执行它（不改变行为）。用它断在
`nn::oe::SetupGpuErrorHandler` 的 `ldr x8,[x8,#0x190]`（`sdk+0x3f84a0`）：

```
[hook] hit at 0x70403f84a0
[hook]   object x0   = 0x7040ba94a0 (sdk+0xba94a0)
[hook]   vtable x8   = 0x7040b53e68 (sdk+0xb53e68)
[hook]   callee     = 0x70401d8884 (sdk+0x1d8884)
```

被调用者是 sdk 的 CMIF 代理桩，桩体是 `add x0,x0,#8; mov w2,#0x82; b <dispatch>` —— **命令号 0x82 = 130**。
对照日志，正是 `appletOE cmd=130`，而且它在 **`obj=3`（ILibraryAppletCreator）** 上，
不是我们原先假设的 `ICommonStateGetter`。

**修复**：按 libnx `_appletCmdGetEvent` 的语义，把 cmd 130 与 `ICommonStateGetter` 的 cmd 0 应答改成
「**域头 + 移动句柄**」（`cmif_reply_domain_handle`；之前用非域应答会被判 `0x1A80A InvalidCmifOutHeader`）。
效果：panic 位置从 `sdk+0xc8f808` 移到 `sdk+0xc8f650`，即**该调用已经通过**，失败点后移。

`SetupGpuErrorHandler` 的全貌也已读出（`sdk+0x3f8480`，很小）：

```
0x3f84a4: blr x8              ; 就是被钩的那次调用
0x3f84a8: str w0,[sp,#4]
0x3f84ac: cbnz w0,#0x3f8514   ; 非 0 -> panic
0x3f84e8: adr x1,#0x3f8520 ; bl 0x636b90   ; 注册回调
0x3f8510: ret
```

所以这里**只需要那次调用返回 0**，失败条件单一明确。

### 4.8 根因定位：sdk 的 stub GOT 槽没有被填充（结构性缺口）

沿钩子往下走时发现，`0x636350`/`0x62f290` 这类「函数」其实是 **arm64e 的 authenticated stub**：

```
0x636350: adrp x16, #0xb7a000
0x636354: ldr  x17, [x16, #0x9f8]      ; 槽 sdk+0xb7a9f8
0x636358: add  x16, x16, #0x9f8
0x63635c: br   x17
```

用 `tools/reloc_of.py` 核对：**`DT_RELA`/`DT_JMPREL` 里没有任何重定位指向这些槽**
（`0xb7a9f8`、`0xb770198`、`0xb76ff8` 全部没有）。它们是 **dyld 惰性绑定**的槽，
而我们的加载器从不运行 dyld，于是这些槽保持 0 —— 任何经过它们的调用都会跳到地址 0。

**这很可能就是整条 M1d 链的根因**：`nn::oe::SetupGpuErrorHandler` 里那次
`bl 0x63a680`（对象 getter）、`bl 0x636350`（判空）、乃至 panic 路径本身，
都是通过这类桩调用的。之前把 cmd 130 修好后 panic 只是换了个位置，正好符合
「换个桩、同样落空」的表现。

**已实现并实测（`bind_stub_slots`，`runtime/loader.c`）**：扫描三个模块 text 里的 stub
模式（`adrp x16,page; ldr x17,[x16,#off]; add x16,x16,#off; br x17`），只填**仍为 0** 的槽：

```
[hades] stub slots: 3 filled (were 0), 8484 already bound
```

结果推翻了我的假设——**8487 个槽里 8484 个本来就由 RELA 正确绑定**，只有 3 个是 0。而且把这 3 个
填成「返回 0 的桩」之后，panic 反而**更早**（`0xc8f808` vs 之前那次 `0xc8f650`），说明这 3 个槽
**本来就该是 0**：代码用「这个回调/钩子是否安装」作为条件判断，填了它就走进不该走的分支。

因此该步骤改为 **opt-in**（`HADES_STUB_FILL=1`），默认关闭，并保留为诊断工具。

**修正后的判断**：stub 槽不是 M1d 的根因（8484/8487 早已正确绑定）。真正剩下的仍是
`nn::oe::SetupGpuErrorHandler` 里那次 vtable 调用（slot `0x190` → CMIF cmd 130）之后的检查，
以及随后 `sdk+0x3f8540` 处 `bl 0x636350` 返回 bit0=1 的判空。

### 4.9 当前状态与可选下一步

| 项 | 状态 |
|---|---|
| stub 槽绑定 | ✅ 已实现；8484/8487 由 RELA 覆盖，其余 3 个是有意义的 0 |
| `nn::oe` 首个 vtable 调用（cmd 130） | ✅ 已按域语义应答事件句柄 |
| 下一个失败点 | ⬜ `sdk+0x3f8540`：`bl 0x636350` 返回 bit0=1（`tbnz` → panic） |

**已按此做到并有了确切结论（`HADES_OE_STATE`）**：钩住 `sdk+0x3f8530` 后读到
`x0 = sdk+0xc02150`，thunk `sdk+0xb7a9f8` 解析到 `sdk+0x1399b0`，其实现就是一个**状态分派**：

```
0x1399b0: ldrb w8,[x0,#0x28]      ; 全局对象 +0x28 的状态字节
0x1399b4: cmp  w8,#1 ; b.eq → 0x632230
0x1399bc: cmp  w8,#2 ; b.ne → panic (0x62f290)
0x1399c4: b        → 0x636360
```

我们的状态字节是 **0（未初始化）**，所以必 panic。真机上由 `nn::oe::Initialize` 设置它，而我们
接管了那个函数（no-op），于是没人写。

实测 `HADES_OE_STATE=<1|2>` 两种取值：

| 取值 | 结果 |
|---|---|
| 1 | 仍 panic at `sdk+0xc8f808` |
| 2 | panic 移到 `sdk+0xc8f650`（更深），命令数 21 |

**所以状态字节确实是缺的一环，但不是唯一一环**：补上后有推进（进入正确的分派分支），
仍卡在 `nn::oe::SetupGpuErrorHandler` 里那次 vtable 调用返回非零。该修复已作为 opt-in 保留
（`HADES_OE_STATE=2` 是当前最优取值），默认为关闭以保持基线可复现。

### 4.10 继续追分派器：又一层间接，收益递减

在 `HADES_OE_STATE=2` 基础上继续用 `HADES_HOOK_PC`，把三个实现都解到了：

| 途径 | 槽 | 运行期实现 |
|---|---|---|
| 分派器 | `sdk+0xb7a9f8` | `sdk+0x1399b0`（`ldrb [x0+0x28]` 状态分派） |
| state==1 | `sdk+0xb78968` | `sdk+0x138af0` |
| state==2 | `sdk+0xb7aa00` | `sdk+0x13e3a0` |

`0x13e3a0` 本身只是**字段访问器**（`ldr w8,[x0+0x14]; ldrb w1,[x0+0x10]; b 0x636900`），
而 `0x13e400` 是 `ldr w0,[x0,#0x14]; ret`——即返回对象 **+0x14** 的字段，调用方测它的 bit0。

据此又试了一组种子（`HADES_OE_HANDLE=1` 写 `+0x14`、`+0x10`）：

| 种子 | panic 位置 |
|---|---|
| 无 | `sdk+0xc8f808` |
| `HADES_OE_STATE=2` | `sdk+0xc8f650`（更深） |
| `+ HADES_OE_HANDLE=1` | 退回 `sdk+0xc8f808`（更差） |

**判断**：这是在「修一个、退一个」的循环里——因为对象 `sdk+0xc02150` 的字段语义是 SDK 内部状态机，
逐字段猜测只能换来位置移动。真正需要的是**按 nxnative 的做法实现整层服务**（它有 1,150 条接管，
我们 17 条 + 4 个字段种子），而不是继续猜字段。

因此这里停止逐字段猜测；两个种子开关（`HADES_OE_STATE` / `HADES_OE_HANDLE`）保留为诊断工具，
默认关闭，基线仍是 `sdk+0xc8f808`。

可选下一步：

1. 按 nxnative 的做法补齐 sdk 侧接管（它的 `hle_*.c` 里有 `hle_oe.c` 的 `SetupGpuErrorHandler` 相关路径未公开，需要按它的 `HLE_FORCE_ALIAS` 机制重定位到模块内目标）；
2. 或按 profile 的 `mem_used 0x6c00000` / 3.10 GB heap 先把内存布局对齐再试（`SetHeapSize` 未被调用说明还没走到那一步，但仍应对齐）。

### 4.6 `nn::oe` 停点的进一步定位（未解决）

顺着 `0x3f8544 → 0x1405b0 → 0x13e890 → 0x144aa4` 反汇编后可以看到，这条链并不是「一个接口方法返回错值」：

- `0x140594-0x1405b0`：遍历容器并 `blr [x0+0x38]`（析构/回调循环）；
- `0x144a90`：`msr tpidr_el0, x8`（线程 TLS 切换）后 `blr [x19+0x50 + …]`，紧接着
  `bl 0x17004c`（svc 包装区）——即**线程退出/析构**路径；
- thunk `0x63a680` 指向 GOT `0xb7c000+0xb90`，需按该槽的写入点才能确定是哪个接口对象。

结论：停点更像「某个线程在退出路径里走到未实现的析构/回调」，而不是 appletOE 某条命令的返回值。
要继续需要按 GOT 槽反查写入点（或引入符号级追踪），比逐条命令实现更费工。

### 4.5 为什么「吞 panic」会变成死锁（锁字编码已解出）

`HADES_PANIC_STOP` 未开启时，宿主记录 panic 后返回，于是 panic 线程停在 SDK 的 abort 机制里。
新增的软件写断点（`HADES_WATCH_WRITE=sdk:0xb93198`，页保护 + SIGBUS/SIGSEGV 处理）抓到了后果：
另一线程在 `sdk+0x145efc`（`InternalCriticalSectionImpl::Enter`）的 CAS 自旋里等同一把锁。

```
0x145f0c: mrs  x8, tpidrro_el0        ; 线程本地控制块
0x145f18: ldr  w20, [x8, #0x1b0]      ; w20 = 本线程 tag
0x145f1c: ldaxr w8, [x0]              ; 读锁字
0x145f24: stlxr w8, w20, [x19]        ; 空锁 -> 直接写入 tag
0x145f38: orr  w9, w8, #0x40000000    ; 有等待者：置 bit30
0x145f50: bl   0x170114               ; svc #0x1a ArbitrateLock(owner, &lock, self)
```

锁字编码：**bit30 = 有等待者，低 16 位 = 持有者 tag**。实测 `0x40000201`：持有者 tag `0x201`，
而当前线程 tag 是 `0x100`（`svc 0x1a` 的 x2），所以这不是递归重入，而是**真的在等另一个线程**。
那个持有者正是被吞掉 panic 的线程——它再也走不到 `svc 0x1b`（解锁）。

因此顺序是：**先修 `appletOE` 的应答语义 → panic 消失 → 锁自然释放**。`HADES_PANIC_STOP=1`
把这条因果链显式化，避免后续被死锁误导。

## 5. 数据面（RomFS）

`make romfs-list`（只解密表，不落盘）：4,508,649,320 字节，**5,172 个文件**。

| 类型 | 数量 | 类型 | 数量 |
|---|---|---|---|
| `.sjson` | 2,990 | `.txt` | 83 |
| `.lua` | 471 | `.pkg_manifest` | 82 |
| `.map_text` | 278 | `.fsb` | 77 |
| `.thing_bin` | 278 | `.shader` | 67 |
| `.sdb` | 143 | `.frag` / `.vert` | 64 / 24 |
| `.gpk` | 142 | `.bank` | 44 |
| `.bik` / `.bik_atlas` | 120 / 120 | `.nro` / `.nrr` / `.lz4` | 1 / 1 / 1 |
| `.xnb` | 97 | `.pkg` | 87 |

关键结论：

- **着色器是预编译的 BNSH**（`Shaders/NVN/bin/*.frag|*.vert`，魔数 `BNSH`），`.shader` 只是两行
  文本清单（`#vertex …` / `#fragment …`）。`make shaders` 已产出逐程序清单
  `assets/shader-inventory.tsv`（只含表头字段、符号计数与 SHA-256，不含着色器代码）：

  | 项 | 实测 |
  |---|---|
  | 程序数 | **88**（64 `.frag` + 24 `.vert`） |
  | 总字节 | 768,368 |
  | 单个体积 | 8,488 – 12,784 字节 |
  | 表头常量 | `w0='BNSH'`、`w1=0`、`w2=0x00020400`、`w3=0x000cfeff`、`w5=0x00600000` |
  | `w4` | 31 种取值（`0x0000201a`…`0x00003098`），未解码的位域（含 0x2000/0x3000 一位） |
  | `w6` | `_RLT` 子块偏移；其前紧跟属性/变量名表（每程序 7–73 个名字） |
  | `w7` | 恒等于文件大小 |

  容器内部布局（`make shaders` 逐程序核对，88 个全部一致）：

  | 偏移 | 内容 |
  |---|---|
  | `0x0000` | `BNSH` 头（8 个字） |
  | `0x0060` | `grsc` 子块：`grsc` + u32 长度 + u32 长度，**GPU 程序就在这块里** |
  | `0x0220` | 代码段魔数 `0x98761234`（88 个程序**全部**在此偏移） |
  | `0x0b00` | `_DIC` 描述符/常量表 |
  | `0x2000` 或 `0x3000` | `_STR` 符号名表（属性/变量/uniform 名，7–73 个） |
  | 尾部 | `_RLT` 重定位块，240–264 字节 |

  `assets/shader-inventory.tsv` 已记录每个程序的 `grsc/_DIC/_STR` 偏移与代码魔数位置，
  下一步可从这里切开 `grsc`、取出真正的 GPU 程序做离线翻译。

  规模远小于 TOTK 的十万级——这决定了 Metal 里程碑的工作量下限。`tools/bnsh_info.py --symbols`
  可另外导出每个程序的符号名（`TEXCOORD1`、`fragInput_COLOR` 等）。

- **翻译链路已打通（本轮实测）**：BNSH 里 NVN 程序的布局与 TOTK 完全相同
  （`[28]`=大小、`[124]`=变体数+变体表、变体 +16 → program、program+8/40/48 → vs/ps/cs，
  `{control_off, code_off, code_size, control_size}`），因此可以直接复用仓库自带的
  `games/totk/prebuilt/macos-arm64/totk_xlate`：

  ```
  make shader-programs   # 提取 88 个程序的 control+code（control 统一 0x880 字节）
  make shader-spv        # 翻译：88 成功 / 0 失败 → build/shader-spv/*.spv（313 KB）
  ```

  实测 88 个 `.spv` 全部为合法 SPIR-V（魔数 `0x07230203`），元数据也能解出常量缓冲/纹理绑定
  （例如 `AA3D.frag`：2 个 cbuf、1 个 texture）。这意味着 **Metal 里程碑不必从零写着色器翻译器**，
  只需把 SPIR-V → MSL 一段接上（仓库已有 pinned SPIRV-Cross）。

  一个环境坑（已处理）：`totk_xlate` 带 `com.apple.quarantine` 且是 linker-signed ad-hoc，
  macOS 会直接 SIGKILL（实测 exit 137）；`tools/translate_shaders.py` 会把它复制到
  `build/tools/` 并去掉隔离属性后运行，不改动 `games/totk`。

- **SPIR-V → MSL 也已打通（88/88）**。关键在**喂进去的 code 要先裁剪**：仓库
  `prepare_shader_seed.translation_request` 的规则是 vs/ps 取 `code[0x30:]`（前 0x30 字节是头部），
  长度取 `control[0x700]` 里的 `length`，并把 `code[c1:length]` 作为 `c1` 一起交给翻译器。
  用整段未裁剪的 code 生成的 SPIR-V 会让 `spirv-cross` 抛 `SPIRV-Cross threw an exception: nullptr`
  （pin 的 `aa217ae` 与 Homebrew 版本都一样，换旗标也无效）——这是当时唯一的假象。

  裁剪后 MSL 参数与仓库一致：
  `--msl --msl-version 20300 --msl-argument-buffers --msl-texture-buffer-native --msl-pad-fragment-output`。

  实测结果：

  ```
  make shader-programs   # 88 个程序，每个含 control(0x880) / 裁剪后的 code / c1
  make shader-spv        # 88 成功 / 0 失败 → build/shader-spv/*.spv（合法 SPIR-V）
  make shader-msl        # 88 成功 / 0 失败 → build/shader-msl/*.metal（664 KB，如 AA3D.frag 902 行）
  ```

  这一步不需要走 `--service` 协议；`tools/translate_shaders.py` 会按需**自建 pin 版 SPIRV-Cross**
  （源码在 `TOTK_build/src/SPIRV-Cross`，HEAD = `aa217ae`）。

- **Metal 编译也全通（88/88）**：本机 Metal 工具链可用（`Apple metal version 32023.922`），

  ```
  make shader-metallib   # msL -> AIR -> .metallib，88 ok / 0 failed，build/shader-metallib（748 KB）
  ```

  也就是说整条链 **BNSH → NVN(control+code) → SPIR-V → MSL → .metallib** 在 88 个程序上全部跑通，
  无需跳过任何一个。

- **GPU 侧验证（`make metal-probe`，本轮实测，M4 Pro）**：`tools/metal_probe.m` 加载全部
  `.metallib`、在真机上链接管线并画一帧：

  | 检查 | 结果 |
  |---|---|
  | Metal 库加载 + `main0` 解析 | **88 / 88**（0 失败） |
  | 顶点×片元配对链接（探针布局，非游戏绑定） | **967 / 1536** 成功 |
  | 执行一次绘制并读回帧缓冲 | 成功，输出合法 256×256 PNG |

  未链接的配对是**接口不匹配**（如 `Fragment input user(locn2) mismatching vertex shader output`），
  因为探针把所有 vs 与所有 ps 交叉配对；游戏实际只绑定它自己配对的组合。首次尝试 0/1536 的原因也
  很具体：`Vertex function has input attributes but no vertex descriptor was set`——补上探针的
  顶点描述符后即得到上面的 967。
- **清屏/读回已验证，绘制尚需真实绑定**：探针现在用 `MTLBlitCommandEncoder`
  `copyFromTexture:toBuffer:` 读回（`getBytes` 在这台机器上返回全 0，是个陷阱）。用
  `METAL_PROBE_CLEAR=1` 的纯清屏检查证明这条路是通的：

  ```
  clear probe: first bgra 0,64,255,255   （清屏色 (1, 0.25, 0, 1) 的 BGRA，精确匹配）
  ```

  因此「全 0 帧」的原因是**没有画出东西**，而不是读回失败：
  - 游戏顶点着色器需要真实矩阵（cbuf 全零 → 位置退化，三角形不落屏）；
  - 用运行时全屏三角形顶点着色器驱动 `Blit2D.frag` 时，其 UV 由 `gl_FragCoord.w` 与
    `in.m_23` 计算，探针给的 varying 仍是零/越界，采样结果为空。

  结论：绘制侧与读回侧都可用，缺的是**把真实的 cbuf/纹理/采样器按 control 块布局绑上**
  （`METAL_PROBE_BIND` 已按 `MTLArgumentEncoder` 自动填资源，但填的是占位数据）。
  这是出第一张非零画面的下一步，也是最明确的一步。
- **字体随游戏分发**（`Fonts/`），NSP 构建不需要额外固件；这一点与 TOTK/Odyssey 不同。
- 音频是 FMOD bank/fsb，走 `nn::audio` + `nn::codec`(Opus)；视频是 120 个 `.bik`（Bink）。
- 脚本是 Lua（471 个 `.lua`，`main` 内含 Lua 运行时与 `luaUTF8`），数据是 2,990 个 `.sjson`。
- `main` 内含 `glslcGetVersion` 等弱引用：引擎保留了一个运行时装着色器编译器的接口，
  但本作实际加载的是 BNSH，故该项缺失不影响启动路径。

## 6. 缺口清单（按风险排序）

1. **`appletOE` 的 `ReceiveMessage` 语义**：当前停点。CMIF domain 与代理/接口两层命令已实现，
   18 条命令通过；停点是 `ICommonStateGetter` 命令 1 返回 0（无消息）后触发的 panic，需要按
   libnx 与真机行为确定正确返回值（详见 §4.4）。
2. **其余服务**：`nn::fs`（29）、`nn::os` 同步原语（44）、`nn::hid`（31）、
   `nn::audio`/`nn::codec`（56）、`nn::socket`/`nn::ssl`（25）、`nn::account`（15）、
   `nn::nifm`（8）。`games/d3r` 已有的宿主实现可直接复用，但需按本作 SDK 代际校验。
3. **NVN → Metal**：535 个入口名已生成空实现（`runtime/host_nvn_gen.c`，其中 60 个因
   SDK 头缺失返回类型而默认 `long`，文件头列出清单）。真正的渲染要接 Metal 4，
   并把 88 个 BNSH 程序翻译成 Metal。
4. **BNSH 反汇编/翻译**：本仓库已有 `totk_xlate`（Ampere SASS → MSL，预编译在
   `games/odyssey/prebuilt/macos-arm64`）。本作着色器数量小，适合先做全量离线翻译。
5. **EOS 离线 shim**：41 个 `EOS_*` 需要正确的失败码，否则登录流程会拿到空句柄。
   可选方案：加载 `nro/EOSSDK-Switch-Shipping.nro`（NRO0，需 NRO 装载器），或写离线桩。
6. **输入与振动**：`nn::hid` 31 个导入，含 `VibrationPlayer/Writer/Mixer` 一族。
7. **存档**：`nn::fs` 的 CacheStorage 一族（`OpenCacheStorageList`、`MountCacheStorage` 等），
   对应 d3r 的 `host_fs.c` 模型。
8. **Lua/线程模型**：`main` 有 132 处 tpidr 读取与大量 `pthread` 语义，线程键已按 d3r 的
   `thread.c` 映射（8 个 Darwin key）。

## 7. 复现（当前仓库内）

```bash
cd games/hades
make deps
GAME="/path/to/Hades II [0100A00019DE0000][0.0.126424][US][Base].nsp" \
KEYS="$HOME/Downloads/ProdKeys.NET-v22.5.0/prod.keys" \
  make extract modules rewrite pins check-link tables
make loader            # M0：装载并停止，退出码 0
make app && open "build/Hades II.app"
make run               # M1：进入 nn::init::Start（会停在 SDK 断言）
make romfs-list        # 只列 RomFS（4.5 GB 不落盘）
```

单独看某个 RomFS 文件：

```bash
.venv/bin/python tools/romfs_read.py Shaders/NVN/bin/Default.vert \
  --keys "$HOME/Downloads/ProdKeys.NET-v22.5.0/prod.keys" --out /tmp/Default.vert
```

## 8. 合法边界

本工作区只处理玩家自有的转储与密钥。仓库内不存放任何 NSO/BNSH/RomFS 内容、密钥或 SDK 文件；
保留的只有公共 SDK 接口名（`assets/nvn-names.txt`）与哈希/构建号/计数（`assets/expected-v0.json`）。
生成的 `.app` 含游戏代码，**不得分发**。
